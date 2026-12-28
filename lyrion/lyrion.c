/* The players of a Lyrion Music Server (the former Logitech Media Server), over its HTTP port:
 * https://lyrion.org/reference/cli/
 *
 * One connection is kept open: a Bayeux stream (/cometd), on which the server tells which players it
 * has and what each of them does. Commands and lists are JSON-RPC (/jsonrpc.js), each on a connection
 * of its own; the commands go one after the other.
 *
 * A player is found by its name or its id. One that is off can be missing from the server altogether,
 * and the server closes the connection of a request for it without an answer.
 * There is no volume, mute or power here: a player's level can be that of an amplifier, and turning a
 * player on can turn on what is behind it.
 * What an app on a remote asks is in app.h. */
#include "../common/plugin.h"
#include "../common/hub_devices.h"

#define ID "lyrion"
#define NET_TIMEOUT_MS 2000       /* connect, and any write */
#ifndef ANSWER_MS
#define ANSWER_MS 5000            /* an answer that the server gives at once */
#endif
#ifndef JOB_TTL_MS
#define JOB_TTL_MS 5000           /* a command that waited this long for the connection is dropped */
#endif
#ifndef RETRY_MS
#define RETRY_MS 5000             /* connect again after this, doubled up to RETRY_MAX_MS */
#endif
#define RETRY_MAX_MS 60000
#define RETRY_SOON_MS 500         /* a connection that had worked: the first try comes this soon, */
#define AWAY_MS 4000              /* and the Hub is told of an outage that lasts this long */
#define LOOKUP_MS 500             /* the server's name */
#ifndef TELL_S
#define TELL_S 15                 /* the server tells the players and their state at least this often */
#endif
#define QUIET_MS (TELL_S * 2000 + 5000) /* nothing came for this long: connect again */
#ifndef STATE_HEARTBEAT_MS
#define STATE_HEARTBEAT_MS 25000  /* a report at least this often: the Hub wants one every 30 s */
#endif
#define STATE_COALESCE_MS 2000    /* at most one report in this time: the Hub refuses a second one within 1 s */
#define PLAY_SEEN_MS 10000        /* a player may need this long to say that a Play plays */
#ifndef PAIR_MS
#define PAIR_MS 12000             /* less than the manifest's timeout_s */
#endif
#define JUMP_S 3                  /* a position this far from where it would have run to is a seek */
#define RESTART_S 5               /* Previous later than this in a track goes to its start */
#define SCAN_DEADLINE_MS PLG_HOLD_DEADLINE_MS
#define MAX_DEVS 16
#define MAX_PLAYERS 32
#define QUEUE_LEN 16
#define IMG_PATH 700
#define BODY_MAX (256 * 1024)     /* the most bytes of an answer */

typedef struct {
    char host[64];
    int port;
} server_t;

enum { STOPPED, PAUSED, PLAYING };

typedef struct {
    char id[32], name[HUB_MEDIA_TEXT + 1]; /* id empty: a free slot */
    int told;                 /* the server was asked to tell its state on this connection */
    int known;                /* and has told it */
    int state, can_seek, no_back, remote, shuffle, repeat; /* repeat: 0 off, 1 all, 2 one */
    int pos, tracks;          /* of the queue, pos from 1 */
    char title[HUB_MEDIA_TEXT + 1], artist[HUB_MEDIA_TEXT + 1], album[HUB_MEDIA_TEXT + 1], img[IMG_PATH];
    long elapsed, duration;   /* seconds, -1 not known; elapsed as of elapsed_at */
    uint64_t elapsed_at;
    long seek;                /* seconds not sent yet; one seek is on its way at a time */
    uint64_t skip_at;         /* of the last seek key */
    uint64_t play_at;         /* the last Play or PlayPause, 0 after a Pause or Stop */
} player_t;

typedef struct {
    char id[64], want[128];
    server_t srv;
    int report;
} dev_t_;

typedef struct {
    char player[32], args[64]; /* e.g. ["pause","1"] */
    uint64_t at;
} job_t;

/* A request on a connection of its own */
enum { C_CMD, C_TELL, C_ASK, CALLS = C_ASK + 4 };
typedef struct {
    int fd;                   /* -1: free */
    char *buf;
    size_t n, room;
    uint64_t at;
} call_t;

static server_t s_srv;        /* shortcut: one server at a time, a second one needs its own stream */
static char s_ip[16];
static player_t s_p[MAX_PLAYERS];
static dev_t_ s_dev[MAX_DEVS];
static int s_ndev;
static job_t s_q[QUEUE_LEN];
static int s_qlen;
static call_t s_call[CALLS];

static int s_fd = -1;         /* the stream */
enum { ST_OFF, ST_HELLO, ST_OPEN, ST_READY }; /* ST_READY: the players have come */
static int s_st;
static uint64_t s_st_at;      /* when s_st came */
static uint64_t s_rx_at;      /* the last byte */
static uint64_t s_retry_at, s_tell_at;
static uint64_t s_away_at;    /* the connection dropped: until then the players count as they were, 0 none */
static int s_retry_ms = RETRY_MS, s_said_away;
static char s_client[64], s_version[32];
static char s_head[2048];     /* the headers of an answer on the stream, or the line with a chunk's size */
static size_t s_head_n;
static int s_in_chunks;
static long s_left;           /* bytes that still come of a chunk, 0: its line comes */
static char s_in[131072];     /* what has come of a message */
static size_t s_in_n;

static int s_sock = -1;       /* the plugin's datagram socket, for the answers to commands */
static int s_state_on, s_dirty;
static int s_media = -1;      /* the Hub takes the media fields: 1, 0, -1 not known yet */
static uint64_t s_media_next, s_reported;
static uint64_t s_pair_until; /* the Check button waits for an answer */
static int s_pair_check;

static struct { char player[32]; int fwd, active, scanned; uint64_t last; } s_scan;

static void pair_end(int ok, const char *msg) {
    if (!s_pair_until) return;
    s_pair_until = 0;
    plg_status(ID, ok, "start_pair", ok ? "done" : "error", msg, "");
}

/* ---- JSON: an object's own keys only, the same names also occur deeper ---- */

