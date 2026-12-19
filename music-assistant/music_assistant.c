/* Music Assistant players over its WebSocket API (ws://<server>:8095/ws): one connection, kept
 * open, carries the commands and brings the players' state.
 *
 * Music Assistant keeps the queue and the position when it unloads a paused speaker, so Play
 * here goes on where the music stopped, however long ago. It also sends a grouped player's
 * play, pause and skip to the group's leader itself.
 *
 * Volume is stepped here, not with Music Assistant's volume_up: each step moves a target, one
 * volume_set is on its way at a time, and the newest target goes next. A slow speaker lags but
 * never overshoots.
 *
 * The token is never printed. */
#include "../common/plugin.h"
#include "../common/ws.h"

#define ID "music-assistant"
#define NET_TIMEOUT_MS 2000       /* connect, and any read or write of the connection */
#ifndef RESULT_TIMEOUT_MS
#define RESULT_TIMEOUT_MS 5000    /* a volume or seek with no result: the next one goes out */
#endif
#ifndef JOB_TTL_MS
#define JOB_TTL_MS 5000           /* a command that waited this long for the connection is dropped */
#endif
#ifndef RETRY_MS
#define RETRY_MS 5000             /* connect again after this, doubled up to RETRY_MAX_MS */
#endif
#define RETRY_MAX_MS 60000
#ifndef IDLE_MS
#define IDLE_MS 60000             /* the server pings every 25 s: silent this long, it is gone */
#endif
#ifndef STATE_HEARTBEAT_MS
#define STATE_HEARTBEAT_MS 25000  /* a report at least this often: the Hub wants one every 30 s */
#endif
#define STATE_COALESCE_MS 1100    /* the Hub takes one report per second */
#ifndef INVENTORY_MS
#define INVENTORY_MS 60000        /* the Hub's device list is read again this often */
#endif
#ifndef HUB_API_PORT
#define HUB_API_PORT 8089
#endif
#define TARGET_MS 3000            /* volume steps build on the last target for this long */
#define SCAN_DEADLINE_MS PLG_HOLD_DEADLINE_MS
#define MAX_DEVS 16
#define MAX_PLAYERS 16
#define QUEUE_LEN 16

/* ---- The server, the players and the Hub's devices ---- */

typedef struct {
    char host[64], token[1024];
    int port;
} server_t;

typedef struct {
    char want[96];   /* as configured: name or player id. Empty: a free slot */
    char pid[96];    /* Music Assistant's id, empty until it was looked up */
    int asked;       /* 0 not yet, 1 by name, 2 by id, 3 found or not found */
    int available, on;
    int vol[2];      /* [0] the player, [1] its group; -1 not known */
    int muted[2];
    char playing[8]; /* playing, paused, idle; empty when not known */
    /* volume steps and seek seconds, see the top */
    int target, dirty, group;
    long seek;
    int vol_msg, seek_msg; /* message id on its way, 0 none */
    uint64_t step_at, vol_at, skip_at, seek_at; /* *_at of the last key, of the last message */
} player_t;

typedef struct {
    char id[64], want[96];
    server_t srv;
    int group, report;
} dev_t_;

typedef struct {
    char cmd[40];    /* "players/cmd/..." */
    char args[64];   /* what follows player_id, e.g. ",\"muted\":true" */
    int player;
    uint64_t at;
} job_t;

static server_t s_srv;       /* shortcut: one server at a time, a second one needs its own ws_t */
static player_t s_p[MAX_PLAYERS];
static dev_t_ s_dev[MAX_DEVS];
static int s_ndev;
static job_t s_q[QUEUE_LEN];
static int s_qlen;

static ws_t s_ws = {.fd = -1};
enum { ST_OFF, ST_AUTH, ST_READY };
static int s_st, s_refused;  /* s_refused: the server does not take this token */
static uint64_t s_retry_at, s_auth_at;
static int s_retry_ms = RETRY_MS, s_said_away;
static int s_msg;            /* last message id */
static int s_auth_msg;
static char s_version[24];
static char s_in[131072];    /* one message; a longer one is cut, and what was cut is not used */

static int s_state_on, s_dirty;
static uint64_t s_reported;
static uint64_t s_pair_until; /* the Check connection button waits for an answer */
static int s_pair_check;

static struct { int player, fwd, active, scanned, seek; uint64_t last; } s_scan;

static void pair_end(int ok, const char *msg) {
    if (!s_pair_until) return;
    s_pair_until = 0;
    plg_status(ID, ok, "start_pair", ok ? "done" : "error", msg, "");
}

