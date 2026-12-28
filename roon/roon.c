/* Roon zones over the Roon API, as Roon's own node-roon-api speaks it: "MOO" messages (a first
 * line, headers and a JSON body, much like HTTP) in binary frames of a WebSocket to the Roon
 * Server (ws://<server>:9330/api).
 *
 * The Hub registers as an extension. Roon answers "Registered" once someone presses Enable for it
 * in Roon (Settings, Extensions), with a token that is kept: later connections are let in at once.
 * One connection, kept open, carries the commands and brings the zones' state.
 *
 * A zone is found by its name. Commands go to its output, whose id stays when zones are grouped.
 * There is no volume here: a zone's level can be that of an amplifier.
 * What an app on a remote asks is in app.h.
 *
 * The token is never printed. */
#include "../common/plugin.h"
#include "../common/ws.h"
#include "../common/hub_devices.h"

#define ID "roon"
#define VERSION "0.3.0"
#define NET_TIMEOUT_MS 2000       /* connect, and any read or write of the connection */
#ifndef ANSWER_MS
#define ANSWER_MS 5000            /* an answer that Roon gives at once */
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
#ifndef QUIET_MS
#define QUIET_MS 20000            /* nothing came for this long: a ping must be answered, */
#endif
#define FRESH_MS 2000             /* before a command already after this, */
#define PROBE_MS 1500             /* within this time */
#ifndef STATE_HEARTBEAT_MS
#define STATE_HEARTBEAT_MS 25000  /* a report at least this often: the Hub wants one every 30 s */
#endif
#define STATE_COALESCE_MS 2000    /* at most one report in this time: the Hub refuses a second one within 1 s */
#define PLAY_SEEN_MS 10000        /* Roon may need this long to say that a Play plays */
#ifndef PAIR_MS
#define PAIR_MS 52000             /* the time to press Enable in Roon: less than the manifest's timeout_s */
#endif
#define JUMP_S 3                  /* a position this far from where it would have run to is a seek */
#define SCAN_DEADLINE_MS PLG_HOLD_DEADLINE_MS
#define MAX_DEVS 16
#define MAX_ZONES 16
#define QUEUE_LEN 16
#define TRANSPORT "com.roonlabs.transport:2"
#define ENABLE "in Roon, open Settings, Extensions and press Enable next to Harmony Hub"

typedef struct {
    char host[64];
    int port;
} server_t;

/* A zone that a device of the Hub names */
typedef struct {
    char want[128];           /* as configured. Empty: a free slot */
    int known;                /* Roon's zones were read since this name came */
    char zone[80], target[80]; /* Roon's ids: the zone now, and where commands go. Empty: no such zone */
    char playing[8];          /* playing, paused, idle */
    int can_pause, can_seek, shuffle, radio;
    char title[HUB_MEDIA_TEXT + 1], artist[HUB_MEDIA_TEXT + 1], album[HUB_MEDIA_TEXT + 1];
    long elapsed, duration;   /* seconds, -1 not known; elapsed as of elapsed_at */
    uint64_t elapsed_at;
    long seek;                /* seconds not sent yet; one seek is on its way at a time */
    int seek_msg;
    uint64_t seek_at, skip_at; /* of the last message, of the last key */
    uint64_t play_at;         /* the last Play or PlayPause, 0 after a Pause or Stop */
} zone_t;

typedef struct {
    char id[64], want[128];
    server_t srv;
    int report;
} dev_t_;

typedef struct {
    char call[24], args[64];  /* e.g. "control" and ",\"control\":\"play\"" */
    int zone;
    uint64_t at;
} job_t;

static server_t s_srv;        /* shortcut: one server at a time, a second one needs its own ws_t */
static zone_t s_z[MAX_ZONES];
static dev_t_ s_dev[MAX_DEVS];
static int s_ndev;
static job_t s_q[QUEUE_LEN];
static int s_qlen;

static ws_t s_ws = {.fd = -1};
enum { ST_OFF, ST_INFO, ST_WAIT, ST_ZONES, ST_READY }; /* ST_WAIT: for "Registered" */
static int s_st;
static uint64_t s_st_at;      /* when s_st came */
static uint64_t s_retry_at;
static uint64_t s_ping_at;    /* our last ping on this connection, 0 none */
static uint64_t s_away_at;    /* the connection dropped: until then the zones count as they were, 0 none */
static int s_retry_ms = RETRY_MS, s_said_away, s_said_wait;
static int s_req;             /* last request id */
static int s_info_req, s_reg_req, s_sub_req, s_get_req;
static char s_core[80], s_core_name[80], s_core_version[64];
static char s_names[300];     /* the zones Roon has, for the Check button */
static char s_in[131072];     /* one message; a longer one is cut, and what was cut is not used */

static int s_sock = -1;       /* the plugin's datagram socket, for the answers to commands */
static int s_state_on, s_dirty;
static int s_media = -1;      /* the Hub takes the media fields: 1, 0, -1 not known yet */
static uint64_t s_media_next, s_reported;
static uint64_t s_pair_until; /* the Check button waits for an answer */
static int s_pair_check;