/* The end of the value at p */
static const char *skip(const char *p) {
    int depth = 0;
    for (; *p; p++) {
        if (*p == '"') {
            for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
            if (!*p) return p;
        } else if (*p == '{' || *p == '[') {
            depth++;
        } else if (*p == '}' || *p == ']') {
            if (depth == 0) return p;
            depth--;
        } else if (depth == 0 && *p == ',') {
            return p;
        } else {
            continue;
        }
        if (depth == 0) return p + 1;
    }
    return p;
}

static const char *space(const char *p) {
    while (*p == ' ' || *p == ',' || *p == ':' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    return p;
}

/* Where key of the object at obj starts (its quote); NULL when missing */
static const char *key_at(const char *obj, const char *key) {
    if (!obj || *obj != '{') return NULL;
    size_t kl = strlen(key);
    for (const char *p = space(obj + 1); *p == '"';) {
        const char *end = skip(p);
        if ((size_t)(end - p) == kl + 2 && memcmp(p + 1, key, kl) == 0) return p;
        p = space(skip(space(end)));
    }
    return NULL;
}

static const char *val(const char *obj, const char *key) {
    const char *p = key_at(obj, key);
    return p ? space(p + strlen(key) + 2) : NULL;
}

static void str(const char *obj, const char *key, char *out, size_t sz) {
    const char *p = key_at(obj, key);
    out[0] = '\0';
    if (p) plg_json_str(p, key, out, sz);
}

static long num(const char *obj, const char *key, long dflt) {
    const char *v = val(obj, key);
    if (v && *v == '"') v++;
    if (!v || (*v != '-' && !isdigit((unsigned char)*v))) return dflt;
    double d = strtod(v, NULL); /* a time can come as 8.1e-06 */
    return d >= 2147483647.0 ? 2147483647L : d <= -2147483647.0 ? -2147483647L : (long)d;
}

/* The items of an array: first with NULL, then with the one before. NULL after the last. */
static const char *item(const char *arr, const char *prev) {
    if (!arr || *arr != '[') return NULL;
    const char *p = space(prev ? skip(prev) : arr + 1);
    return *p && *p != ']' ? p : NULL;
}

/* An item that is a string */
static void item_str(const char *p, char *out, size_t sz) {
    char one[128];
    size_t n = (size_t)(skip(p) - p);
    out[0] = '\0';
    if (n >= sizeof(one) - 5) return;
    snprintf(one, sizeof(one), "\"x\":%.*s", (int)n, p);
    plg_json_str(one, "x", out, sz);
}

/* A text without what a screen or the Hub cannot take; empty when missing */
static void text_of(const char *obj, const char *key, char *out, size_t sz) {
    char raw[1024];
    const char *v = val(obj, key);
    raw[0] = '\0';
    if (v && strncmp(v, "null", 4) != 0 && *v != '{' && *v != '[') str(obj, key, raw, sizeof(raw));
    hub_media_text(raw, out, sz);
}

/* ---- Requests ---- */

static void call_close(int i) {
    call_t *c = &s_call[i];
    if (c->fd >= 0) close(c->fd);
    free(c->buf);
    *c = (call_t){.fd = -1};
}

/* 0 when it was sent. body NULL: a GET */
static int call_start(int i, const char *path, const char *body) {
    char head[IMG_PATH + 300];
    int n = snprintf(head, sizeof(head), "%s %s HTTP/1.0\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\nConnection: close\r\n", body ? "POST" : "GET", path, s_srv.host, s_srv.port);
    if (n < 0 || (size_t)n >= sizeof(head)) return -1;
    if (body) n += snprintf(head + n, sizeof(head) - (size_t)n, "Content-Type: application/json\r\nContent-Length: %zu\r\n", strlen(body));
    if ((size_t)n + 3 > sizeof(head)) return -1;
    strcpy(head + n, "\r\n");
    call_close(i);
    int fd = plg_tcp_connect(s_ip, s_srv.port, NET_TIMEOUT_MS);
    if (fd < 0) return -1;
    if (plg_send_all(fd, head, (size_t)n + 2) != 0 || (body && plg_send_all(fd, body, strlen(body)) != 0)) {
        close(fd);
        return -1;
    }
    s_call[i].fd = fd;
    s_call[i].at = plg_mono_ms();
    return 0;
}

/* A command or query for a player ("": for the server); args is a JSON array */
static int call_rpc(int i, const char *player, const char *args) {
    char body[900];
    int n = snprintf(body, sizeof(body), "{\"id\":1,\"method\":\"slim.request\",\"params\":[\"%s\",%s]}", player, args);
    return n > 0 && (size_t)n < sizeof(body) ? call_start(i, "/jsonrpc.js", body) : -1;
}

static void call_done(int i, int code, const char *body, size_t len);

/* After poll(): the answer is over when the server closes, or when all of its length is there */
static void call_read(int i) {
    call_t *c = &s_call[i];
    if (c->room - c->n < 4096) {
        char *more = c->room < BODY_MAX ? realloc(c->buf, c->room + 16384) : NULL;
        if (!more) {
            call_close(i);
            call_done(i, 0, "", 0);
            return;
        }
        c->buf = more;
        c->room += 16384;
    }
    ssize_t n = recv(c->fd, c->buf + c->n, c->room - c->n - 1, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0) c->n += (size_t)n;
    c->buf[c->n] = '\0';
    char *end = strstr(c->buf, "\r\n\r\n");
    if (n > 0) {
        if (!end) return;
        const char *l = strcasestr(c->buf, "\r\nContent-Length:");
        if (!l || l > end || c->n < (size_t)(end + 4 - c->buf) + strtoul(l + 17, NULL, 10)) return;
    }
    call_t done = *c;
    close(c->fd);
    *c = (call_t){.fd = -1};
    int code = end && strncmp(done.buf, "HTTP/1.", 7) == 0 ? atoi(done.buf + 9) : 0;
    call_done(i, code, end ? end + 4 : "", end ? done.n - (size_t)(end + 4 - done.buf) : 0);
    free(done.buf);
}

/* ---- Connection ---- */

static void set_st(int st) {
    s_st = st;
    s_st_at = plg_mono_ms();
}

static void drop_jobs(const char *why) {
    if (s_qlen) printf("[-] " ID ": %d command(s) dropped: %s\n", s_qlen, why);
    s_qlen = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) s_p[i].seek = 0;
}