/* ---- JSON ---- */

/* Where key of the object at obj starts (its quote), looking at the object's own keys only: a
 * player's name and state also occur deeper in the message. NULL when missing (or cut off). */
static const char *top(const char *obj, const char *key) {
    size_t kl = strlen(key);
    int depth = 0, is_key = 0;
    for (const char *p = obj; *p; p++) {
        if (*p == '"') {
            const char *q = p + 1;
            while (*q && *q != '"') q += *q == '\\' && q[1] ? 2 : 1;
            if (!*q) return NULL;
            if (is_key && depth == 1 && (size_t)(q - p - 1) == kl && memcmp(p + 1, key, kl) == 0) return p;
            is_key = 0;
            p = q;
        } else if (*p == '{' || *p == '[') {
            depth++;
            is_key = *p == '{';
        } else if (*p == '}' || *p == ']') {
            if (--depth == 0) return NULL;
        } else if (*p == ',') {
            /* in an array of strings this is no key, but that is deeper than 1 */
            is_key = 1;
        }
    }
    return NULL;
}

static void top_str(const char *obj, const char *key, char *out, size_t sz) {
    const char *p = top(obj, key);
    out[0] = '\0';
    if (p) plg_json_str(p, key, out, sz);
}

/* The object that is the value of key, NULL when it is none */
static const char *top_obj(const char *obj, const char *key) {
    const char *p = top(obj, key);
    if (!p) return NULL;
    p += strlen(key) + 2;
    while (*p == ' ' || *p == ':') p++;
    return *p == '{' ? p : NULL;
}

/* ---- Connection ---- */

static void drop_jobs(const char *why) {
    if (s_qlen) printf("[-] " ID ": %d command(s) dropped: %s\n", s_qlen, why);
    s_qlen = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        s_p[i].dirty = s_p[i].vol_msg = s_p[i].seek_msg = 0;
        s_p[i].seek = 0;
    }
}

static void disconnect(const char *why) {
    if (s_st != ST_OFF) printf("[-] " ID ": %s\n", why);
    ws_close(&s_ws);
    s_st = ST_OFF;
    s_retry_at = plg_mono_ms() + (uint64_t)s_retry_ms;
    s_retry_ms = s_retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : s_retry_ms * 2;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        s_p[i].asked = s_p[i].available = 0;
        s_p[i].vol_msg = s_p[i].seek_msg = 0; /* no result will come */
    }
    s_dirty = 1;
}

/* A disconnect nobody asked for: also the answer to the Check connection button */
static void lost(const char *why) {
    disconnect(why);
    pair_end(0, why);
}

static void do_connect(void) {
    if (ws_connect(&s_ws, s_srv.host, s_srv.port, "/ws", NULL, NULL, NET_TIMEOUT_MS) != 0) {
        char m[160];
        snprintf(m, sizeof(m), "No Music Assistant at %s:%d", s_srv.host, s_srv.port);
        if (!s_said_away) printf("[-] " ID ": %s\n", m); /* once, not at every try */
        s_said_away = 1;
        lost(m);
        return;
    }
    char tok[1100], req[1300];
    plg_json_escape(s_srv.token, tok, sizeof(tok));
    s_auth_msg = ++s_msg;
    snprintf(req, sizeof(req), "{\"message_id\":\"%d\",\"command\":\"auth\",\"args\":{\"token\":\"%s\"}}", s_auth_msg, tok);
    s_st = ST_AUTH;
    s_auth_at = plg_mono_ms();
    if (ws_send_text(&s_ws, req) != 0) lost("The connection closed at sign-in");
}

/* Sends a command for a player; its message id, 0 when the connection is gone */
static int command(const char *cmd, const char *key, const char *val, const char *more) {
    char v[200], req[512];
    plg_json_escape(val, v, sizeof(v));
    snprintf(req, sizeof(req), "{\"message_id\":\"%d\",\"command\":\"%s\",\"args\":{\"%s\":\"%s\"%s}}", ++s_msg, cmd,
             key, v, more);
    if (ws_send_text(&s_ws, req) != 0) {
        lost("The connection closed");
        s_retry_at = plg_mono_ms(); /* it was fine until now, and the command still waits */
        return 0;
    }
    return s_msg;
}

static int same_server(const server_t *a, const server_t *b) {
    return a->port == b->port && strcmp(a->host, b->host) == 0 && strcmp(a->token, b->token) == 0;
}

