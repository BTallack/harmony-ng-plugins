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
#include "../common/hub_devices.h"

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
#define RETRY_SOON_MS 500         /* a connection that had worked: the first try comes this soon, */
#define AWAY_MS 4000              /* and the Hub is told of an outage that lasts this long */
#define LOOKUP_MS 500             /* the server's name */
#ifndef IDLE_MS
#define IDLE_MS 60000             /* the server pings every 25 s: silent this long, it is gone */
#endif
#ifndef STATE_HEARTBEAT_MS
#define STATE_HEARTBEAT_MS 25000  /* a report at least this often: the Hub wants one every 30 s */
#endif
#define STATE_COALESCE_MS 2000    /* at most one report in this time: the Hub refuses a second one within 1 s */
#define FRESH_MS 2000             /* quiet for longer: a ping must be answered before a command goes out, */
#define PROBE_MS 1500             /* within this time */
#define PLAY_SEEN_MS 10000         /* the server may need this long to say that a Play plays */
#define TARGET_MS 3000            /* volume steps build on the last target for this long */
#define SCAN_DEADLINE_MS PLG_HOLD_DEADLINE_MS
#define MAX_DEVS 16
#define MAX_PLAYERS 16
#define QUEUE_LEN 16
#define NO_PLAYER "Music Assistant has no such player"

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
    char title[128], artist[128], album[128]; /* as the Hub takes them; empty: none */
    double pos, pos_at;    /* the position, -1 none, and the server's time (UTC) it is of */
    uint64_t pos_rx;       /* when it came */
    double hold;           /* the position at a pause or resume since then, -1 none, and when that was */
    uint64_t hold_rx;
    long duration;         /* -1 not known */
    /* volume steps and seek seconds, see the top */
    int target, dirty, group;
    long seek;
    int look_msg, vol_msg, seek_msg, mute_msg; /* message id on its way, 0 none */
    uint64_t play_at;      /* the last Play or PlayPause, 0 after a Pause or Stop */
    uint64_t step_at, vol_at, skip_at, seek_at; /* *_at of the last key, of the last message */
    plg_msg_t held;        /* a command whose answer waits for the lookup; no id: none */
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
static uint64_t s_ping_at;   /* our last ping on this connection, 0 none */
static uint64_t s_away_at;   /* the connection dropped: until then the players count as they were, 0 none */
static int s_retry_ms = RETRY_MS, s_said_away;
static int s_msg;            /* last message id */
static int s_auth_msg;
static char s_version[24];
static char s_in[131072];    /* one message; a longer one is cut, and what was cut is not used */

static int s_sock = -1;      /* the plugin's datagram socket, for the answers to commands */
static int s_state_on, s_dirty;
static uint64_t s_reported;
static int s_media = -1;     /* the Hub takes the media fields: 1, 0, -1 not known yet */
static uint64_t s_media_next; /* when to ask the Hub again */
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

/* Answers the command that waited for this player's lookup: why not, or NULL for ok */
static void held_reply(player_t *p, const char *why) {
    plg_reply(s_sock, &p->held, !why, why);
    p->held.id[0] = '\0';
}

static void disconnect(const char *why) {
    if (s_st != ST_OFF) printf("[-] " ID ": %s\n", why);
    ws_close(&s_ws);
    uint64_t now = plg_mono_ms();
    s_ping_at = 0;
    if (s_st == ST_READY) s_away_at = now + AWAY_MS;
    if (s_st == ST_READY && now - s_auth_at > RETRY_MS) { /* not one that the server closes each time */
        s_retry_at = now + RETRY_SOON_MS;
    } else {
        s_retry_at = now + (uint64_t)s_retry_ms;
        s_retry_ms = s_retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : s_retry_ms * 2;
    }
    s_st = ST_OFF;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        s_p[i].asked = 0;
        s_p[i].vol_msg = s_p[i].seek_msg = 0; /* no result will come */
        held_reply(&s_p[i], NULL); /* the command itself waits for the next connection */
    }
    s_dirty = 1;
}

/* A disconnect nobody asked for: also the answer to the Check connection button */
static void lost(const char *why) {
    disconnect(why);
    pair_end(0, why);
}