static void asks_drop(const char *why);

static void disconnect(const char *why) {
    if (s_st != ST_OFF) printf("[-] " ID ": %s\n", why);
    if (s_fd >= 0) close(s_fd);
    s_fd = -1;
    for (int i = 0; i < CALLS; i++) call_close(i);
    uint64_t now = plg_mono_ms();
    if (s_st == ST_READY) s_away_at = now + AWAY_MS;
    if (s_st == ST_READY && now - s_st_at > RETRY_MS) { /* not one that the server closes each time */
        s_retry_at = now + RETRY_SOON_MS;
    } else {
        s_retry_at = now + (uint64_t)s_retry_ms;
        s_retry_ms = s_retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : s_retry_ms * 2;
    }
    set_st(ST_OFF);
    for (int i = 0; i < MAX_PLAYERS; i++) s_p[i].told = 0;
    s_dirty = 1;
}

/* A disconnect nobody asked for: also the answer to the Check button */
static void lost(const char *why) {
    disconnect(why);
    asks_drop("The connection to Lyrion closed");
    pair_end(0, why);
}

static int post(const char *body) {
    char head[256];
    int n = snprintf(head, sizeof(head), "POST /cometd HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
                     s_srv.host, s_srv.port, strlen(body));
    return plg_send_all(s_fd, head, (size_t)n) == 0 && plg_send_all(s_fd, body, strlen(body)) == 0 ? 0 : -1;
}

static void do_connect(void) {
    s_head_n = s_in_n = 0;
    s_in_chunks = 0;
    s_left = 0;
    int found = plg_lookup(s_srv.host, s_ip, LOOKUP_MS) == 0;
    s_fd = found ? plg_tcp_connect(s_ip, s_srv.port, NET_TIMEOUT_MS) : -1;
    if (s_fd < 0 || post("[{\"channel\":\"/meta/handshake\",\"version\":\"1.0\",\"supportedConnectionTypes\":[\"streaming\"]}]") != 0) {
        char m[200];
        if (found) snprintf(m, sizeof(m), "No Lyrion Music Server at %s:%d", s_srv.host, s_srv.port);
        else snprintf(m, sizeof(m), "The Hub cannot look up the name '%s' (quickly enough): set the server's IP address", s_srv.host);
        if (!s_said_away) printf("[-] " ID ": %s\n", m); /* once, not at every try */
        s_said_away = 1;
        lost(m);
        return;
    }
    s_rx_at = plg_mono_ms();
    set_st(ST_HELLO);
}

static int same_server(const server_t *a, const server_t *b) {
    return a->port == b->port && strcmp(a->host, b->host) == 0;
}

static void use_server(const server_t *srv) {
    if (same_server(srv, &s_srv)) return;
    drop_jobs("the server settings changed");
    s_srv = *srv;
    if (s_st != ST_OFF) disconnect("the server settings changed");
    asks_drop("The server settings changed");
    memset(s_p, 0, sizeof(s_p));
    s_said_away = 0;
    s_away_at = 0;
    s_retry_ms = RETRY_MS;
    s_retry_at = 0;
}

/* ---- Players ---- */

static player_t *by_id(const char *id) {
    for (int i = 0; i < MAX_PLAYERS; i++) if (id[0] && strcmp(s_p[i].id, id) == 0) return &s_p[i];
    return NULL;
}

/* The player a device names: by its id, else its name. NULL: the server does not have it now */
static player_t *by_want(const char *want) {
    player_t *p = NULL;
    for (int i = 0; i < MAX_PLAYERS; i++) if (want[0] && s_p[i].id[0] && strcasecmp(s_p[i].id, want) == 0) return &s_p[i];
    for (int i = 0; i < MAX_PLAYERS && !p; i++) if (want[0] && s_p[i].id[0] && strcasecmp(s_p[i].name, want) == 0) p = &s_p[i];
    return p;
}

static long elapsed_now(const player_t *p) {
    if (p->elapsed < 0) return -1;
    long s = p->elapsed + (p->state == PLAYING ? (long)((plg_mono_ms() - p->elapsed_at) / 1000) : 0);
    return p->duration >= 0 && s > p->duration ? p->duration : s;
}

/* An id as the server writes it: it goes into requests and channels as it is */
static int id_ok(const char *id) {
    return id[0] && strlen(id) < 31 && !id[strspn(id, "0123456789abcdefABCDEF:.-")];
}

static void pick_check(void);

/* Which players there are. One that is not connected cannot be asked anything */
static void on_players(const char *data) {
    static int seen[MAX_PLAYERS];
    const char *arr = val(data, "players_loop");
    memset(seen, 0, sizeof(seen));
    str(data, "version", s_version, sizeof(s_version));
    for (const char *o = item(arr, NULL); o; o = item(arr, o)) {
        char id[32], name[HUB_MEDIA_TEXT + 1];
        str(o, "playerid", id, sizeof(id));
        if (!id_ok(id) || num(o, "connected", 0) != 1) continue;
        player_t *p = by_id(id);
        for (int i = 0; i < MAX_PLAYERS && !p; i++) {
            if (s_p[i].id[0]) continue;
            p = &s_p[i];
            memset(p, 0, sizeof(*p));
            snprintf(p->id, sizeof(p->id), "%s", id);
            p->elapsed = p->duration = -1;
        }
        if (!p) continue;
        seen[p - s_p] = 1;
        text_of(o, "name", name, sizeof(name));
        if (strcmp(name, p->name) != 0) s_dirty = 1;
        snprintf(p->name, sizeof(p->name), "%s", name[0] ? name : id);
    }
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (!s_p[i].id[0] || seen[i]) continue;
        printf("[*] " ID ": the player '%s' is gone\n", s_p[i].name);
        memset(&s_p[i], 0, sizeof(s_p[i]));
        s_dirty = 1;
    }
    pick_check();
}

/* The path of a cover without its size (cover_path() adds it). Only a library's cover has a plain id;
 * a picture on the internet comes through the server too, the remote's Hub may not reach it */