static void use_server(const server_t *srv) {
    if (same_server(srv, &s_srv)) return;
    drop_jobs("the server settings changed");
    s_srv = *srv;
    if (s_st != ST_OFF) disconnect("the server settings changed");
    memset(s_p, 0, sizeof(s_p));
    s_refused = s_said_away = 0;
    s_retry_ms = RETRY_MS;
    s_retry_at = 0;
    s_version[0] = '\0';
}

/* ---- Players ---- */

static int player_get(const char *want) {
    for (int i = 0; i < MAX_PLAYERS; i++) if (strcmp(s_p[i].want, want) == 0) return i;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (s_p[i].want[0]) continue;
        memset(&s_p[i], 0, sizeof(s_p[i]));
        snprintf(s_p[i].want, sizeof(s_p[i].want), "%s", want);
        s_p[i].vol[0] = s_p[i].vol[1] = s_p[i].muted[0] = s_p[i].muted[1] = -1;
        return i;
    }
    return -1;
}

static int tri(const char *v) {
    return strcmp(v, "true") == 0 ? 1 : strcmp(v, "false") == 0 ? 0 : -1;
}

static void set_int(int *to, int v) {
    if (*to != v) s_dirty = 1;
    *to = v;
}

/* What the message says of a player; a key that is missing (cut off) leaves what was known */
static void player_update(player_t *p, const char *obj) {
    static const char *const vol[2] = {"volume_level", "group_volume"};
    static const char *const mute[2] = {"volume_muted", "group_volume_muted"};
    char v[32];
    top_str(obj, "available", v, sizeof(v));
    if (v[0]) set_int(&p->available, tri(v) == 1);
    top_str(obj, "powered", v, sizeof(v));
    if (v[0]) set_int(&p->on, tri(v) != 0); /* null: the player has no power control */
    for (int i = 0; i < 2; i++) {
        top_str(obj, vol[i], v, sizeof(v));
        if (v[0]) set_int(&p->vol[i], strcmp(v, "null") == 0 ? -1 : atoi(v));
        top_str(obj, mute[i], v, sizeof(v));
        if (v[0]) set_int(&p->muted[i], tri(v));
    }
    top_str(obj, "playback_state", v, sizeof(v));
    if (!v[0]) return;
    if (strcmp(v, "playing") != 0 && strcmp(v, "paused") != 0 && strcmp(v, "idle") != 0) v[0] = '\0';
    if (strcmp(p->playing, v) != 0) s_dirty = 1;
    snprintf(p->playing, sizeof(p->playing), "%.7s", v);
}

static void drop_player_jobs(int i) {
    int n = 0;
    for (int k = 0; k < s_qlen; k++) if (s_q[k].player != i) s_q[n++] = s_q[k];
    s_qlen = n;
    s_p[i].dirty = 0;
    s_p[i].seek = 0;
}

/* The answer to a player's lookup, first by name, then as an id */
static void player_found(int i, const char *obj) {
    player_t *p = &s_p[i];
    char pid[96] = "";
    if (obj) top_str(obj, "player_id", pid, sizeof(pid));
    if (!pid[0] && p->asked == 1) {
        p->asked = 2;
        command("players/get", "player_id", p->want, "");
        return;
    }
    p->asked = 3;
    char m[200];
    if (!pid[0]) {
        p->pid[0] = '\0';
        printf("[-] " ID ": Music Assistant has no player '%s' (or this user may not use it)\n", p->want);
        drop_player_jobs(i);
        snprintf(m, sizeof(m), "Signed in, but there is no player '%s'", p->want);
        pair_end(0, m);
        return;
    }
    snprintf(p->pid, sizeof(p->pid), "%s", pid);
    player_update(p, obj);
    s_dirty = 1;
    printf("[+] " ID ": player '%s' is %s\n", p->want, pid);
    snprintf(m, sizeof(m), "Music Assistant %s: signed in, player '%s' found", s_version, p->want);
    pair_end(1, m);
}

/* ---- Messages ---- */

static int s_look_msg[MAX_PLAYERS]; /* message id of each player's lookup */

static void look_up(int i) {
    s_p[i].asked = 1;
    int id = command("players/get_by_name", "name", s_p[i].want, "");
    s_look_msg[i] = id;
}