static struct { int zone, fwd, active, scanned; uint64_t last; } s_scan;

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
    const char *p = key_at(obj, key);
    return p ? plg_json_int(p, key, dflt) : dflt;
}

static int yes(const char *obj, const char *key) {
    char v[8];
    str(obj, key, v, sizeof(v));
    return strcmp(v, "true") == 0;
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

/* ---- Connection ---- */

static void set_st(int st) {
    s_st = st;
    s_st_at = plg_mono_ms();
}

static void drop_jobs(const char *why) {
    if (s_qlen) printf("[-] " ID ": %d command(s) dropped: %s\n", s_qlen, why);
    s_qlen = 0;
    for (int i = 0; i < MAX_ZONES; i++) s_z[i].seek = 0;
}

static void asks_drop(const char *why);

static void disconnect(const char *why) {
    if (s_st != ST_OFF) printf("[-] " ID ": %s\n", why);
    ws_close(&s_ws);
    uint64_t now = plg_mono_ms();
    s_ping_at = 0;
    if (s_st == ST_READY) s_away_at = now + AWAY_MS;
    if (s_st == ST_READY && now - s_st_at > RETRY_MS) { /* not one that the server closes each time */
        s_retry_at = now + RETRY_SOON_MS;
    } else {
        s_retry_at = now + (uint64_t)s_retry_ms;
        s_retry_ms = s_retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : s_retry_ms * 2;
    }
    set_st(ST_OFF);
    for (int i = 0; i < MAX_ZONES; i++) s_z[i].known = s_z[i].seek_msg = 0;
    s_get_req = 0;
    s_dirty = 1;
}

/* A disconnect nobody asked for: also the answer to the Check button */
static void lost(const char *why) {
    disconnect(why);
    asks_drop("The connection to Roon closed");
    pair_end(0, why);
}

/* One MOO message: "REQUEST <service>/<call>", or an answer "COMPLETE <name>". 0 when sent. */
static int moo_send(const char *first, const char *req_id, const char *body) {
    char msg[2048], len[80] = "";
    if (body[0]) snprintf(len, sizeof(len), "Content-Length: %zu\nContent-Type: application/json\n", strlen(body));
    int n = snprintf(msg, sizeof(msg), "MOO/1 %s\nRequest-Id: %s\n%s\n%s", first, req_id, len, body);
    if (n < 0 || (size_t)n >= sizeof(msg)) return -1;
    if (ws_send_frame(&s_ws, 2, msg, (size_t)n) == 0) return 0;
    lost("The connection to Roon closed");
    s_retry_at = plg_mono_ms(); /* it was fine until now, and the command still waits */
    return -1;
}

/* The request's id, 0 when the connection is gone */
static int request(const char *call, const char *body) {
    char first[96], id[16];
    snprintf(first, sizeof(first), "REQUEST %s", call);
    snprintf(id, sizeof(id), "%d", ++s_req);
    return moo_send(first, id, body) == 0 ? s_req : 0;
}

static void do_connect(void) {
    /* Connect to the address found here: ws_connect() given the name would look it up again in
     * this process, and that lookup can block (plain ws, so no TLS name to check) */
    char ip[16];
    int found = plg_lookup(s_srv.host, ip, LOOKUP_MS) == 0;
    if (!found || ws_connect(&s_ws, ip, s_srv.port, "/api", NULL, NULL, NET_TIMEOUT_MS) != 0) {
        char m[200];
        if (found) snprintf(m, sizeof(m), "No Roon Server at %s:%d", s_srv.host, s_srv.port);
        else snprintf(m, sizeof(m), "The Hub cannot look up the name '%s' (quickly enough): set the server's IP address", s_srv.host);
        if (!s_said_away) printf("[-] " ID ": %s\n", m); /* once, not at every try */
        s_said_away = 1;
        lost(m);
        return;
    }
    set_st(ST_INFO);
    s_info_req = request("com.roonlabs.registry:1/info", "");
}

static int ping_waits(void) {
    return s_ping_at > s_ws.last_rx_ms;
}

static void ping(void) {
    if (ws_send_frame(&s_ws, 9, "hng", 3) == 0) {
        s_ping_at = plg_mono_ms();
        return;
    }
    lost("The connection to Roon closed");
    s_retry_at = plg_mono_ms();
}

/* Whether a command can go out now. A connection can be dead without a sign (the Hub moved from
 * Wi-Fi to Ethernet): it takes the command and nobody gets it. So a quiet one is pinged first
 * and the command waits for the answer. */
static int can_send(void) {
    if (s_st != ST_READY) return 0;
    if (plg_mono_ms() - s_ws.last_rx_ms <= FRESH_MS) return 1;
    if (!ping_waits()) ping();
    return 0;
}

static int same_server(const server_t *a, const server_t *b) {
    return a->port == b->port && strcmp(a->host, b->host) == 0;
}

static void use_server(const server_t *srv) {
    if (same_server(srv, &s_srv)) return;
    drop_jobs("the server settings changed");
    s_srv = *srv;
    if (s_st != ST_OFF) disconnect("the server settings changed");
    memset(s_z, 0, sizeof(s_z));
    s_said_away = s_said_wait = 0;
    s_away_at = 0;
    s_retry_ms = RETRY_MS;
    s_retry_at = 0;
}

/* ---- Registration ---- */

static const char *data_path(const char *name) {
    static char path[256];
    snprintf(path, sizeof(path), "%s/%s", plg_data_dir(ID), name);
    return path;
}

/* One token for each Roon Server */
static const char *token_path(void) {
    char name[96] = "token-";
    size_t n = strlen(name);
    for (const char *p = s_core; *p && n + 1 < sizeof(name); p++) name[n++] = isalnum((unsigned char)*p) ? *p : '-';
    name[n] = '\0';
    return data_path(name);
}

/* What tells this Hub from another one in Roon's list */
static void own_id(char *out, size_t sz) {
    if (plg_read_file(data_path("id"), out, sz) == 12) return;
    unsigned char r[6] = {0};
    plg_random(r, sizeof(r));
    snprintf(out, sz, "%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4], r[5]);
    if (plg_write_file(data_path("id"), out, 0600) != 0) printf("[-] " ID ": cannot save the Hub's id: %s\n", strerror(errno));
}

static void do_register(void) {
    char id[16], tok[300], esc[620], ip[INET_ADDRSTRLEN] = "?", body[1500];
    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    if (getsockname(s_ws.fd, (struct sockaddr *)&sin, &len) == 0) inet_ntop(AF_INET, &sin.sin_addr, ip, sizeof(ip));
    own_id(id, sizeof(id));
    if (plg_read_file(token_path(), tok, sizeof(tok)) <= 0) tok[0] = '\0';
    plg_json_escape(tok, esc, sizeof(esc));
    snprintf(body, sizeof(body),
             "{\"extension_id\":\"org.harmony-ng.roon.%s\",\"display_name\":\"Harmony Hub (%s)\",\"display_version\":\"" VERSION "\","
             "\"publisher\":\"Harmony-NG Community\",\"email\":\"noreply@example.com\","
             "\"website\":\"https://github.com/Harmony-NG/harmony-ng-plugins\",\"required_services\":[\"" TRANSPORT "\"],"
             "\"optional_services\":[\"com.roonlabs.browse:1\",\"com.roonlabs.image:1\"],\"provided_services\":[\"com.roonlabs.ping:1\"]%s%s%s}",
             id, ip, esc[0] ? ",\"token\":\"" : "", esc, esc[0] ? "\"" : "");
    set_st(ST_WAIT);
    s_reg_req = request("com.roonlabs.registry:1/register", body);
}

/* Not let in yet: a token that counts is answered at once */
static int not_enabled(void) {
    return s_st == ST_WAIT && plg_mono_ms() - s_st_at > ANSWER_MS / 2;
}

/* ---- Zones ---- */

static const char *follow(const char *want);
static void act_stale(void);

/* A device of the Hub has this zone */
static int wanted(const zone_t *z) {
    for (int i = 0; i < s_ndev; i++)
        if (same_server(&s_dev[i].srv, &s_srv) && (strcmp(s_dev[i].want, z->want) == 0 || strcmp(follow(s_dev[i].want), z->want) == 0)) return 1;
    return 0;
}

/* Nothing refers to this zone: no command waits for it, none is on its way */
static int unused(int i) {
    for (int k = 0; k < s_qlen; k++) if (s_q[k].zone == i) return 0;
    return !wanted(&s_z[i]) && !s_z[i].seek && !s_z[i].seek_msg && !(s_scan.active && s_scan.zone == i);
}

static void zone_clear(zone_t *z) {
    if (z->zone[0]) s_dirty = 1;
    z->zone[0] = z->target[0] = z->playing[0] = z->title[0] = z->artist[0] = z->album[0] = '\0';
    z->elapsed = z->duration = -1;
    z->seek = 0;
}

/* The slot of a zone, a new one when needed (a name no device has any more makes room). -1 when
 * all are in use. */
static int zone_get(const char *want) {
    for (int i = 0; i < MAX_ZONES; i++) if (strcmp(s_z[i].want, want) == 0) return i;
    int i = 0;
    while (i < MAX_ZONES && s_z[i].want[0]) i++;
    if (i == MAX_ZONES) for (i = 0; i < MAX_ZONES && !unused(i); i++) {}
    if (i == MAX_ZONES) return -1;
    memset(&s_z[i], 0, sizeof(s_z[i]));
    snprintf(s_z[i].want, sizeof(s_z[i].want), "%s", want);
    zone_clear(&s_z[i]);
    return i;
}

/* Whether this is the zone called want: by an output's name or id, else by its own. target: where
 * its commands go, the output when there is one that stands for it. */
static int zone_is(const char *obj, const char *want, char *target, size_t sz) {
    char v[128];
    const char *outs = val(obj, "outputs"), *first = item(outs, NULL);
    for (const char *o = first; o; o = item(outs, o)) {
        str(o, "output_id", target, sz);
        str(o, "display_name", v, sizeof(v));
        if (target[0] && (strcasecmp(v, want) == 0 || strcmp(target, want) == 0)) return 1;
    }
    str(obj, "display_name", v, sizeof(v));
    str(obj, "zone_id", target, sz);
    if (strcasecmp(v, want) != 0 && strcmp(target, want) != 0) return 0;
    if (first && !item(outs, first)) str(first, "output_id", target, sz);
    return 1;
}

static void set_text(char *to, size_t sz, const char *obj, const char *key) {
    char raw[4 * HUB_MEDIA_TEXT], clean[HUB_MEDIA_TEXT + 1];
    str(obj, key, raw, sizeof(raw));
    hub_media_text(strcmp(raw, "null") == 0 ? "" : raw, clean, sizeof(clean));
    if (strcmp(to, clean) != 0) s_dirty = 1;
    snprintf(to, sz, "%s", clean);
}

static long elapsed_now(const zone_t *z, uint64_t now) {
    if (z->elapsed < 0) return -1;
    long s = z->elapsed + (strcmp(z->playing, "playing") == 0 ? (long)((now - z->elapsed_at) / 1000) : 0);
    return z->duration >= 0 && s > z->duration ? z->duration : s;
}

/* Where the track is. The Hub hears at once of a position that did not just run on. */
static void set_elapsed(zone_t *z, long s) {
    uint64_t now = plg_mono_ms();
    long expect = elapsed_now(z, now);
    if ((s < 0) != (expect < 0) || s > expect + JUMP_S || s < expect - JUMP_S) s_dirty = 1;
    z->elapsed = s;
    z->elapsed_at = now;
}

static void zone_update(zone_t *z, const char *obj) {
    char st[16];
    str(obj, "state", st, sizeof(st));
    const char *playing = strcmp(st, "playing") == 0 || strcmp(st, "loading") == 0 ? "playing" : strcmp(st, "paused") == 0 ? "paused" : "idle";
    const char *np = val(obj, "now_playing"), *lines = val(np, "three_line"), *set = val(obj, "settings");
    long duration = num(np, "length", -1);
    if (duration <= 0) duration = -1; /* live radio */
    set_elapsed(z, duration > 0 ? num(np, "seek_position", -1) : -1);
    if (strcmp(z->playing, playing) != 0 || z->duration != duration) s_dirty = 1;
    snprintf(z->playing, sizeof(z->playing), "%s", playing);
    z->duration = duration;
    z->can_pause = yes(obj, "is_pause_allowed");
    z->can_seek = yes(obj, "is_seek_allowed");
    z->shuffle = yes(set, "shuffle");
    z->radio = yes(set, "auto_radio");
    set_text(z->title, sizeof(z->title), lines, "line1");
    set_text(z->artist, sizeof(z->artist), lines, "line2");
    set_text(z->album, sizeof(z->album), lines, "line3");
}

static void zones_update(const char *arr) {
    char id[80], target[80];
    for (const char *o = item(arr, NULL); o; o = item(arr, o)) {
        str(o, "zone_id", id, sizeof(id));
        for (int i = 0; i < MAX_ZONES && id[0]; i++) {
            zone_t *z = &s_z[i];
            if (!z->want[0]) continue;
            /* in another zone now: only when it is the same output (it was grouped) */
            if (zone_is(o, z->want, target, sizeof(target)) &&
                (!z->zone[0] || strcmp(z->zone, id) == 0 || strcmp(z->target, target) == 0)) {
                if (!z->zone[0]) s_dirty = 1;
                snprintf(z->zone, sizeof(z->zone), "%s", id);
                snprintf(z->target, sizeof(z->target), "%s", target);
                zone_update(z, o);
            } else if (strcmp(z->zone, id) == 0) {
                zone_clear(z);
            }
        }
    }
}

#include "app.h"

/* Every zone Roon has */
static void zones_all(const char *arr) {
    size_t n = 0;
    s_names[0] = '\0';
    for (const char *o = item(arr, NULL); o; o = item(arr, o)) {
        char v[128];
        str(o, "display_name", v, sizeof(v));
        int k = snprintf(s_names + n, sizeof(s_names) - n, "%s%s", n ? ", " : "", v);
        if (k < 0 || (size_t)k >= sizeof(s_names) - n) {
            s_names[n] = '\0';
            break;
        }
        n += (size_t)k;
    }
    for (int i = 0; i < MAX_ZONES; i++) if (s_z[i].want[0]) s_z[i].known = 1;
    zones_update(arr);
    s_nall = 0;
    all_update(arr);
    all_check();
}

/* Answers the Check button: are the zones of every device there? */
static void pair_zones(void) {
    if (!s_pair_until || s_pair_check) return; /* not asked, or the connection is yet to be made again */
    char m[480];
    int n = 0;
    for (int i = 0; i < s_ndev; i++) {
        if (!same_server(&s_dev[i].srv, &s_srv)) {
            pair_end(0, "Connected, but not every Roon device has the same server address and port");
            return;
        }
        int k = s_dev[i].want[0] ? zone_get(s_dev[i].want) : -1;
        if (k >= 0 && s_z[k].zone[0]) {
            n++;
            continue;
        }
        if (s_dev[i].want[0]) snprintf(m, sizeof(m), "Connected, but Roon has no zone '%s' now. It has: %s", s_dev[i].want, s_names);
        else snprintf(m, sizeof(m), "Connected. Now set the zone in the device's settings. Roon has: %s", s_names);
        pair_end(0, m);
        return;
    }
    if (n == 1) snprintf(m, sizeof(m), "Connected to Roon %s, zone '%s' found", s_core_name, s_dev[0].want);
    else snprintf(m, sizeof(m), "Connected to Roon %s, %d zones found", s_core_name, n);
    pair_end(1, m);
}

/* ---- Messages ---- */

static void on_registered(const char *body) {
    char tok[300];
    str(body, "token", tok, sizeof(tok));
    str(body, "core_id", s_core, sizeof(s_core));
    str(body, "display_name", s_core_name, sizeof(s_core_name));
    str(body, "display_version", s_core_version, sizeof(s_core_version));
    if (tok[0] && s_core[0] && plg_write_file(token_path(), tok, 0600) != 0)
        printf("[-] " ID ": cannot save Roon's token: %s\n", strerror(errno));
    printf("[+] " ID ": connected to Roon %s (%s) at %s:%d\n", s_core_name, s_core_version, s_srv.host, s_srv.port);
    set_st(ST_ZONES);
    s_said_away = s_said_wait = 0;
    s_sub_req = request(TRANSPORT "/subscribe_zones", "{\"subscription_key\":1}");
}

static void on_zones(const char *name, const char *body) {
    if (strcmp(name, "Subscribed") == 0) {
        for (int i = 0; i < MAX_ZONES; i++) zone_clear(&s_z[i]);
        set_st(ST_READY);
        s_away_at = 0;
        s_dirty = 1;
        s_retry_ms = RETRY_MS;
        zones_all(val(body, "zones"));
        for (int i = 0; i < MAX_ZONES; i++)
            if (s_z[i].want[0] && !s_z[i].zone[0]) printf("[-] " ID ": Roon has no zone '%s' now\n", s_z[i].want);
        pair_zones();
        return;
    }
    if (strcmp(name, "Changed") != 0) return;
    const char *arr = val(body, "zones_removed");
    for (const char *p = item(arr, NULL); p; p = item(arr, p)) {
        char id[80];
        item_str(p, id, sizeof(id));
        all_removed(id);
        for (int i = 0; i < MAX_ZONES; i++) if (id[0] && strcmp(s_z[i].zone, id) == 0) zone_clear(&s_z[i]);
    }
    zones_update(val(body, "zones_added"));
    zones_update(val(body, "zones_changed"));
    all_update(val(body, "zones_added"));
    all_update(val(body, "zones_changed"));
    all_check();
    arr = val(body, "zones_seek_changed");
    for (const char *p = item(arr, NULL); p; p = item(arr, p)) {
        char id[80];
        str(p, "zone_id", id, sizeof(id));
        all_seek(id, num(p, "seek_position", -1));
        for (int i = 0; i < MAX_ZONES; i++)
            if (id[0] && strcmp(s_z[i].zone, id) == 0 && s_z[i].duration > 0) set_elapsed(&s_z[i], num(p, "seek_position", -1));
    }
}

/* An answer to a request of ours. complete: the last one to it */
static void on_answer(int id, int complete, const char *name, const char *body, size_t len) {
    int ok = strcmp(name, "Success") == 0;
    if (id == s_info_req && s_st == ST_INFO) {
        str(body, "core_id", s_core, sizeof(s_core));
        if (!ok || !s_core[0]) lost("This server does not answer as Roon does");
        else do_register();
    } else if (id == s_reg_req && s_st >= ST_WAIT) {
        if (strcmp(name, "Registered") == 0) on_registered(body);
        else if (complete) lost("Roon ended the registration");
    } else if (id == s_sub_req && s_st >= ST_ZONES) {
        if (complete) lost("Roon ended the zone updates");
        else on_zones(name, body);
    } else if (id == s_get_req && s_get_req) {
        s_get_req = 0;
        if (ok) zones_all(val(body, "zones"));
    } else if (!asks_answer(id, ok, name, body, len)) {
        for (int i = 0; i < MAX_ZONES; i++) if (id == s_z[i].seek_msg) s_z[i].seek_msg = 0;
        if (!ok) printf("[-] " ID ": Roon refused a command: %s\n", name);
    }
}

static void on_message(char *msg, size_t len) {
    char verb[12], name[128], id[24] = "";
    if (sscanf(msg, "MOO/%*d %11s %127[^\n]", verb, name) != 2) return;
    char *body = strstr(msg, "\n\n");
    if (!body) return;
    body[1] = '\0';
    body += 2;
    const char *h = strstr(msg, "\nRequest-Id:");
    if (!h || sscanf(h, "\nRequest-Id: %23[^\n]", id) != 1) return;
    if (strcmp(verb, "REQUEST") == 0) { /* Roon asks the extension */
        if (strcmp(name, "com.roonlabs.ping:1/ping") == 0) moo_send("COMPLETE Success", id, "");
        else moo_send("COMPLETE InvalidRequest", id, "{\"error\":\"unknown request\"}");
        return;
    }
    on_answer(atoi(id), strcmp(verb, "COMPLETE") == 0, name, body, len - (size_t)(body - msg));
}

/* ---- Sending ---- */

/* A transport call for a zone; its request id, 0 when the connection is gone */
static int zone_call(const zone_t *z, const char *call, const char *args) {
    char path[64], esc[170], body[320];
    plg_json_escape(z->target, esc, sizeof(esc));
    snprintf(path, sizeof(path), TRANSPORT "/%s", call);
    snprintf(body, sizeof(body), "{\"zone_or_output_id\":\"%s\"%s}", esc, args);
    return request(path, body);
}

/* Everything that can go out now: the waiting commands in order, then the seeks */
static void flush_out(void) {
    uint64_t now = plg_mono_ms();
    int n = 0;
    for (int k = 0; k < s_qlen; k++) {
        job_t j = s_q[k];
        zone_t *z = &s_z[j.zone];
        if (now - j.at > JOB_TTL_MS) {
            printf("[-] " ID ": %s%s dropped: it waited too long\n", j.call, j.args);
            continue;
        }
        if (z->target[0] && can_send() && zone_call(z, j.call, j.args)) {
            printf("[+] " ID ": %s%s '%s'\n", j.call, j.args, z->want);
            continue;
        }
        s_q[n++] = j;
    }
    s_qlen = n;
    for (int i = 0; i < MAX_ZONES; i++) {
        zone_t *z = &s_z[i];
        char args[64];
        if (z->seek_msg && now - z->seek_at > ANSWER_MS) z->seek_msg = 0;
        if (z->seek && now - z->skip_at > JOB_TTL_MS) z->seek = 0;
        if (!z->seek || z->seek_msg || !z->target[0] || !can_send()) continue;
        snprintf(args, sizeof(args), ",\"how\":\"relative\",\"seconds\":%ld", z->seek);
        z->seek_at = now;
        z->seek_msg = zone_call(z, "seek", args);
        if (z->seek_msg) z->seek = 0;
    }
}

/* This and the functions below that take a command: NULL when it was taken, else why not */
static const char *push(int zone, const char *call, const char *args) {
    if (s_qlen == QUEUE_LEN) return "too many commands waiting";
    job_t *j = &s_q[s_qlen++];
    snprintf(j->call, sizeof(j->call), "%s", call);
    snprintf(j->args, sizeof(j->args), "%s", args);
    j->zone = zone;
    j->at = plg_mono_ms();
    return NULL;
}

static const char *control(int zone, const char *what) {
    zone_t *z = &s_z[zone];
    char args[64];
    if (strcmp(what, "pause") == 0 || strcmp(what, "stop") == 0) { /* a Play that still waits is over */
        int n = 0;
        for (int k = 0; k < s_qlen; k++)
            if (s_q[k].zone != zone || !strstr(s_q[k].args, "\"play")) s_q[n++] = s_q[k];
        s_qlen = n;
        if (strcmp(z->playing, "playing") == 0 && !z->can_pause) what = "stop"; /* live radio */
    }
    snprintf(args, sizeof(args), ",\"control\":\"%s\"", what);
    const char *why = push(zone, "control", args);
    if (why) return why;
    if (plg_prefix(what, "play")) {
        z->play_at = plg_mono_ms();
        s_hold_until = 0; /* the user wants it to play */
    } else if (strcmp(what, "pause") == 0 || strcmp(what, "stop") == 0) z->play_at = 0;
    if (strcmp(what, "next") == 0 || strcmp(what, "previous") == 0 || strcmp(what, "stop") == 0)
        z->seek = 0; /* seconds not sent yet were meant for the track before this */
    return NULL;
}

static const char *seek_step(zone_t *z, long seconds) {
    if (z->zone[0] && !z->can_seek) return "Roon cannot seek in this";
    z->seek += seconds;
    z->skip_at = plg_mono_ms();
    return NULL;
}

/* ---- Settings ---- */

/* The server of a device's settings. 0 when there is one. */
static int cfg_server(const char *buf, server_t *srv) {
    memset(srv, 0, sizeof(*srv));
    plg_json_str(buf, "host", srv->host, sizeof(srv->host));
    srv->port = (int)plg_json_num(buf, "port", 9330, 1, 65535);
    return srv->host[0] ? 0 : -1;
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
    plg_json_str(cfg, "zone", d->want, sizeof(d->want));
    if (cfg_server(cfg, &d->srv) != 0 || !d->id[0]) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    d->report = strcmp(v, "plugin") == 0;
    s_nfound++;
}

static void inv_done(void) {
    if (s_nfound != s_ndev || memcmp(s_dev, s_found, sizeof(dev_t_) * (size_t)s_ndev) != 0) s_dirty = 1;
    memcpy(s_dev, s_found, sizeof(s_dev));
    act_stale();
    s_ndev = s_nfound;
    /* the server in use stays while a device has it */
    int keep = 0;
    for (int i = 0; i < s_ndev; i++) if (same_server(&s_dev[i].srv, &s_srv)) keep = 1;
    if (s_ndev && !keep) use_server(&s_dev[0].srv);
    if (!s_ndev && s_srv.host[0]) use_server(&(server_t){.port = 0}); /* no device left: no connection */
    for (int i = 0; i < s_ndev; i++) if (s_dev[i].want[0] && same_server(&s_dev[i].srv, &s_srv)) zone_get(s_dev[i].want);
    if (s_pair_until && s_pair_check) {
        s_pair_check = 0;
        if (!s_ndev) pair_end(0, "Save the device with its server address first, then check again");
        else if (s_st == ST_WAIT) return; /* asking anew would take away the line whose Enable is being pressed */
        if (s_st != ST_OFF) disconnect("checking the connection");
        s_retry_ms = RETRY_MS;
        s_retry_at = 0;
    }
}

/* ---- Datagrams ---- */

static const char *scan_end(void) {
    int skipped = s_scan.active && !s_scan.scanned;
    s_scan.active = 0;
    return skipped ? control(s_scan.zone, s_scan.fwd ? "next" : "previous") : NULL;
}

static const char *power_off(int zone) {
    const zone_t *z = &s_z[zone];
    int played = z->play_at && plg_mono_ms() - z->play_at < PLAY_SEEN_MS;
    if (z->zone[0] && strcmp(z->playing, "playing") != 0 && !played) return NULL;
    return control(zone, "pause");
}

static const char *run_command(const char *buf, const plg_msg_t *m) {
    if (m->stale) return "the repeat waited too long";
    if (!m->command[0]) return "no command";
    server_t srv;
    char want[128];
    plg_json_str(buf, "zone", want, sizeof(want));
    if (cfg_server(buf, &srv) != 0 || !want[0]) return "the device needs a server address and a zone";
    if (!same_server(&srv, &s_srv)) s_inv.next = 0; /* the settings changed: the reports need them too */
    use_server(&srv);
    int i = zone_get(follow(want));
    if (i < 0) return "more zones than the plugin has room for";
    zone_t *z = &s_z[i];
    long seek = plg_json_num(buf, "seek_step", 10, 1, 3600);
    if (not_enabled()) return "Roon has not allowed this Hub yet: " ENABLE;
    if (s_st == ST_OFF && plg_once(m)) { /* a key does not wait for the next try */
        uint64_t soon = plg_mono_ms() + 1000;
        if (s_retry_at > soon) s_retry_at = soon;
    }
    if (s_st == ST_READY && z->known && !z->zone[0]) return "Roon has no such zone now (is the player on?)";

    int fwd = plg_streq(m->command, "SeekForward");
    if (fwd || plg_streq(m->command, "SeekBack")) return m->is_release ? NULL : seek_step(z, fwd ? seek : -seek);
    fwd = plg_streq(m->command, "FastForward");
    if (fwd || plg_streq(m->command, "Rewind")) { /* tapped: next or previous. Held: seek */
        if (m->is_tap) return control(i, fwd ? "next" : "previous");
        if (m->is_release) return scan_end();
        if (m->is_press || !s_scan.active) { /* a repeat with no press: its press was lost */
            scan_end();
            s_scan.zone = i;
            s_scan.fwd = fwd;
            s_scan.active = 1;
            s_scan.scanned = 0;
        }
        s_scan.last = plg_mono_ms();
        if (!m->is_repeat) return NULL;
        s_scan.scanned = 1;
        return seek_step(z, fwd ? seek : -seek);
    }
    if (!plg_once(m)) return NULL; /* everything else acts once per button */
    if (plg_streq(m->command, "PowerOff")) { /* for activities that end */
        const char *why = power_off(i);
        int other = zone_get(want);
        if (other != i) pick_end(); /* the next one starts with the device's own zone, */
        return other < 0 || other == i || !s_z[other].zone[0] ? why : power_off(other); /* which may play too */
    }
    if (plg_streq(m->command, "ShuffleToggle") || plg_streq(m->command, "RadioToggle")) {
        int sh = m->command[0] == 'S', *on = sh ? &z->shuffle : &z->radio;
        if (!z->zone[0]) return "not connected to Roon yet"; /* what to turn it to is not known */
        const char *why = push(i, "change_settings", sh ? *on ? ",\"shuffle\":false" : ",\"shuffle\":true"
                                                        : *on ? ",\"auto_radio\":false" : ",\"auto_radio\":true");
        if (!why) *on = !*on; /* so that a second press at once turns it back */
        return why;
    }
    if (plg_streq(m->command, "RepeatToggle")) return push(i, "change_settings", ",\"loop\":\"next\"");
    static const char *const names[][2] = {{"PlayPause", "playpause"}, {"Play", "play"}, {"Pause", "pause"},
                                           {"Stop", "stop"}, {"Next", "next"}, {"Previous", "previous"}};
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++)
        if (plg_streq(m->command, names[k][0])) return control(i, names[k][1]);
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

/* ---- State reports ---- */

/* Every reported device in one report: the Hub takes one left out as unknown */
static void state_report(int fd) {
    uint64_t now = plg_mono_ms();
    int left = 0;
    for (int i = 0; i < s_ndev; i++) left += s_dev[i].report;
    for (int i = 0; i < s_ndev; i++) {
        const dev_t_ *d = &s_dev[i];
        if (!d->report) continue;
        left--;
        int k = d->want[0] && same_server(&d->srv, &s_srv) ? zone_get(follow(d->want)) : -1;
        static const zone_t none = {.elapsed = -1, .duration = -1};
        const zone_t *z = k < 0 ? &none : &s_z[k];
        hub_state_t st = {d->id, (s_st == ST_READY || s_away_at) && z->zone[0], "on", -1, -1, z->playing, NULL};
        if (s_media == 1)
            hub_state_add_media(&st, &(hub_media_t){z->title, z->artist, z->album, elapsed_now(z, now), z->duration}, (size_t)left * 420);
        else hub_state_add(&st);
    }
    s_reported = now;
    s_dirty = 0;
    hub_state_send(fd, ID);
}

/* ---- Main loop ---- */

static void sooner(int *timeout, uint64_t at, uint64_t now) {
    int left = at > now ? (int)(at - now) : 0;
    if (*timeout < 0 || left < *timeout) *timeout = left;
}

/* A new device's zone: the updates tell only of changes */
static void read_new_zones(void) {
    if (s_st != ST_READY || s_get_req) return;
    for (int i = 0; i < MAX_ZONES; i++) {
        if (!s_z[i].want[0] || s_z[i].known) continue;
        s_get_req = request(TRANSPORT "/get_zones", "");
        return;
    }
}

/* Work that is due; the time until there is more, in ms */
static int work(int fd) {
    uint64_t now = plg_mono_ms();
    if (s_scan.active && now - s_scan.last > SCAN_DEADLINE_MS) scan_end();
    if (s_inv.fd < 0 && now >= s_inv.next) {
        s_nfound = 0;
        inv_start(&s_inv);
    }
    if (s_pair_until && now >= s_pair_until)
        pair_end(0, s_st == ST_WAIT ? "Roon has not allowed this Hub yet: " ENABLE ", then check again" : "No answer from Roon");
    if ((s_st == ST_INFO || s_st == ST_ZONES) && now - s_st_at > ANSWER_MS) lost("Roon does not answer");
    if (not_enabled() && !s_said_wait) {
        printf("[*] " ID ": waiting for Roon: " ENABLE "\n");
        s_said_wait = 1;
    }
    if (s_st != ST_OFF && ping_waits() && now - s_ping_at > PROBE_MS) {
        lost("Roon went silent, connecting again");
        s_retry_at = now; /* a command may wait */
    }
    /* after the check above: now is older than a ping sent here */
    if (s_st >= ST_WAIT && !ping_waits() && now - s_ws.last_rx_ms > QUIET_MS) ping();
    if (s_st == ST_OFF && s_srv.host[0] && now >= s_retry_at) do_connect();
    if (s_away_at && now >= s_away_at) {
        s_away_at = 0;
        s_dirty = 1;
    }
    read_new_zones();
    if (s_pick[0]) act_look(ACT_LOOK_MS);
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
    if (s_st != ST_OFF && ping_waits()) sooner(&timeout, s_ping_at + PROBE_MS + 1, now);
    if (s_st != ST_OFF) sooner(&timeout, now + 1000, now); /* the deadlines of the connection */
    return timeout;
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_sock = fd;
    static char buf[8192];
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    s_state_on = hub && hub[0];
    while (plg_running) {
        int timeout = work(fd);
        struct pollfd p[3] = {{.fd = fd, .events = POLLIN}, {.fd = s_ws.fd, .events = POLLIN},
                              {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}};
        int r = poll(p, 3, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (p[0].revents & POLLIN) {
            ssize_t n;
            while ((n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(buf);
            }
        }
        if (p[2].fd >= 0 && s_inv.fd == p[2].fd && inv_step(&s_inv, p[2].revents, inv_device)) inv_done();
        if (p[1].fd >= 0 && s_ws.fd == p[1].fd && p[1].revents) { /* handle() may have closed it */
            int n = ws_recv(&s_ws, s_in, sizeof(s_in));
            if (n < 0) lost("Roon closed the connection");
            else if (n >= (int)sizeof(s_in) - 1) printf("[-] " ID ": a message from Roon is too long, not used\n");
            else if (n > 0) on_message(s_in, (size_t)n);
        }
    }
    ws_close(&s_ws);
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