static void img_set(player_t *p, const char *o) {
    char id[48], url[IMG_PATH];
    str(o, "coverid", id, sizeof(id));
    str(o, "artwork_url", url, sizeof(url));
    int own = num(o, "coverart", 0) == 1, idok = id[0] && !id[strspn(id, "0123456789abcdefABCDEF-")];
    p->img[0] = '\0';
    if (strlen(url) >= sizeof(url) - 1) url[0] = '\0'; /* a part of an address is none */
    if (idok && (own || !url[0])) {
        snprintf(p->img, sizeof(p->img), "/music/%s/cover.jpg", id);
    } else if (strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0) {
        size_t n = (size_t)snprintf(p->img, sizeof(p->img), "/imageproxy/");
        for (const char *u = url; *u && n + 16 < sizeof(p->img); u++) {
            if (isalnum((unsigned char)*u) || strchr("-_.~", *u)) p->img[n++] = *u;
            else n += (size_t)snprintf(p->img + n, sizeof(p->img) - n, "%%%02X", (unsigned char)*u);
            p->img[n] = '\0';
            if (!u[1]) strcat(p->img, "/image.jpg");
        }
        if (!strstr(p->img, "/image.jpg")) p->img[0] = '\0';
    } else if (url[0]) {
        snprintf(p->img, sizeof(p->img), "%s%.*s", url[0] == '/' ? "" : "/", IMG_PATH - 2, url);
    }
    for (const char *c = p->img; *c; c++) if ((unsigned char)*c <= ' ' || (unsigned char)*c > '~') p->img[0] = '\0';
}

/* The path for a picture of size x size: the server makes it, a JPEG where it can */
static int cover_path(const char *img, long size, char *out, size_t sz) {
    const char *dot = strrchr(img, '.'), *slash = strrchr(img, '/');
    if (!dot || !slash || dot < slash) return -1;
    int jpg = plg_prefix(img, "/imageproxy/") || plg_prefix(img, "/music/");
    int n = snprintf(out, sz, "%.*s_%ldx%ld_o%s", (int)(dot - img), img, size, size, jpg ? ".jpg" : dot);
    return n > 0 && (size_t)n < sz ? 0 : -1;
}

static void set_text(char *to, size_t sz, const char *obj, const char *key) {
    char now[HUB_MEDIA_TEXT + 1];
    text_of(obj, key, now, sizeof(now));
    if (strcmp(to, now) != 0) s_dirty = 1;
    snprintf(to, sz, "%s", now);
}

static void on_status(player_t *p, const char *d) {
    char mode[16];
    const char *o = item(val(d, "playlist_loop"), NULL), *live = val(d, "remoteMeta");
    if (live && *live == '{') o = live; /* what a station plays now */
    str(d, "mode", mode, sizeof(mode));
    int state = strcmp(mode, "play") == 0 ? PLAYING : strcmp(mode, "pause") == 0 ? PAUSED : STOPPED;
    long len = num(o, "duration", 0) > 0 ? num(o, "duration", 0) : num(d, "duration", 0), at;
    if (len <= 0) len = -1;
    at = len > 0 ? num(d, "time", -1) : -1;
    long expect = elapsed_now(p);
    if (!p->known || p->state != state || p->duration != len || (at < 0) != (expect < 0) || at > expect + JUMP_S || at < expect - JUMP_S) s_dirty = 1;
    p->known = 1;
    p->state = state;
    p->duration = len;
    p->elapsed = at;
    p->elapsed_at = plg_mono_ms();
    p->remote = num(d, "remote", 0) == 1;
    p->can_seek = num(d, "can_seek", 0) == 1;
    p->tracks = (int)num(d, "playlist_tracks", 0);
    p->pos = p->tracks ? (int)num(d, "playlist_cur_index", 0) + 1 : 0;
    p->shuffle = (int)num(d, "playlist shuffle", 0);
    if (p->shuffle < 0 || p->shuffle > 2) p->shuffle = 0;
    long rep = num(d, "playlist repeat", 0);
    p->repeat = rep == 2 ? 1 : rep == 1 ? 2 : 0;
    const char *b = val(item(val(d, "playlist_loop"), NULL), "buttons");
    if (!b) b = val(o, "buttons");
    p->no_back = b && *b == '{' && num(b, "rew", 1) == 0;
    if (!p->tracks) o = NULL;
    set_text(p->title, sizeof(p->title), o, "title");
    set_text(p->artist, sizeof(p->artist), o, "artist");
    set_text(p->album, sizeof(p->album), o, "album");
    if (p->remote && !p->album[0]) { /* the station */
        set_text(p->album, sizeof(p->album), val(o, "remote_title") ? o : d, val(o, "remote_title") ? "remote_title" : "current_title");
        if (strcmp(p->album, p->title) == 0) p->album[0] = '\0';
    }
    img_set(p, o);
}

#include "app.h"

/* Asks the server to tell the state of the players it has not told yet */
static void tell_next(void) {
    char body[1800];
    uint64_t now = plg_mono_ms();
    if (s_st != ST_READY || s_call[C_TELL].fd >= 0 || now < s_tell_at) return;
    int n = 0, some = 0;
    for (int i = 0; i < MAX_PLAYERS && some < 4; i++) {
        player_t *p = &s_p[i];
        if (!p->id[0] || p->told) continue;
        char chan[32];
        memcpy(chan, p->id, sizeof(chan)); /* both have 32 bytes */
        for (char *c = chan; *c; c++) if (*c == ':') *c = '-';
        int k = snprintf(body + n, sizeof(body) - (size_t)n, "%s{\"channel\":\"/slim/subscribe\",\"clientId\":\"%s\",\"id\":\"p\",\"data\":{\"response\":\"/%s/player/%s\","
                           "\"request\":[\"%s\",[\"status\",\"-\",1,\"tags:alcdjKBN\",\"subscribe:%d\"]]}}", some ? "," : "[", s_client, s_client, chan, p->id, TELL_S);
        if (k < 0 || (size_t)(n + k) >= sizeof(body) - 1) break; /* it is told with the next ones */
        n += k;
        p->told = 1;
        some++;
    }
    if (!some) return;
    snprintf(body + n, sizeof(body) - (size_t)n, "]");
    if (call_start(C_TELL, "/cometd", body) != 0) lost("The connection to Lyrion closed");
}