static void on_result(const char *msg, int id) {
    char err[200] = "", code[16];
    top_str(msg, "error_code", code, sizeof(code));
    if (code[0]) top_str(msg, "details", err, sizeof(err));
    if (id == s_auth_msg && s_st == ST_AUTH) {
        if (code[0] && atoi(code) != 20 && atoi(code) != 21 && atoi(code) != 23) {
            printf("[-] " ID ": sign-in: %s (error %s)\n", err, code); /* starting up: tried again */
            lost("Music Assistant did not answer the sign-in");
            return;
        }
        if (code[0]) {
            /* asking again with the same token only fills the server's log */
            s_refused = 1;
            drop_jobs("not signed in");
            lost("Music Assistant refused the token (wrong or expired): make a new one and put it in the device's settings");
            return;
        }
        s_st = ST_READY;
        s_retry_ms = RETRY_MS;
        s_said_away = 0;
        printf("[+] " ID ": connected to Music Assistant %s at %s:%d\n", s_version, s_srv.host, s_srv.port);
        int any = 0;
        for (int i = 0; i < MAX_PLAYERS && s_st == ST_READY; i++) if (s_p[i].want[0]) any = 1, look_up(i);
        if (!any) pair_end(1, "Signed in. Set the player in the device's settings");
        return;
    }
    for (int i = 0; i < MAX_PLAYERS; i++) {
        player_t *p = &s_p[i];
        if (!p->want[0]) continue;
        if (id == s_look_msg[i] && p->asked && p->asked < 3) {
            int was = p->asked;
            player_found(i, code[0] ? NULL : top_obj(msg, "result"));
            if (was == 1 && p->asked == 2) s_look_msg[i] = s_msg;
            return;
        }
        if (id == p->vol_msg) p->vol_msg = 0;
        if (id == p->seek_msg) p->seek_msg = 0;
    }
    if (code[0]) printf("[-] " ID ": Music Assistant: %s (error %s)\n", err, code);
}

static void on_message(const char *msg) {
    char v[40];
    top_str(msg, "event", v, sizeof(v));
    if (v[0]) {
        if (!plg_prefix(v, "player_")) return;
        int gone = strcmp(v, "player_removed") == 0, added = strcmp(v, "player_added") == 0;
        if (!gone && !added && strcmp(v, "player_updated") != 0) return;
        char pid[96];
        top_str(msg, "object_id", pid, sizeof(pid));
        const char *data = top_obj(msg, "data");
        for (int i = 0; i < MAX_PLAYERS && s_st == ST_READY; i++) {
            if (s_p[i].pid[0] && strcmp(s_p[i].pid, pid) == 0) {
                if (gone) set_int(&s_p[i].available, 0);
                else if (data) player_update(&s_p[i], data);
            } else if (added && s_p[i].want[0] && s_p[i].asked == 3 && !s_p[i].pid[0]) {
                look_up(i);
            }
        }
        return;
    }
    top_str(msg, "message_id", v, sizeof(v));
    if (v[0]) on_result(msg, atoi(v));
    else if (top(msg, "server_version")) top_str(msg, "server_version", s_version, sizeof(s_version));
}

/* ---- Sending ---- */

/* Everything that can go out now: the waiting commands in order, then volume and seek */
static void flush_out(void) {
    uint64_t now = plg_mono_ms();
    int n = 0;
    for (int k = 0; k < s_qlen; k++) {
        job_t j = s_q[k];
        if (now - j.at > JOB_TTL_MS) {
            printf("[-] " ID ": %s dropped: it waited too long\n", j.cmd);
            continue;
        }
        if (s_st == ST_READY && s_p[j.player].asked == 3 && s_p[j.player].pid[0]) {
            if (command(j.cmd, "player_id", s_p[j.player].pid, j.args)) {
                printf("[+] " ID ": %s '%s'\n", j.cmd, s_p[j.player].want);
                continue;
            }
        }
        s_q[n++] = j;
    }
    s_qlen = n;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        player_t *p = &s_p[i];
        char more[48];
        if (p->vol_msg && now - p->vol_at > RESULT_TIMEOUT_MS) p->vol_msg = 0;
        if (p->seek_msg && now - p->seek_at > RESULT_TIMEOUT_MS) p->seek_msg = 0;
        if (p->dirty && now - p->step_at > JOB_TTL_MS) p->dirty = 0;
        if (p->seek && now - p->skip_at > JOB_TTL_MS) p->seek = 0;
        if (s_st != ST_READY || p->asked != 3 || !p->pid[0]) continue;
        if (p->dirty && !p->vol_msg) {
            snprintf(more, sizeof(more), ",\"volume_level\":%d", p->target);
            p->vol_at = now;
            p->vol_msg = command(p->group ? "players/cmd/group_volume" : "players/cmd/volume_set", "player_id", p->pid, more);
            p->dirty = !p->vol_msg;
            if (p->vol_msg) printf("[+] " ID ": volume %d '%s'\n", p->target, p->want);
        }
        if (p->seek && !p->seek_msg && s_st == ST_READY) {
            snprintf(more, sizeof(more), ",\"seconds\":%ld", p->seek);
            p->seek_at = now;
            p->seek_msg = command("players/cmd/skip", "player_id", p->pid, more);
            if (p->seek_msg) p->seek = 0;
        }
    }
}