static void do_connect(void) {
    /* Connect to the address found here: ws_connect() given the name would look it up again in
     * this process, and that lookup can block (plain ws, so no TLS name to check) */
    char ip[16];
    int found = plg_lookup(s_srv.host, ip, LOOKUP_MS) == 0;
    if (!found || ws_connect(&s_ws, ip, s_srv.port, "/ws", NULL, NULL, NET_TIMEOUT_MS) != 0) {
        char m[160];
        if (found) snprintf(m, sizeof(m), "No Music Assistant at %s:%d", s_srv.host, s_srv.port);
        else snprintf(m, sizeof(m), "The Hub cannot look up the name '%s' (quickly enough): set the server's IP address", s_srv.host);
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

static int ping_waits(void) {
    return s_ping_at > s_ws.last_rx_ms;
}

/* Whether a command can go out now. A connection can be dead without a sign (the Hub moved from
 * Wi-Fi to Ethernet): it takes the command and nobody gets it. So a quiet one is pinged first
 * and the command waits for the answer. Not ws_alive(): that blocks the keys meanwhile. */
static int can_send(void) {
    uint64_t now = plg_mono_ms();
    if (s_st != ST_READY) return 0;
    if (now - s_ws.last_rx_ms <= FRESH_MS) return 1;
    if (ping_waits()) return 0;
    if (ws_send_frame(&s_ws, 9, "hng", 3) != 0) {
        lost("The connection closed");
        s_retry_at = now;
        return 0;
    }
    s_ping_at = now;
    return 0;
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

/* A device of the Hub has this player */
static int wanted(const player_t *p) {
    for (int i = 0; i < s_ndev; i++)
        if (same_server(&s_dev[i].srv, &s_srv) && strcmp(s_dev[i].want, p->want) == 0) return 1;
    return 0;
}

/* Nothing refers to this player: no command waits for it, none is on its way */
static int unused(int i) {
    const player_t *p = &s_p[i];
    for (int k = 0; k < s_qlen; k++) if (s_q[k].player == i) return 0;
    return !wanted(p) && !p->dirty && !p->seek && !p->vol_msg && !p->seek_msg && !(s_scan.active && s_scan.player == i);
}

/* The slot of a player, a new one when needed (a name no device has any more makes room). -1
 * when all are in use. */
static int player_get(const char *want) {
    for (int i = 0; i < MAX_PLAYERS; i++) if (strcmp(s_p[i].want, want) == 0) return i;
    int i = 0;
    while (i < MAX_PLAYERS && s_p[i].want[0]) i++;
    if (i == MAX_PLAYERS) for (i = 0; i < MAX_PLAYERS && !unused(i); i++) {}
    if (i == MAX_PLAYERS) return -1;
    memset(&s_p[i], 0, sizeof(s_p[i]));
    snprintf(s_p[i].want, sizeof(s_p[i].want), "%s", want);
    s_p[i].vol[0] = s_p[i].vol[1] = s_p[i].muted[0] = s_p[i].muted[1] = -1;
    s_p[i].pos = s_p[i].duration = s_p[i].hold = -1;
    return i;
}

static int tri(const char *v) {
    return strcmp(v, "true") == 0 ? 1 : strcmp(v, "false") == 0 ? 0 : -1;
}

static void set_int(int *to, int v) {
    if (*to != v) s_dirty = 1;
    *to = v;
}

static double utc(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* A text of the media object, empty when obj is NULL or it has none */
static void media_text(const char *obj, const char *key, char *to, size_t sz) {
    char raw[512] = "", v[128];
    const char *p = obj ? top(obj, key) : NULL;
    if (p) {
        p += strlen(key) + 2;
        while (*p == ' ' || *p == ':') p++;
        if (*p == '"') top_str(obj, key, raw, sizeof(raw)); /* else null, which is no title "null" */
    }
    hub_media_text(raw, v, sizeof(v));
    if (strcmp(to, v) != 0) s_dirty = 1;
    snprintf(to, sz, "%s", v);
}

/* Seconds of the media object, -1 when obj is NULL or it has none */
static double media_num(const char *obj, const char *key) {
    char v[40] = "", *end;
    if (obj) top_str(obj, key, v, sizeof(v));
    double n = strtod(v, &end);
    return end != v && n >= 0 && n < 1e10 ? n : -1;
}

/* What plays. The server sends the position only when it jumps, with the time it is of. */
static void media_update(player_t *p, const char *obj) {
    if (!top(obj, "current_media")) return;
    const char *m = top_obj(obj, "current_media"); /* NULL: nothing is loaded */
    media_text(m, "title", p->title, sizeof(p->title));
    media_text(m, "artist", p->artist, sizeof(p->artist));
    media_text(m, "album", p->album, sizeof(p->album));
    double pos = media_num(m, "elapsed_time"), at = media_num(m, "elapsed_time_last_updated"), dur = media_num(m, "duration");
    if (at < 0) at = utc();
    double jump = pos - p->pos - (strcmp(p->playing, "playing") == 0 ? at - p->pos_at : 0);
    long duration = dur >= 1 && dur < 2e9 ? (long)dur : -1; /* 0: a radio station */
    if ((pos < 0) != (p->pos < 0) || jump > 2 || jump < -2 || duration != p->duration) s_dirty = 1;
    if (pos != p->pos || at != p->pos_at) { /* else the same one again */
        p->pos_rx = plg_mono_ms();
        p->hold = -1;
    }
    p->pos = pos;
    p->pos_at = at;
    p->duration = duration;
}

/* The position now, -1 when not known. At least the time since it came has gone by: the Hub's clock
 * can be unset, or behind the server's. */
static double position(const player_t *p) {
    double pos = p->pos, gone = utc() - p->pos_at, here = (double)(plg_mono_ms() - p->pos_rx) / 1000;
    if (gone < here) gone = here;
    if (p->hold >= 0) {
        pos = p->hold;
        gone = (double)(plg_mono_ms() - p->hold_rx) / 1000;
    }
    if (pos >= 0 && strcmp(p->playing, "playing") == 0) pos += gone;
    if (p->duration >= 0 && pos > (double)p->duration) pos = (double)p->duration;
    return pos >= 0 && pos < 2e9 ? pos : -1;
}

/* What the message says of a player; a key that is missing (cut off) leaves what was known. event: it
 * comes as it happens, not as the answer to a lookup. */
static void player_update(player_t *p, const char *obj, int event) {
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
    double pos = p->pos, at = p->pos_at;
    double was = position(p);
    media_update(p, obj);
    top_str(obj, "playback_state", v, sizeof(v));
    if (!v[0]) return;
    if (strcmp(v, "playing") != 0 && strcmp(v, "paused") != 0 && strcmp(v, "idle") != 0) v[0] = '\0';
    if (strcmp(p->playing, v) != 0) {
        s_dirty = 1;
        /* The server's queue follows the player with a delay. A player that starts now can come with the
         * time of its pause, which is no playing time, and one that stops with the position from before. */
        if (p->playing[0] && pos == p->pos && at == p->pos_at) p->hold = was;
        else if (p->playing[0] && event && strcmp(v, "playing") == 0) p->hold = p->pos;
        p->hold_rx = plg_mono_ms();
    }
    snprintf(p->playing, sizeof(p->playing), "%.7s", v);
}

static void drop_player_jobs(int i) {
    int n = 0;
    for (int k = 0; k < s_qlen; k++) if (s_q[k].player != i) s_q[n++] = s_q[k];
    s_qlen = n;
    s_p[i].dirty = 0;
    s_p[i].seek = 0;
}

/* Answers the Check connection button once the player of every device was looked up */
static void pair_players(void) {
    if (!s_pair_until || s_pair_check) return; /* not asked, or the connection is yet to be made again */
    char m[200];
    const char *name = "";
    int n = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (!s_p[i].want[0] || !wanted(&s_p[i])) continue;
        if (s_p[i].asked != 3) return;
        if (!s_p[i].pid[0]) {
            snprintf(m, sizeof(m), "Signed in, but there is no player '%s'", s_p[i].want);
            pair_end(0, m);
            return;
        }
        name = s_p[i].want;
        n++;
    }
    for (int i = 0; i < s_ndev; i++) {
        if (same_server(&s_dev[i].srv, &s_srv)) continue;
        pair_end(0, "Signed in, but not every device has the same server address, port and token");
        return;
    }
    if (n == 1) snprintf(m, sizeof(m), "Music Assistant %s: signed in, player '%s' found", s_version, name);
    else snprintf(m, sizeof(m), "Music Assistant %s: signed in, %d players found", s_version, n);
    pair_end(1, m);
}

/* The answer to a player's lookup, first by name, then as an id */
static void player_found(int i, const char *obj) {
    player_t *p = &s_p[i];
    char pid[96] = "";
    if (obj) top_str(obj, "player_id", pid, sizeof(pid));
    if (!pid[0] && p->asked == 1) {
        p->asked = 2;
        p->look_msg = command("players/get", "player_id", p->want, "");
        return;
    }
    p->asked = 3;
    if (!pid[0]) {
        p->pid[0] = '\0';
        printf("[-] " ID ": Music Assistant has no player '%s' (or this user may not use it)\n", p->want);
        drop_player_jobs(i);
        held_reply(p, NO_PLAYER);
        pair_players();
        return;
    }
    snprintf(p->pid, sizeof(p->pid), "%s", pid);
    player_update(p, obj, 0);
    s_dirty = 1;
    printf("[+] " ID ": player '%s' is %s\n", p->want, pid);
    held_reply(p, NULL);
    pair_players();
}

/* ---- Messages ---- */

static void look_up(int i) {
    s_p[i].asked = 1;
    s_p[i].look_msg = command("players/get_by_name", "name", s_p[i].want, "");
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
        s_away_at = 0;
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
        if (id == p->look_msg && p->asked && p->asked < 3) {
            player_found(i, code[0] ? NULL : top_obj(msg, "result"));
            return;
        }
        if (id == p->vol_msg) p->vol_msg = 0;
        if (id == p->seek_msg) p->seek_msg = 0;
        if (id == p->mute_msg) {
            p->mute_msg = 0;
            if (code[0]) look_up(i); /* refused: the mute shown is not so, the player is read again */
        }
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
                else if (data) player_update(&s_p[i], data, 1);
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
        if (can_send() && s_p[j.player].asked == 3 && s_p[j.player].pid[0]) {
            int id = command(j.cmd, "player_id", s_p[j.player].pid, j.args);
            if (id) {
                if (strstr(j.cmd, "mute")) s_p[j.player].mute_msg = id;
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
        if ((!p->dirty && !p->seek) || !can_send() || p->asked != 3 || !p->pid[0]) continue;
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

/* This and the functions below that take a command: NULL when it was taken, else why not */
static const char *push(int player, const char *cmd, const char *args) {
    if (strcmp(cmd, "pause") == 0 || strcmp(cmd, "stop") == 0) { /* a Play that still waits is over */
        int n = 0;
        for (int k = 0; k < s_qlen; k++)
            if (s_q[k].player != player || !strstr(s_q[k].cmd, "/play")) s_q[n++] = s_q[k];
        s_qlen = n;
    }
    if (s_qlen == QUEUE_LEN) return "too many commands waiting";
    job_t *j = &s_q[s_qlen++];
    snprintf(j->cmd, sizeof(j->cmd), "players/cmd/%s", cmd);
    snprintf(j->args, sizeof(j->args), "%s", args);
    j->player = player;
    j->at = plg_mono_ms();
    /* seconds not sent yet were meant for the track before this */
    if (strcmp(cmd, "next") == 0 || strcmp(cmd, "previous") == 0 || strcmp(cmd, "stop") == 0) s_p[player].seek = 0;
    return NULL;
}

/* A volume step: from the last target while the steps go on, else from the player's volume.
 * Steps before the volume is known have nothing to start from. */
static const char *volume_step(player_t *p, int group, long step, int max) {
    uint64_t now = plg_mono_ms();
    int going = p->step_at && now - p->step_at < TARGET_MS && p->group == group;
    int base = going ? p->target : p->vol[group];
    if (base < 0) return "the player's volume is not known";
    long t = base + step;
    if (step > 0 && t > max) t = base > max ? base : max; /* louder than max already: up never lowers it */
    p->target = t < 0 ? 0 : (int)t;
    p->group = group;
    p->dirty = 1;
    p->step_at = now;
    return NULL;
}

/* ---- Settings ---- */

/* The server of a device's settings. 0 when they are complete. */
static int cfg_server(const char *buf, server_t *srv) {
    memset(srv, 0, sizeof(*srv));
    plg_json_str(buf, "host", srv->host, sizeof(srv->host));
    plg_json_str(buf, "token", srv->token, sizeof(srv->token));
    srv->port = (int)plg_json_num(buf, "port", 8095, 1, 65535);
    return srv->host[0] && srv->token[0] ? 0 : -1;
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
    if (cfg_server(cfg, &d->srv) != 0 || !d->id[0] || !d->want[0]) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    d->report = strcmp(v, "plugin") == 0;
    d->group = plg_json_true(cfg, "group_volume");
    s_nfound++;
}

static void inv_done(void) {
    if (s_nfound != s_ndev || memcmp(s_dev, s_found, sizeof(dev_t_) * (size_t)s_ndev) != 0) s_dirty = 1;
    memcpy(s_dev, s_found, sizeof(s_dev));
    s_ndev = s_nfound;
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

/* ---- Datagrams ---- */

static void seek_step(player_t *p, long seconds) {
    p->seek += seconds;
    p->skip_at = plg_mono_ms();
}

static const char *scan_end(void) {
    int skip = s_scan.active && !s_scan.scanned;
    s_scan.active = 0;
    return skip ? push(s_scan.player, s_scan.fwd ? "next" : "previous", "") : NULL;
}

/* *player: whose command it is, once known */
static const char *run_command(const char *buf, const plg_msg_t *m, player_t **player) {
    if (m->stale) return "the repeat waited too long";
    if (!m->command[0]) return "no command";
    server_t srv;
    char want[96];
    plg_json_str(buf, "player", want, sizeof(want));
    if (cfg_server(buf, &srv) != 0 || !want[0]) return "the device needs a server address, a token and a player";
    if (!same_server(&srv, &s_srv)) s_inv.next = 0; /* the settings changed: the reports need them too */
    use_server(&srv);
    int i = player_get(want);
    if (i < 0) return "more players than the plugin has room for";
    player_t *p = *player = &s_p[i];
    int group = plg_json_true(buf, "group_volume");
    int max = (int)plg_json_num(buf, "max_volume", 100, 1, 100);
    long seek = plg_json_num(buf, "seek_step", 10, 1, 3600);
    if (s_refused) return "Music Assistant refused the token";
    if (s_st == ST_OFF && plg_once(m)) { /* a key does not wait for the next try */
        uint64_t soon = plg_mono_ms() + 1000;
        if (s_retry_at > soon) s_retry_at = soon;
    }
    if (s_st == ST_READY && p->asked == 3 && !p->pid[0]) {
        if (!plg_once(m)) return NO_PLAYER;
        p->asked = 0; /* looked up again: perhaps it is there now */
    }

    int up = plg_streq(m->command, "VolumeUp");
    if (up || plg_streq(m->command, "VolumeDown")) {
        if (m->is_release) return NULL;
        long st = plg_json_num(buf, m->is_repeat ? "hold_step" : "volume_step", 2, 1, 100);
        return volume_step(p, group, up ? st : -st, max);
    }
    int fwd = plg_streq(m->command, "SeekForward");
    if (fwd || plg_streq(m->command, "SeekBack")) {
        if (!m->is_release) seek_step(p, fwd ? seek : -seek);
        return NULL;
    }
    fwd = plg_streq(m->command, "FastForward");
    if (fwd || plg_streq(m->command, "Rewind")) { /* tapped: next or previous. Held: seek */
        if (m->is_tap) return push(i, fwd ? "next" : "previous", "");
        if (m->is_release) return scan_end();
        if (m->is_press || !s_scan.active) { /* a repeat with no press: its press was lost */
            scan_end();
            s_scan.player = i;
            s_scan.fwd = fwd;
            s_scan.active = 1;
            s_scan.scanned = 0;
        }
        if (m->is_repeat) {
            s_scan.scanned = 1;
            seek_step(p, fwd ? seek : -seek);
        }
        s_scan.last = plg_mono_ms();
        return NULL;
    }
    if (!plg_once(m)) return NULL; /* everything else acts once per button */
    if (plg_streq(m->command, "SetVolume")) {
        p->target = m->value < 0 ? 0 : m->value > max ? max : (int)m->value;
        p->group = group;
        p->dirty = 1;
        p->step_at = plg_mono_ms();
        return NULL;
    }
    const char *why;
    int toggle = plg_streq(m->command, "MuteToggle"), on = plg_streq(m->command, "MuteOn");
    if (toggle || on || plg_streq(m->command, "MuteOff")) {
        if (toggle) on = p->muted[group] != 1;
        why = push(i, group ? "group_volume_mute" : "volume_mute", on ? ",\"muted\":true" : ",\"muted\":false");
        if (!why) set_int(&p->muted[group], on); /* so that a second press at once turns it back */
        return why;
    }
    if (plg_streq(m->command, "PowerOff")) { /* for activities that end */
        int played = p->play_at && plg_mono_ms() - p->play_at < PLAY_SEEN_MS;
        if (s_st == ST_READY && p->playing[0] && strcmp(p->playing, "playing") != 0 && !played) return NULL;
        why = push(i, "pause", "");
        if (!why) p->play_at = 0;
        return why;
    }
    static const char *const names[][2] = {{"PlayPause", "play_pause"}, {"Play", "play"}, {"Pause", "pause"},
                                           {"Stop", "stop"}, {"Next", "next"}, {"Previous", "previous"}};
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        if (!plg_streq(m->command, names[k][0])) continue;
        why = push(i, names[k][1], "");
        if (!why && k < 2) p->play_at = plg_mono_ms(); /* PlayPause, Play */
        else if (!why && k < 4) p->play_at = 0;        /* Pause, Stop */
        return why;
    }
    return "unknown command";
}

/* One datagram. Every command is answered, for a sequence step with stopOnError: ok once it is
 * queued, after the player's lookup when that is on its way. */
static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) { /* the Check connection button */
        s_pair_until = plg_mono_ms() + 12000;
        s_pair_check = 1; /* once the device list was read: the settings may be a moment old */
        s_inv.next = 0;
        return;
    }
    player_t *p = NULL;
    const char *why = run_command(buf, &m, &p);
    if (why && plg_once(&m)) printf("[-] " ID ": %s refused: %s\n", m.command, why);
    if (!why && s_st == ST_READY && p->asked != 3 && plg_once(&m) && !p->held.id[0]) p->held = m;
    else plg_reply(s_sock, &m, !why, why);
}

/* ---- State reports ---- */

/* Every reported device in one report: the Hub takes one left out as unknown */
static void state_report(int fd) {
    for (int i = 0; i < s_ndev; i++) {
        const dev_t_ *d = &s_dev[i];
        if (!d->report || !same_server(&d->srv, &s_srv)) continue;
        int k = player_get(d->want);
        if (k < 0) continue;
        const player_t *p = &s_p[k];
        int here = (s_st == ST_READY || s_away_at) && p->pid[0] && p->available;
        hub_state_t st = {d->id, here, p->on ? "on" : "off", p->vol[d->group], p->muted[d->group], p->playing, NULL};
        if (s_media != 1 || (strcmp(p->playing, "playing") != 0 && strcmp(p->playing, "paused") != 0)) {
            hub_state_add(&st); /* idle: what the queue still holds does not play. The Hub clears what an entry leaves out */
            continue;
        }
        size_t keep = 0; /* an entry of this plugin is less than 160 bytes and its id, escaped */
        for (int j = i + 1; j < s_ndev; j++) keep += 160 + 2 * strlen(s_dev[j].id);
        hub_state_add_media(&st, &(hub_media_t){p->title, p->artist, p->album, (long)position(p), p->duration}, keep);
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
    if (s_pair_until && now >= s_pair_until) pair_end(0, "No answer from Music Assistant");
    if (s_st == ST_AUTH && now - s_auth_at > RESULT_TIMEOUT_MS) lost("No answer to the sign-in");
    if (s_st == ST_READY && now - s_ws.last_rx_ms > IDLE_MS) lost("Music Assistant went silent");
    if (s_st == ST_READY && ping_waits() && now - s_ping_at > PROBE_MS) {
        lost("Music Assistant does not answer, connecting again");
        s_retry_at = now; /* a command waits */
    }
    if (s_st == ST_OFF && s_srv.host[0] && !s_refused && now >= s_retry_at) do_connect();
    if (s_away_at && now >= s_away_at) {
        s_away_at = 0;
        s_dirty = 1;
    }
    for (int i = 0; i < MAX_PLAYERS && s_st == ST_READY; i++) if (s_p[i].want[0] && !s_p[i].asked) look_up(i);
    flush_out();

    now = plg_mono_ms();
    int timeout = -1;
    sooner(&timeout, s_inv.fd >= 0 ? s_inv.deadline : s_inv.next, now);
    int reports = 0;
    for (int i = 0; i < s_ndev; i++) reports |= s_dev[i].report;
    static int reported_some; /* after the last device goes: one empty report */
    if (s_state_on && reports && s_media < 0) {
        if (now >= s_media_next) {
            s_media = hub_capability("device_state_media");
            now = plg_mono_ms();
            s_media_next = now + RETRY_MS;
            if (s_media >= 0) printf("[*] " ID ": the Hub %s title, artist, album and position\n", s_media ? "takes" : "is older than 4.1 and gets no");
            if (s_media == 1) s_dirty = 1;
        }
        if (s_media < 0) sooner(&timeout, s_media_next, now); /* the Hub is starting */
    }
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
    if (s_away_at) sooner(&timeout, s_away_at, now);
    if (s_st == ST_OFF && s_srv.host[0] && !s_refused) sooner(&timeout, s_retry_at, now);
    if (s_st == ST_READY && ping_waits()) sooner(&timeout, s_ping_at + PROBE_MS + 1, now);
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