/* Answers the Check button: are the players of every device there? */
static void pair_players(void) {
    if (!s_pair_until || s_pair_check || s_st != ST_READY) return;
    char m[560], names[300] = "";
    size_t n = 0;
    int found = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (!s_p[i].id[0]) continue;
        int k = snprintf(names + n, sizeof(names) - n, "%s%s", n ? ", " : "", s_p[i].name);
        if (k < 0 || (size_t)k >= sizeof(names) - n) {
            names[n] = '\0';
            break;
        }
        n += (size_t)k;
    }
    for (int i = 0; i < s_ndev; i++) {
        const dev_t_ *d = &s_dev[i];
        if (!same_server(&d->srv, &s_srv)) {
            pair_end(0, "Connected, but not every Lyrion device has the same server address and port");
            return;
        }
        if (by_want(d->want)) {
            found++;
            continue;
        }
        if (d->want[0]) snprintf(m, sizeof(m), "Connected, but Lyrion has no player '%s' now. Is it on? It has: %s", d->want, names);
        else snprintf(m, sizeof(m), "Connected. Now set the player in the device's settings. Lyrion has: %s", names);
        pair_end(0, m);
        return;
    }
    if (found == 1) snprintf(m, sizeof(m), "Connected to Lyrion %s, player '%s' found", s_version, s_dev[0].want);
    else snprintf(m, sizeof(m), "Connected to Lyrion %s, %d players found", s_version, found);
    pair_end(1, m);
}

/* ---- The stream ---- */

static void on_message(const char *o) {
    char chan[128], ok[8], how[16];
    str(o, "channel", chan, sizeof(chan));
    str(o, "successful", ok, sizeof(ok));
    str(val(o, "advice"), "reconnect", how, sizeof(how));
    if (strncmp(chan, "/meta/", 6) == 0 && (strcmp(ok, "false") == 0 || strcmp(how, "handshake") == 0 || strcmp(how, "none") == 0)) {
        lost("Lyrion ended the connection");
        return;
    }
    size_t n = strlen(s_client);
    if (chan[0] != '/' || strncmp(chan + 1, s_client, n) != 0 || chan[n + 1] != '/') return;
    const char *what = chan + n + 2, *data = val(o, "data");
    if (!data || *data != '{') return;
    if (strcmp(what, "players") == 0) {
        on_players(data);
        if (s_st == ST_OPEN) {
            set_st(ST_READY);
            printf("[+] " ID ": connected to Lyrion %s at %s:%d\n", s_version, s_srv.host, s_srv.port);
            s_said_away = 0;
            s_away_at = 0;
            s_retry_ms = RETRY_MS;
            s_tell_at = 0;
            s_dirty = 1;
        }
        pair_players();
    } else if (strncmp(what, "player/", 7) == 0) {
        for (char *c = chan; *c; c++) if (*c == '-') *c = ':';
        player_t *p = by_id(what + 7);
        if (p) on_status(p, data);
    }
}

/* The length of the JSON array at the start of s, 0 when its end has not come */
static size_t whole(const char *s) {
    int depth = 0, in = 0;
    for (const char *p = s; *p; p++) {
        if (in) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in = 0;
        } else if (*p == '"') {
            in = 1;
        } else if (*p == '[' || *p == '{') {
            depth++;
        } else if ((*p == ']' || *p == '}') && --depth == 0) {
            return (size_t)(p + 1 - s);
        }
    }
    return 0;
}