static void push(int player, const char *cmd, const char *args) {
    if (s_qlen == QUEUE_LEN) {
        printf("[-] " ID ": too many commands waiting, %s dropped\n", cmd);
        return;
    }
    job_t *j = &s_q[s_qlen++];
    snprintf(j->cmd, sizeof(j->cmd), "players/cmd/%s", cmd);
    snprintf(j->args, sizeof(j->args), "%s", args);
    j->player = player;
    j->at = plg_mono_ms();
}

/* A volume step: from the last target while the steps go on, else from the player's volume.
 * Steps before the volume is known have nothing to start from. */
static void volume_step(player_t *p, int group, long step, int max) {
    uint64_t now = plg_mono_ms();
    int going = p->step_at && now - p->step_at < TARGET_MS && p->group == group;
    int base = going ? p->target : p->vol[group];
    if (base < 0) {
        printf("[-] " ID ": the volume of '%s' is not known\n", p->want);
        return;
    }
    long t = base + step;
    if (step > 0 && t > max) t = base > max ? base : max; /* louder than max already: up never lowers it */
    p->target = t < 0 ? 0 : (int)t;
    p->group = group;
    p->dirty = 1;
    p->step_at = now;
}

/* ---- Settings ---- */

static int json_true(const char *buf, const char *key) {
    char v[8];
    plg_json_str(buf, key, v, sizeof(v));
    return strcmp(v, "true") == 0 || strcmp(v, "1") == 0;
}

static long cfg_num(const char *buf, const char *key, long dflt, long lo, long hi) {
    long v = plg_json_int(buf, key, dflt);
    return v < lo || v > hi ? dflt : v;
}

/* The server of a device's settings. 0 when they are complete. */
static int cfg_server(const char *buf, server_t *srv) {
    memset(srv, 0, sizeof(*srv));
    plg_json_str(buf, "host", srv->host, sizeof(srv->host));
    plg_json_str(buf, "token", srv->token, sizeof(srv->token));
    srv->port = (int)cfg_num(buf, "port", 8095, 1, 65535);
    return srv->host[0] && srv->token[0] ? 0 : -1;
}

/* ---- The Hub's device list: the server to keep a connection to, the devices to report ---- */

/* GET /api/inventory from the Hub itself (no token needed on loopback), read as it comes: it can
 * be far larger than any buffer here. Of each device only its own fields and its config are
 * kept, not its commands.
 * shortcut: read every minute, so a changed setting takes up to that long (a key press brings
 * it at once); the Hub's config_changed event needs a WebSocket client to the Hub */
static struct {
    int fd, sent, depth, skip, in_str, esc, ok, n;
    size_t hdr, len, clen;
    uint64_t deadline, next;
    char head[13], dev[4096], cfg[4096]; /* the device's own fields, and its config */
    dev_t_ found[MAX_DEVS];
} s_inv = {.fd = -1};