static void on_hello(const char *body) {
    char ask[900];
    const char *o = item(strchr(body, '['), NULL);
    str(o, "clientId", s_client, sizeof(s_client));
    if (!s_client[0] || strlen(s_client) > 40 || s_client[strspn(s_client, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ")]) {
        lost("This server does not answer as Lyrion does");
        return;
    }
    snprintf(ask, sizeof(ask), "[{\"channel\":\"/meta/connect\",\"clientId\":\"%s\",\"connectionType\":\"streaming\"},"
             "{\"channel\":\"/meta/subscribe\",\"clientId\":\"%s\",\"subscription\":\"/%s/**\"},"
             "{\"channel\":\"/slim/subscribe\",\"clientId\":\"%s\",\"id\":\"s\",\"data\":{\"response\":\"/%s/players\",\"request\":[\"\",[\"serverstatus\",0,%d,\"subscribe:%d\"]]}}]",
             s_client, s_client, s_client, s_client, s_client, MAX_PLAYERS, TELL_S);
    if (post(ask) != 0) lost("The connection to Lyrion closed");
    else set_st(ST_OPEN);
}

/* The messages that are whole */
static void take_messages(void) {
    size_t n;
    s_in[s_in_n] = '\0';
    while (s_fd >= 0 && s_in[0] && (n = whole(s_in))) {
        char next = s_in[n];
        s_in[n] = '\0';
        if (s_st == ST_HELLO) {
            on_hello(s_in);
            s_in_n = s_head_n = 0; /* the next answer begins with its headers */
            s_in_chunks = 0;
            s_left = 0;
            return;
        }
        for (const char *o = item(s_in, NULL); o && s_fd >= 0; o = item(s_in, o)) on_message(o);
        s_in[n] = next;
        while (s_in[n] == '\r' || s_in[n] == '\n') n++;
        s_in_n -= n;
        memmove(s_in, s_in + n, s_in_n + 1);
    }
}

/* One byte of the stream: headers, then chunks (a server or proxy may also send without them) */
static void stream_byte(char c) {
    if (!s_in_chunks || (s_in_chunks == 2 && !s_left)) { /* a line, or the headers */
        if (s_head_n == sizeof(s_head) - 1) {
            lost("This server does not answer as Lyrion does");
            return;
        }
        s_head[s_head_n++] = c;
        s_head[s_head_n] = '\0';
        if (s_in_chunks) {
            if (c != '\n') return;
            s_head_n = 0;
            if (s_head[0] == '\r' || s_head[0] == '\n') return; /* the end of the chunk before */
            s_left = strtol(s_head, NULL, 16);
            if (s_left <= 0) lost("Lyrion closed the connection");
            return;
        }
        if (s_head_n < 4 || strcmp(s_head + s_head_n - 4, "\r\n\r\n") != 0) return;
        int code = strncmp(s_head, "HTTP/1.", 7) == 0 ? atoi(s_head + 9) : 0;
        if (code != 200) {
            lost(code == 401 ? "Lyrion asks for a password: this plugin cannot give one" : "This server does not answer as Lyrion does");
            return;
        }
        s_in_chunks = strcasestr(s_head, "\r\nTransfer-Encoding: chunked") ? 2 : 1;
        s_head_n = 0;
        return;
    }
    if (s_left) s_left--;
    if (!s_in_n && (c == '\r' || c == '\n')) return;
    if (s_in_n == sizeof(s_in) - 1) {
        lost("A message from Lyrion is too long");
        return;
    }
    s_in[s_in_n++] = c;
    if (c == ']' && (!s_left || s_in_chunks == 1)) take_messages();
}

static void stream_read(void) {
    char buf[4096];
    ssize_t n = recv(s_fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) {
        lost(s_st == ST_READY ? "Lyrion closed the connection" : "This server does not answer as Lyrion does");
        return;
    }
    s_rx_at = plg_mono_ms();
    int fd = s_fd;
    for (ssize_t i = 0; i < n && s_fd == fd; i++) stream_byte(buf[i]);
}

/* ---- Sending ---- */

/* The next command that can go out, or else a seek */
static void flush_out(void) {
    uint64_t now = plg_mono_ms();
    while (s_qlen && now - s_q[0].at > JOB_TTL_MS) {
        printf("[-] " ID ": %s dropped: it waited too long\n", s_q[0].args);
        memmove(s_q, s_q + 1, sizeof(job_t) * (size_t)--s_qlen);
    }
    for (int i = 0; i < MAX_PLAYERS; i++) if (s_p[i].seek && now - s_p[i].skip_at > JOB_TTL_MS) s_p[i].seek = 0;
    if (s_st != ST_READY || s_call[C_CMD].fd >= 0) return;
    if (s_qlen) {
        job_t j = s_q[0];
        if (call_rpc(C_CMD, j.player, j.args) != 0) {
            lost("The connection to Lyrion closed");
            s_retry_at = now; /* it was fine until now, and the command still waits */
            return;
        }
        memmove(s_q, s_q + 1, sizeof(job_t) * (size_t)--s_qlen);
        printf("[+] " ID ": %s %s\n", j.args, j.player);
        return;
    }
    for (int i = 0; i < MAX_PLAYERS; i++) {
        player_t *p = &s_p[i];
        char args[64];
        if (!p->seek) continue;
        snprintf(args, sizeof(args), "[\"time\",\"%+ld\"]", p->seek);
        p->seek = 0;
        if (call_rpc(C_CMD, p->id, args) != 0) lost("The connection to Lyrion closed");
        return;
    }
}

/* This and the functions below that take a command: NULL when it was taken, else why not */
static const char *push(const player_t *p, const char *args) {
    if (s_qlen == QUEUE_LEN) return "too many commands waiting";
    job_t *j = &s_q[s_qlen++];
    snprintf(j->player, sizeof(j->player), "%s", p->id);
    snprintf(j->args, sizeof(j->args), "%s", args);
    j->at = plg_mono_ms();
    return NULL;
}

static const char *control(player_t *p, const char *what) {
    const char *args, *why;
    if (strcmp(what, "playpause") == 0) what = p->state == PLAYING ? "pause" : "play";
    if (strcmp(what, "play") == 0) {
        if (p->known && !p->tracks) return "The player's queue is empty";
        if (!(why = push(p, "[\"play\"]"))) {
            p->play_at = plg_mono_ms();
            p->state = PLAYING; /* so that a second press at once turns it back */
        }
        return why;
    }
    if (strcmp(what, "next") == 0) {
        args = "[\"playlist\",\"index\",\"+1\"]";
    } else if (strcmp(what, "previous") == 0) {
        if (p->no_back) return "This station cannot go back";
        args = p->duration > 0 && elapsed_now(p) > RESTART_S ? "[\"playlist\",\"index\",\"+0\"]" : "[\"playlist\",\"index\",\"-1\"]";
        p->elapsed = p->elapsed < 0 ? -1 : 0; /* a second press at once goes to the track before */
        p->elapsed_at = plg_mono_ms();
    } else { /* pause, stop: a Play that still waits is over */
        int n = 0;
        for (int k = 0; k < s_qlen; k++) if (strcmp(s_q[k].player, p->id) != 0 || strcmp(s_q[k].args, "[\"play\"]") != 0) s_q[n++] = s_q[k];
        s_qlen = n;
        p->play_at = 0;
        args = strcmp(what, "stop") == 0 ? "[\"stop\"]" : "[\"pause\",\"1\"]";
        if (p->state == PLAYING) p->state = what[0] == 's' ? STOPPED : PAUSED;
    }
    if (strcmp(what, "pause") != 0) p->seek = 0; /* seconds not sent yet were meant for the track before this */
    return push(p, args);
}

static const char *seek_step(player_t *p, long seconds) {
    if (!p->can_seek) return "Lyrion cannot seek in this";
    p->seek += seconds;
    p->skip_at = plg_mono_ms();
    return NULL;
}

/* ---- Settings ---- */

/* The server of a device's settings. 0 when there is one. */
static int cfg_server(const char *buf, server_t *srv) {
    memset(srv, 0, sizeof(*srv));
    plg_json_str(buf, "host", srv->host, sizeof(srv->host));
    srv->port = (int)plg_json_num(buf, "port", 9000, 1, 65535);
    return plg_host_name_ok(srv->host) ? 0 : -1;
}

/* ---- The Hub's device list: the server to keep a connection to, the devices to report ---- */

static inv_t s_inv = {.fd = -1};
static dev_t_ s_found[MAX_DEVS]; /* the devices of the list being read */
static int s_nfound;

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    if (s_nfound == MAX_DEVS) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    dev_t_ *d = &s_found[s_nfound];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    plg_json_str(cfg, "player", d->want, sizeof(d->want));
    if (cfg_server(cfg, &d->srv) != 0 || !d->id[0]) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    d->report = strcmp(v, "plugin") == 0;
    s_nfound++;
}

static void inv_done(void) {
    if (s_nfound != s_ndev || memcmp(s_dev, s_found, sizeof(dev_t_) * (size_t)s_ndev) != 0) s_dirty = 1;
    memcpy(s_dev, s_found, sizeof(s_dev));
    s_act_stale = 1;
    s_ndev = s_nfound;
    /* the server in use stays while a device has it */
    int keep = 0;
    for (int i = 0; i < s_ndev; i++) if (same_server(&s_dev[i].srv, &s_srv)) keep = 1;
    if (s_ndev && !keep) use_server(&s_dev[0].srv);
    if (!s_ndev && s_srv.host[0]) use_server(&(server_t){.port = 0}); /* no device left: no connection */
    if (s_pair_until && s_pair_check) {
        s_pair_check = 0;
        if (!s_ndev) pair_end(0, "Save the device with its server address first, then check again");
        if (s_st != ST_OFF) disconnect("checking the connection");
        s_retry_ms = RETRY_MS;
        s_retry_at = 0;
    }
}

/* ---- Datagrams ---- */

static const char *scan_end(void) {
    int skipped = s_scan.active && !s_scan.scanned;
    player_t *p = by_id(s_scan.player);
    s_scan.active = 0;
    return skipped && p ? control(p, s_scan.fwd ? "next" : "previous") : NULL;
}

/* The end of an activity: only what plays is paused. The player stays on, see the top of this file */
static const char *power_off(player_t *p) {
    int played = p->play_at && plg_mono_ms() - p->play_at < PLAY_SEEN_MS;
    return p->known && p->state != PLAYING && !played ? NULL : control(p, "pause");
}

static const char *set_mode(player_t *p, int repeat, int to) {
    static const int loops[] = {0, 2, 1};
    char args[64];
    snprintf(args, sizeof(args), "[\"playlist\",\"%s\",\"%d\"]", repeat ? "repeat" : "shuffle", repeat ? loops[to] : to);
    const char *why = push(p, args);
    if (!why) *(repeat ? &p->repeat : &p->shuffle) = to;
    return why;
}

static const char *run_command(const char *buf, const plg_msg_t *m) {
    if (m->stale) return "the repeat waited too long";
    if (!m->command[0]) return "no command";
    server_t srv;
    char want[128];
    plg_json_str(buf, "player", want, sizeof(want));
    if (cfg_server(buf, &srv) != 0 || !want[0]) return "the device needs a server address and a player";
    if (!same_server(&srv, &s_srv)) s_inv.next = 0; /* the settings changed: the reports need them too */
    use_server(&srv);
    if (s_st == ST_OFF && plg_once(m)) { /* a key does not wait for the next try */
        uint64_t soon = plg_mono_ms() + 1000;
        if (s_retry_at > soon) s_retry_at = soon;
    }
    player_t *p = by_want(follow(want));
    int off = plg_streq(m->command, "PowerOff");
    if (!p && off && s_st == ST_READY) { /* it is off already */
        pick_end();
        return NULL;
    }
    if (!p) return s_st == ST_READY ? "Lyrion has no such player now (is it on?)" : "not connected to Lyrion yet";

    long seek = plg_json_num(buf, "seek_step", 10, 1, 3600);
    int fwd = plg_streq(m->command, "SeekForward");
    if (fwd || plg_streq(m->command, "SeekBack")) return m->is_release ? NULL : seek_step(p, fwd ? seek : -seek);
    fwd = plg_streq(m->command, "FastForward");
    if (fwd || plg_streq(m->command, "Rewind")) { /* tapped: next or previous. Held: seek */
        if (m->is_tap) return control(p, fwd ? "next" : "previous");
        if (m->is_release) return scan_end();
        if (m->is_press || !s_scan.active) { /* a repeat with no press: its press was lost */
            scan_end();
            snprintf(s_scan.player, sizeof(s_scan.player), "%s", p->id);
            s_scan.fwd = fwd;
            s_scan.active = 1;
            s_scan.scanned = 0;
        }
        s_scan.last = plg_mono_ms();
        if (!m->is_repeat) return NULL;
        s_scan.scanned = 1;
        return seek_step(p, fwd ? seek : -seek);
    }
    if (!plg_once(m)) return NULL; /* everything else acts once per button */
    if (off) {
        const char *why = power_off(p);
        player_t *own = by_want(want);
        if (own != p) pick_end(); /* the next activity starts with the device's own player, */
        return !own || own == p ? why : power_off(own); /* which may play too */
    }
    if (plg_streq(m->command, "ShuffleToggle")) return p->known ? set_mode(p, 0, (p->shuffle + 1) % 3) : "not connected to Lyrion yet";
    if (plg_streq(m->command, "RepeatToggle")) return p->known ? set_mode(p, 1, (p->repeat + 1) % 3) : "not connected to Lyrion yet";
    static const char *const names[][2] = {{"PlayPause", "playpause"}, {"Play", "play"}, {"Pause", "pause"},
                                           {"Stop", "stop"}, {"Next", "next"}, {"Previous", "previous"}};
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++)
        if (plg_streq(m->command, names[k][0])) return control(p, names[k][1]);
    return "unknown command";
}