static void inv_device(void) {
    char v[64];
    if (s_inv.len >= sizeof(s_inv.dev) - 1 || s_inv.clen >= sizeof(s_inv.cfg) - 1 || s_inv.n == MAX_DEVS) return;
    s_inv.dev[s_inv.len] = s_inv.cfg[s_inv.clen] = '\0';
    plg_json_str(s_inv.dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    dev_t_ *d = &s_inv.found[s_inv.n];
    memset(d, 0, sizeof(*d));
    plg_json_str(s_inv.dev, "id", d->id, sizeof(d->id));
    plg_json_str(s_inv.cfg, "player", d->want, sizeof(d->want));
    if (cfg_server(s_inv.cfg, &d->srv) != 0 || !d->id[0] || !d->want[0]) return;
    plg_json_str(s_inv.dev, "stateSource", v, sizeof(v));
    d->report = strcmp(v, "plugin") == 0;
    d->group = json_true(s_inv.cfg, "group_volume");
    s_inv.n++;
}

/* {"devices": [{device}, ...]}: a device is an object at depth 3 */
static void inv_char(char c) {
    if (s_inv.hdr < sizeof(s_inv.head) - 1) s_inv.head[s_inv.hdr++] = c;
    int cfg = s_inv.depth >= 4 && !s_inv.skip, keep = s_inv.depth == 3;
    if (s_inv.in_str) {
        if (s_inv.esc) s_inv.esc = 0;
        else if (c == '\\') s_inv.esc = 1;
        else if (c == '"') s_inv.in_str = 0;
    } else if (c == '"') {
        s_inv.in_str = s_inv.depth > 0; /* not in the HTTP headers */
    } else if (c == '{' || c == '[') {
        s_inv.depth++;
        if (s_inv.depth == 3) s_inv.len = s_inv.clen = 0;
        if (s_inv.depth == 4) {
            size_t n = s_inv.len;
            while (n && s_inv.len < sizeof(s_inv.dev) && s_inv.dev[n - 1] == ' ') n--;
            s_inv.skip = !(c == '{' && n >= 9 && memcmp(s_inv.dev + n - 9, "\"config\":", 9) == 0);
            keep = 1; /* the bracket itself, so that the next key follows a closed value */
        }
    } else if ((c == '}' || c == ']') && s_inv.depth > 0) {
        s_inv.depth--;
        if (s_inv.depth == 3) s_inv.skip = cfg = 0, keep = 1;
        if (s_inv.depth == 2) inv_device();
        if (s_inv.depth == 0) s_inv.ok = 1;
    }
    if (keep && s_inv.len < sizeof(s_inv.dev) - 1) s_inv.dev[s_inv.len++] = c;
    if (cfg && s_inv.clen < sizeof(s_inv.cfg) - 1) s_inv.cfg[s_inv.clen++] = c;
}

static void inv_start(void) {
    struct sockaddr_in sin;
    s_inv.next = plg_mono_ms() + INVENTORY_MS;
    s_inv.deadline = plg_mono_ms() + 5000;
    s_inv.sent = s_inv.depth = s_inv.skip = s_inv.in_str = s_inv.esc = s_inv.ok = s_inv.n = 0;
    s_inv.hdr = s_inv.len = s_inv.clen = 0;
    memset(s_inv.head, 0, sizeof(s_inv.head));
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(HUB_API_PORT);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    s_inv.fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s_inv.fd < 0) return;
    fcntl(s_inv.fd, F_SETFL, fcntl(s_inv.fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(s_inv.fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        close(s_inv.fd);
        s_inv.fd = -1;
        s_inv.next = plg_mono_ms() + 5000;
    }
}

static void inv_done(void) {
    close(s_inv.fd);
    s_inv.fd = -1;
    if (!s_inv.ok || strncmp(s_inv.head + 8, " 200", 4) != 0) { /* the Hub is starting or busy: soon again */
        s_inv.next = plg_mono_ms() + 5000;
        return;
    }
    if (s_inv.n != s_ndev || memcmp(s_dev, s_inv.found, sizeof(dev_t_) * (size_t)s_ndev) != 0) s_dirty = 1;
    memcpy(s_dev, s_inv.found, sizeof(s_dev));
    s_ndev = s_inv.n;
    /* the server in use stays while a device has it */
    int keep = 0;
    for (int i = 0; i < s_ndev; i++) if (same_server(&s_dev[i].srv, &s_srv)) keep = 1;
    if (s_ndev && !keep) use_server(&s_dev[0].srv);
    if (!s_ndev && s_srv.host[0]) use_server(&(server_t){.port = 0}); /* no device left: no connection */
    for (int i = 0; i < s_ndev; i++) if (same_server(&s_dev[i].srv, &s_srv)) player_get(s_dev[i].want);
    if (s_pair_until && s_pair_check) {
        s_pair_check = 0;
        if (!s_ndev) pair_end(0, "Save the device with its server address, token and player first, then check again");
        if (s_st != ST_OFF) disconnect("checking the connection");
        s_refused = 0;
        s_retry_ms = RETRY_MS;
        s_retry_at = 0;
    }
}

static void inv_step(short revents) {
    /* HTTP/1.0: the answer is then never chunked */
    static const char get[] = "GET /api/inventory HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    if (plg_mono_ms() >= s_inv.deadline) {
        inv_done();
        return;
    }
    if (!revents) return;
    if (!s_inv.sent) { /* the request fits the empty send buffer */
        if (send(s_inv.fd, get, sizeof(get) - 1, MSG_NOSIGNAL) != (ssize_t)sizeof(get) - 1) inv_done();
        else s_inv.sent = 1;
        return;
    }
    char buf[4096];
    ssize_t n = recv(s_inv.fd, buf, sizeof(buf), 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    for (ssize_t i = 0; i < n && !s_inv.ok; i++) inv_char(buf[i]);
    if (n <= 0 || s_inv.ok) inv_done();
}

/* ---- Datagrams ---- */

static void seek_step(player_t *p, long seconds) {
    p->seek += seconds;
    p->skip_at = plg_mono_ms();
}

static void scan_end(void) {
    if (s_scan.active && !s_scan.scanned) push(s_scan.player, s_scan.fwd ? "next" : "previous", "");
    s_scan.active = 0;
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) { /* the Check connection button */
        s_pair_until = plg_mono_ms() + 12000;
        s_pair_check = 1; /* once the device list was read: the settings may be a moment old */
        s_inv.next = 0;
        return;
    }
    if (m.stale || !m.command[0]) return;
    server_t srv;
    char want[96];
    plg_json_str(buf, "player", want, sizeof(want));
    if (cfg_server(buf, &srv) != 0 || !want[0]) {
        if (plg_once(&m)) printf("[-] " ID ": the device needs a server address, a token and a player\n");
        return;
    }
    if (!same_server(&srv, &s_srv)) s_inv.next = 0; /* the settings changed: the reports need them too */
    use_server(&srv);
    int i = player_get(want);
    if (i < 0) {
        printf("[-] " ID ": more than %d players\n", MAX_PLAYERS);
        return;
    }
    player_t *p = &s_p[i];
    int group = json_true(buf, "group_volume");
    int max = (int)cfg_num(buf, "max_volume", 100, 1, 100);
    long seek = cfg_num(buf, "seek_step", 10, 1, 3600);
    if (s_refused) {
        if (plg_once(&m)) printf("[-] " ID ": not signed in: Music Assistant refused the token\n");
        return;
    }
    if (s_st == ST_OFF && plg_once(&m)) { /* a key does not wait for the next try */
        uint64_t soon = plg_mono_ms() + 1000;
        if (s_retry_at > soon) s_retry_at = soon;
    }
    if (s_st == ST_READY && p->asked == 3 && !p->pid[0] && plg_once(&m)) p->asked = 0; /* perhaps it is there now */

    int up = plg_streq(m.command, "VolumeUp");
    if (up || plg_streq(m.command, "VolumeDown")) {
        if (m.is_release) return;
        long st = cfg_num(buf, m.is_repeat ? "hold_step" : "volume_step", 2, 1, 100);
        volume_step(p, group, up ? st : -st, max);
        return;
    }
    int fwd = plg_streq(m.command, "SeekForward");
    if (fwd || plg_streq(m.command, "SeekBack")) {
        if (!m.is_release) seek_step(p, fwd ? seek : -seek);
        return;
    }
    fwd = plg_streq(m.command, "FastForward");
    if (fwd || plg_streq(m.command, "Rewind")) { /* tapped: next or previous. Held: seek */
        if (m.is_tap) {
            push(i, fwd ? "next" : "previous", "");
        } else if (m.is_release) {
            scan_end();
        } else {
            if (m.is_press || !s_scan.active) { /* a repeat with no press: its press was lost */
                scan_end();
                s_scan.player = i;
                s_scan.fwd = fwd;
                s_scan.active = 1;
                s_scan.scanned = 0;
            }
            if (m.is_repeat) {
                s_scan.scanned = 1;
                seek_step(p, fwd ? seek : -seek);
            }
            s_scan.last = plg_mono_ms();
        }
        return;
    }
    if (!plg_once(&m)) return; /* everything else acts once per button */
    if (plg_streq(m.command, "SetVolume")) {
        p->target = m.value < 0 ? 0 : m.value > max ? max : (int)m.value;
        p->group = group;
        p->dirty = 1;
        p->step_at = plg_mono_ms();
        return;
    }
    int toggle = plg_streq(m.command, "MuteToggle"), on = plg_streq(m.command, "MuteOn");
    if (toggle || on || plg_streq(m.command, "MuteOff")) {
        if (toggle) on = p->muted[group] != 1;
        set_int(&p->muted[group], on); /* so that a second press at once turns it back */
        push(i, group ? "group_volume_mute" : "volume_mute", on ? ",\"muted\":true" : ",\"muted\":false");
        return;
    }
    if (plg_streq(m.command, "PowerOff")) { /* for activities that end */
        if (s_st == ST_READY && p->playing[0] && strcmp(p->playing, "playing") != 0) return;
        push(i, "pause", "");
        return;
    }
    static const char *const names[][2] = {{"PlayPause", "play_pause"}, {"Play", "play"}, {"Pause", "pause"},
                                           {"Stop", "stop"}, {"Next", "next"}, {"Previous", "previous"}};
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        if (!plg_streq(m.command, names[k][0])) continue;
        push(i, names[k][1], "");
        return;
    }
    printf("[-] " ID ": unknown command '%s'\n", m.command);
}

/* ---- State reports ---- */

/* Every reported device in one report: the Hub takes one left out as unknown */
static void state_report(int fd) {
    static uint64_t session, seq;
    static char states[3900];
    if (!session) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        session = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    size_t len = 1;
    states[0] = '[';
    for (int i = 0; i < s_ndev; i++) {
        const dev_t_ *d = &s_dev[i];
        if (!d->report || !same_server(&d->srv, &s_srv)) continue;
        int k = player_get(d->want);
        if (k < 0) continue;
        const player_t *p = &s_p[k];
        char id[140], one[400], vol[16] = "null", playing[16] = "null";
        int up = s_st == ST_READY && p->pid[0] && p->available;
        plg_json_escape(d->id, id, sizeof(id));
        if (up && p->vol[d->group] >= 0) snprintf(vol, sizeof(vol), "%d.%02d", p->vol[d->group] / 100, p->vol[d->group] % 100);
        if (up && p->playing[0]) snprintf(playing, sizeof(playing), "\"%s\"", p->playing);
        int n = snprintf(one, sizeof(one), "%s{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\",\"input\":null,"
                         "\"volume\":%s,\"muted\":%s,\"playing\":%s,\"app\":null}", len > 1 ? "," : "", id,
                         up ? "true" : "false", !up ? "unknown" : p->on ? "on" : "off", vol,
                         !up || p->muted[d->group] < 0 ? "null" : p->muted[d->group] ? "true" : "false", playing);
        if (n < 0 || (size_t)n >= sizeof(one) || len + (size_t)n + 2 > sizeof(states)) break;
        memcpy(states + len, one, (size_t)n);
        len += (size_t)n;
    }
    memcpy(states + len, "]", 2);
    s_reported = plg_mono_ms();
    s_dirty = 0;
    plg_state_send(fd, ID, session, ++seq, states);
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
    if (s_inv.fd < 0 && now >= s_inv.next) inv_start();
    if (s_pair_until && now >= s_pair_until) pair_end(0, "No answer from Music Assistant");
    if (s_st == ST_AUTH && now - s_auth_at > RESULT_TIMEOUT_MS) lost("No answer to the sign-in");
    if (s_st == ST_READY && now - s_ws.last_rx_ms > IDLE_MS) lost("Music Assistant went silent");
    if (s_st == ST_OFF && s_srv.host[0] && !s_refused && now >= s_retry_at) do_connect();
    for (int i = 0; i < MAX_PLAYERS && s_st == ST_READY; i++) if (s_p[i].want[0] && !s_p[i].asked) look_up(i);
    flush_out();

    now = plg_mono_ms();
    int timeout = -1;
    sooner(&timeout, s_inv.fd >= 0 ? s_inv.deadline : s_inv.next, now);
    int reports = 0;
    for (int i = 0; i < s_ndev; i++) reports |= s_dev[i].report;
    static int reported_some; /* after the last device goes: one empty report */
    if (s_state_on && (reports || reported_some)) {
        uint64_t at = s_reported + (s_dirty ? STATE_COALESCE_MS : STATE_HEARTBEAT_MS);
        if (!s_reported || now >= at) {
            state_report(fd);
            reported_some = reports;
            at = now + STATE_HEARTBEAT_MS;
        }
        sooner(&timeout, at, now);
    }
    if (s_scan.active) sooner(&timeout, s_scan.last + SCAN_DEADLINE_MS + 1, now);
    if (s_pair_until) sooner(&timeout, s_pair_until, now);
    if (s_st == ST_OFF && s_srv.host[0] && !s_refused) sooner(&timeout, s_retry_at, now);
    if (s_st != ST_OFF) sooner(&timeout, now + 1000, now); /* the deadlines of the connection */
    return timeout;
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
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
        if (p[2].fd >= 0 && s_inv.fd == p[2].fd) inv_step(p[2].revents);
        if (p[1].fd >= 0 && s_ws.fd == p[1].fd && p[1].revents) { /* handle() may have closed it */
            int n = ws_recv(&s_ws, s_in, sizeof(s_in));
            if (n < 0) lost("Music Assistant closed the connection");
            else if (n > 0 && n < (int)sizeof(s_in) - 1) on_message(s_in);
        }
    }
    ws_close(&s_ws);
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