/* One datagram. Every command is answered, for a sequence step with stopOnError: ok once it is
 * queued. */
static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.command, "app")) { /* a question of a remote's app: before all else */
        app_ask(buf, &m);
        return;
    }
    if (plg_streq(m.action, "start_pair")) { /* the Check button */
        s_pair_until = plg_mono_ms() + PAIR_MS;
        s_pair_check = 1; /* once the device list was read: the settings may be a moment old */
        s_inv.next = 0;
        return;
    }
    const char *why = run_command(buf, &m);
    if (why && plg_once(&m)) printf("[-] " ID ": %s refused: %s\n", m.command, why);
    plg_reply(s_sock, &m, !why, why);
}

/* ---- Answers ---- */

/* code 0: closed without an answer, as the server does for a player it does not have */
static void call_done(int i, int code, const char *body, size_t len) {
    if (i >= C_ASK) {
        ask_answer(&s_ask[i - C_ASK], code, body, len);
    } else if (i == C_TELL && code != 200) {
        for (int k = 0; k < MAX_PLAYERS; k++) if (!s_p[k].known) s_p[k].told = 0;
        s_tell_at = plg_mono_ms() + RETRY_MS;
    } else if (code != 200) {
        printf("[-] " ID ": Lyrion did not take a command (%d)\n", code);
    }
}

/* ---- State reports ---- */

/* Every reported device in one report: the Hub takes one left out as unknown */
static void state_report(int fd) {
    static const char *const words[] = {"idle", "paused", "playing"};
    static const player_t none = {.elapsed = -1, .duration = -1};
    int left = 0;
    for (int i = 0; i < s_ndev; i++) left += s_dev[i].report;
    for (int i = 0; i < s_ndev; i++) {
        const dev_t_ *d = &s_dev[i];
        if (!d->report) continue;
        left--;
        const player_t *p = same_server(&d->srv, &s_srv) ? by_want(follow(d->want)) : NULL;
        if (!p || !p->known) p = &none;
        hub_state_t st = {d->id, p->known, "on", -1, -1, words[p->state], NULL};
        if (s_media == 1)
            hub_state_add_media(&st, &(hub_media_t){p->title, p->artist, p->album, elapsed_now(p), p->duration}, (size_t)left * 420);
        else hub_state_add(&st);
    }
    s_reported = plg_mono_ms();
    s_dirty = 0;
    hub_state_send(fd, ID);
}

/* ---- Main loop ---- */

static void sooner(int *timeout, uint64_t at, uint64_t now) {
    int left = at > now ? (int)(at - now) : 0;
    if (*timeout < 0 || left < *timeout) *timeout = left;
}

/* Work that is due; the time until there is more, in ms */
static int work(int fd) {
    uint64_t now = plg_mono_ms();
    if (s_scan.active && now - s_scan.last > SCAN_DEADLINE_MS) scan_end();
    if (s_inv.fd < 0 && now >= s_inv.next) {
        s_nfound = 0;
        inv_start(&s_inv);
    }
    if (s_pair_until && now >= s_pair_until) pair_end(0, "No answer from Lyrion");
    if ((s_st == ST_HELLO || s_st == ST_OPEN) && now - s_st_at > ANSWER_MS) lost("Lyrion does not answer");
    if (s_st == ST_READY && now - s_rx_at > QUIET_MS) {
        lost("Lyrion went silent, connecting again");
        s_retry_at = now;
    }
    for (int i = 0; i < C_ASK; i++) {
        if (s_call[i].fd < 0 || now - s_call[i].at <= ANSWER_MS) continue;
        call_close(i);
        call_done(i, 0, "", 0);
    }
    if (s_st == ST_OFF && s_srv.host[0] && now >= s_retry_at) do_connect();
    if (s_away_at && plg_mono_ms() >= s_away_at) {
        s_away_at = 0;
        memset(s_p, 0, sizeof(s_p));
        pick_end();
        s_dirty = 1;
    }
    if (s_pick[0]) act_look(ACT_LOOK_MS);
    tell_next();
    flush_out();
    asks_work();

    now = plg_mono_ms();
    int timeout = -1;
    sooner(&timeout, s_inv.fd >= 0 ? s_inv.deadline : s_inv.next, now);
    int reports = 0;
    for (int i = 0; i < s_ndev; i++) reports |= s_dev[i].report;
    static int reported_some; /* after the last device goes: one empty report */
    if (s_state_on && reports && s_media < 0 && now >= s_media_next) {
        s_media = hub_capability("device_state_media");
        now = plg_mono_ms();
        if (s_media < 0) s_media_next = now + 10000; /* the Hub is starting */
        else s_dirty = 1;
    }
    if (s_state_on && (reports || reported_some)) {
        uint64_t at = s_reported + (s_dirty ? STATE_COALESCE_MS : STATE_HEARTBEAT_MS);
        if (!s_reported || now >= at) {
            state_report(fd);
            reported_some = reports;
            at = now + STATE_HEARTBEAT_MS;
        }
        sooner(&timeout, at, now);
        if (reports && s_media < 0) sooner(&timeout, s_media_next, now);
    }
    if (s_pick[0]) sooner(&timeout, s_act_at + ACT_LOOK_MS, now);
    if (s_scan.active) sooner(&timeout, s_scan.last + SCAN_DEADLINE_MS + 1, now);
    if (s_pair_until) sooner(&timeout, s_pair_until, now);
    if (s_away_at) sooner(&timeout, s_away_at, now);
    for (int i = 0; i < MAX_ASKS; i++) if (s_ask[i].kind) sooner(&timeout, s_ask[i].at + APP_WAIT_MS + 1, now);
    if (s_st == ST_OFF && s_srv.host[0]) sooner(&timeout, s_retry_at, now);
    if (s_st != ST_OFF) sooner(&timeout, now + 1000, now); /* the deadlines of the connections */
    return timeout;
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_sock = fd;
    for (int i = 0; i < CALLS; i++) s_call[i].fd = -1;
    static char buf[8192];
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    s_state_on = hub && hub[0];
    while (plg_running) {
        int timeout = work(fd);
        struct pollfd p[3 + CALLS] = {{.fd = fd, .events = POLLIN}, {.fd = s_fd, .events = POLLIN},
                                      {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}};
        for (int i = 0; i < CALLS; i++) p[3 + i] = (struct pollfd){.fd = s_call[i].fd, .events = POLLIN};
        if (poll(p, 3 + CALLS, timeout) < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        /* the answers first: what comes after may close a connection, and its number then belongs to another one */
        for (int i = 0; i < CALLS; i++) if (p[3 + i].fd >= 0 && s_call[i].fd == p[3 + i].fd && p[3 + i].revents) call_read(i);
        if (p[1].fd >= 0 && s_fd == p[1].fd && p[1].revents) stream_read();
        if (p[0].revents & POLLIN) {
            ssize_t n;
            while ((n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(buf);
            }
        }
        if (p[2].fd >= 0 && s_inv.fd == p[2].fd && inv_step(&s_inv, p[2].revents, inv_device)) inv_done();
    }
    if (s_fd >= 0) close(s_fd);
    for (int i = 0; i < CALLS; i++) call_close(i);
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
