/* Samsung Smart TV (Tizen, 2016 and later) over the TV's remote control WebSocket:
 * wss://<tv>:8002 with a token the TV gives once the user allows the Hub on the TV screen
 * (2018 and later), or ws://<tv>:8001 without one (2016, 2017). Keys (tap and hold), app
 * launch, text, power state over http://<tv>:8001/api/v2/ (also reported to the Hub),
 * Wake-on-LAN when the TV is off the network. On TVs that have it also IP Control, for what the
 * remote control cannot do (control.h). One poll() loop, no threads. Remote control protocol as in samsungtvws (MIT). */
#define PRIVATE_LOG
#define HUB_INPUTS input_command /* the device's inputs, for the state report */
#define HUB_LINKS /* the devices linked to it, for the volume (links.h) */
#include "events.h"
#include "hub_devices.h"
#include "lookup.h"
#include "net_up.h"
#include "tls.h"
#include "samsung_ipc.h"
#include "upnp_volume.h"
#include "ws.h"
#include "wol.h"

#define ID "samsung-tv"
#define CONNECT_MS 2000
#define READY_WAIT_MS 2500  /* a connect waits this long for the TV's "connect" event */
#ifndef IDLE_PING_MS
#define IDLE_PING_MS 20000  /* a send after this long without a frame checks the link first */
#endif
/* The name the TV shows in its list of allowed devices: the Hub's name ("hub_name" in every
 * datagram, the Hub Name in its settings), this on firmware that sends none */
#define DEFAULT_HUB_NAME "Harmony-NG Hub"
static char s_hub_name[64] = DEFAULT_HUB_NAME;

static tls_conn_t s_tls;
static ws_t s_ws = { .fd = -1 };
static struct {
    char host[64];
    int port;
    int ready;           /* the TV sent ms.channel.connect: it takes commands */
} s_tv;
static ipc_t s_ipc; /* IP Control: one request at a time, for all TVs */

/* A pairing. The TV asks its user twice, for the remote control and for IP Control, and one press
 * of the button handles one question: the Hub waits 60 s at most. */
enum { PAIR_REMOTE, PAIR_LIST, PAIR_LOOK, PAIR_ASK, PAIR_CHECK };
static struct {
    char host[64];       /* empty: none */
    struct in_addr ip;
    uint64_t until_ms;
    int stage;           /* waiting for: Allow for the remote, the device's settings, IP Control, its Allow,
                          * and what the TV can do */
    int asked;           /* the TV asked its user already */
    int ports[2], port;  /* where IP Control may be, and which of them is tried */
} s_pair;
static struct { char key[48]; uint64_t last_ms; } s_held;   /* key down on the TV (Press sent) */
static const char *s_data;
static int s_probe, s_probe_ipc; /* --probe: only looking, without a Hub; the port where IP Control answered */

/* The addresses of the TVs. What needs one that is not known yet waits in s_wait. */
#define N_NAMES 10
static lookup_t s_name[N_NAMES];

static lookup_t *name_of(const char *host) {
    lookup_t *l = NULL;
    for (int i = 0; i < N_NAMES; i++) {
        if (s_name[i].host[0] && plg_streq(s_name[i].host, host)) return &s_name[i];
        if (!l || (l->host[0] && (!s_name[i].host[0] || s_name[i].ended < l->ended))) l = &s_name[i];
    }
    lookup_stop(l);
    memset(l, 0, sizeof(*l));
    snprintf(l->host, sizeof(l->host), "%s", host);
    return l;
}

/* The address of host as text, "" when it is not known now */
static const char *addr_of(const char *host, char ip[16]) {
    lookup_t *l = name_of(host);
    ip[0] = '\0';
    lookup_ip(l);
    if (l->ip.s_addr) inet_ntop(AF_INET, &l->ip, ip, 16);
    return ip;
}

/* For the log: no address in it */
static const char *tv_name(const char *host);

static void path_for(const char *kind, const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s-%s", s_data, kind, host);
}

static void tv_close(void) {
    ws_close(&s_ws);
    s_tv.ready = 0;
    s_tv.host[0] = '\0';
}

static void pair_end(int ok, const char *msg) {
    if (s_pair.stage == PAIR_LOOK || s_pair.stage == PAIR_ASK) ipc_stop(&s_ipc);
    if (!s_probe) plg_status(ID, ok, "start_pair", ok ? "done" : "error", msg, "");
    printf("[%c] " ID ": %s\n", ok ? '+' : '-', msg);
    s_pair.host[0] = '\0';
}

/* The pairing of host waits for the TV to allow the remote control */
static int pairing_remote(const char *host) {
    return s_pair.host[0] && s_pair.stage == PAIR_REMOTE && strcmp(s_pair.host, host) == 0;
}

/* The name as the TV wants it in the query: base64, URL-encoded (as samsungtvws sends it) */
static void client_name_query(char *out, size_t out_sz) {
    char b64[100];
    plg_base64((const unsigned char *)s_hub_name, strlen(s_hub_name), b64, sizeof(b64));
    size_t o = 0;
    for (const char *c = b64; *c && o + 4 < out_sz; c++) {
        if (*c == '+' || *c == '/' || *c == '=') o += (size_t)snprintf(out + o, out_sz - o, "%%%02X", (unsigned char)*c);
        else out[o++] = *c;
    }
    out[o] = '\0';
}

/* The Hub's name of a datagram. A new one closes the connection: the next one registers under it
 * (the TV sees a new client, asks once, then keeps its token). */
static void take_hub_name(const char *buf) {
    char name[64];
    plg_json_str(buf, "hub_name", name, sizeof(name));
    if (!name[0]) snprintf(name, sizeof(name), "%s", DEFAULT_HUB_NAME);
    if (strcmp(name, s_hub_name) == 0) return;
    snprintf(s_hub_name, sizeof(s_hub_name), "%s", name);
    if (s_ws.fd >= 0) {
        printf("[*] " ID ": the Hub is now \"%s\": the TV will ask to allow it once\n", s_hub_name);
        tv_close();
    }
}

/* The token the TV issued to this connection: data.token. Its connect event lists the clients it
 * knows first, each with its own token ("clients":[{"attributes":{"name":...,"token":...}},...]),
 * so the first "token" in the message is another client's: the list is skipped. Empty when the
 * TV issued none (it accepted the token the plugin sent). */
static void issued_token(const char *msg, char *out, size_t out_sz) {
    const char *p = strstr(msg, "\"clients\":");
    if (p) p = strchr(p, '[');
    if (!p) {
        plg_json_str(msg, "token", out, out_sz);
        return;
    }
    int depth = 0, in_str = 0;
    for (; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = 0;
        } else if (*p == '"') {
            in_str = 1;
        } else if (*p == '[' || *p == '{') {
            depth++;
        } else if ((*p == ']' || *p == '}') && --depth == 0) {
            p++;
            break;
        }
    }
    plg_json_str(p, "token", out, out_sz);
}

static void apps_list(const char *msg);
/* An event from the TV */
static void on_msg(const char *msg) {
    char event[64];
    plg_json_str(msg, "event", event, sizeof(event));
    if (strcmp(event, "ms.channel.connect") == 0) {
        s_tv.ready = 1;
        char token[64], path[200], old[80] = "", ip[16];
        issued_token(msg, token, sizeof(token));
        if (token[0]) {
            path_for("token", s_tv.host, path, sizeof(path));
            plg_read_file(path, old, sizeof(old));
            if (plg_write_file(path, token, 0600) == 0) printf("[*] " ID ": token of %s saved\n", tv_name(s_tv.host));
        }
        printf("[+] " ID ": connected to %s, port %d\n", tv_name(s_tv.host), s_tv.port);
        wol_learn_at(s_data, s_tv.host, addr_of(s_tv.host, ip));
        if (pairing_remote(s_tv.host)) {
            if (token[0] && strcmp(token, old) != 0) s_pair.asked = 1; /* a TV that knows the Hub gives no new token */
            s_pair.stage = PAIR_LIST;
        }
    } else if (strcmp(event, "ms.channel.unauthorized") == 0 || strcmp(event, "ms.channel.timeOut") == 0) {
        printf("[-] " ID ": %s refused the Hub (%s): allow it on the TV, or in its Device Connection Manager\n",
               tv_name(s_tv.host), event);
        if (pairing_remote(s_tv.host)) pair_end(0, "The TV refused the Hub (Deny on the TV, or no answer)");
        tv_close();
    } else if (strcmp(event, "ed.installedApp.get") == 0) {
        apps_list(msg);
    }
}

/* Reads every frame waiting (socket and TLS buffer) */
static void pump(int wait_ms) {
    static char msg[24576]; /* the list of apps is the longest */
    uint64_t end = plg_mono_ms() + (uint64_t)wait_ms;
    do {
        struct pollfd pfd = { .fd = s_ws.fd, .events = POLLIN };
        int left = (int)(end - plg_mono_ms());
        if (s_ws.fd < 0) return;
        if (!ws_pending(&s_ws) && poll(&pfd, 1, left > 0 ? left : 0) <= 0) {
            if (wait_ms) continue;
            return;
        }
        if (ws_recv(&s_ws, msg, sizeof(msg)) < 0) {
            printf("[*] " ID ": the TV closed the connection\n");
            tv_close();
            return;
        }
        on_msg(msg);
    } while (!s_tv.ready && plg_mono_ms() < end);
}

/* Connection to host (TLS on 8002, plain on 8001), with the saved token. 0 when the TV takes
 * commands; -1 when it is off the network, refuses, or still shows its Allow prompt (the
 * connection stays open for the answer). */
static int tv_connect(const char *host, int port) {
    if (s_ws.fd >= 0 && strcmp(s_tv.host, host) == 0 && s_tv.port == port) {
        if (s_tv.ready && ws_alive(&s_ws, IDLE_PING_MS, 1000, on_msg)) return 0;
        if (!s_tv.ready && s_ws.fd >= 0) return -1; /* the Allow prompt is still up */
    }
    tv_close();
    char token[80] = "", path[512], pin[200], ip[16];
    if (!addr_of(host, ip)[0]) return -1;
    path_for("token", host, pin, sizeof(pin));
    plg_read_file(pin, token, sizeof(token));
    int secure = port != 8001;
    char name_q[160];
    client_name_query(name_q, sizeof(name_q));
    snprintf(path, sizeof(path), "/api/v2/channels/samsung.remote.control?name=%s%s%s", name_q,
             secure && token[0] ? "&token=" : "", secure ? token : "");
    path_for("tv", host, pin, sizeof(pin));
    strncat(pin, ".pin", sizeof(pin) - strlen(pin) - 1);
    snprintf(s_tv.host, sizeof(s_tv.host), "%s", host);
    s_tv.port = port;
    s_tls.x.got[0] = '\0';
    int r = ws_connect(&s_ws, ip, port, path, secure ? &s_tls : NULL, pin, CONNECT_MS);
    if (r != 0 && secure && pairing_remote(host) && s_tls.x.got[0] && s_tls.x.expect[0] && strcmp(s_tls.x.got, s_tls.x.expect) != 0) {
        /* the user pairs: a TV with a new key is taken, but it does not get the token of the old one */
        unlink(pin);
        path_for("token", host, pin, sizeof(pin));
        unlink(pin);
        path_for("tv", host, pin, sizeof(pin));
        strncat(pin, ".pin", sizeof(pin) - strlen(pin) - 1);
        path[strcspn(path, "&")] = '\0';
        r = ws_connect(&s_ws, ip, port, path, &s_tls, pin, CONNECT_MS);
    }
    if (r != 0) {
        lookup_doubt(name_of(host));
        s_tv.host[0] = '\0';
        return -1;
    }
    pump(READY_WAIT_MS);
    if (s_tv.ready) return 0;
    if (s_ws.fd >= 0) printf("[*] " ID ": %s shows its Allow prompt: accept the Hub on the TV\n", tv_name(host));
    return -1;
}

static int send_json(const char *host, int port, const char *json) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (tv_connect(host, port) != 0) return -1;
        if (ws_send_text(&s_ws, json) == 0) return 0;
        tv_close(); /* the write failed: one new connection */
    }
    return -1;
}

static int send_key(const char *host, int port, const char *cmd, const char *key) {
    char json[256];
    snprintf(json, sizeof(json),
             "{\"method\":\"ms.remote.control\",\"params\":{\"Cmd\":\"%s\",\"DataOfCmd\":\"%s\","
             "\"Option\":\"false\",\"TypeOfRemote\":\"SendRemoteKey\"}}", cmd, key);
    return send_json(host, port, json);
}

static void release_held(void) {
    if (!s_held.key[0]) return;
    send_key(s_tv.host, s_tv.port, "Release", s_held.key);
    s_held.key[0] = '\0';
}

typedef struct { const char *name, *key; } map_t;
static const map_t s_keys[] = {
    {"Up", "KEY_UP"}, {"DirectionUp", "KEY_UP"}, {"Down", "KEY_DOWN"}, {"DirectionDown", "KEY_DOWN"},
    {"Left", "KEY_LEFT"}, {"DirectionLeft", "KEY_LEFT"}, {"Right", "KEY_RIGHT"}, {"DirectionRight", "KEY_RIGHT"},
    {"Select", "KEY_ENTER"}, {"OK", "KEY_ENTER"}, {"Enter", "KEY_ENTER"}, {"Back", "KEY_RETURN"},
    {"Return", "KEY_RETURN"}, {"Exit", "KEY_EXIT"}, {"Home", "KEY_HOME"}, {"Menu", "KEY_MENU"},
    {"Settings", "KEY_MENU"}, {"Tools", "KEY_TOOLS"}, {"Options", "KEY_TOOLS"}, {"Info", "KEY_INFO"},
    {"Guide", "KEY_GUIDE"}, {"Captions", "KEY_CAPTION"}, {"Subtitles", "KEY_CAPTION"},
    {"VolumeUp", "KEY_VOLUP"}, {"VolumeDown", "KEY_VOLDOWN"}, {"VolumeMute", "KEY_MUTE"}, {"Mute", "KEY_MUTE"},
    {"ChannelUp", "KEY_CHUP"}, {"ChannelDown", "KEY_CHDOWN"}, {"LastChannel", "KEY_PRECH"},
    {"ChannelList", "KEY_CH_LIST"}, {"Input", "KEY_SOURCE"}, {"Source", "KEY_SOURCE"},
    {"HDMI", "KEY_HDMI"}, {"HDMI 1", "KEY_HDMI1"}, {"HDMI 2", "KEY_HDMI2"}, {"HDMI 3", "KEY_HDMI3"},
    {"HDMI 4", "KEY_HDMI4"}, {"TV", "KEY_TV"}, {"Play", "KEY_PLAY"}, {"Pause", "KEY_PAUSE"},
    {"PlayPause", "KEY_PLAY_BACK"}, {"Stop", "KEY_STOP"}, {"FastForward", "KEY_FF"}, {"Fwd", "KEY_FF"},
    {"Rewind", "KEY_REWIND"}, {"Rev", "KEY_REWIND"}, {"Record", "KEY_REC"}, {"Next", "KEY_FF"},
    {"Previous", "KEY_REWIND"}, {"Red", "KEY_RED"}, {"Green", "KEY_GREEN"}, {"Yellow", "KEY_YELLOW"},
    {"Blue", "KEY_CYAN"}, {"PowerToggle", "KEY_POWER"}, {"Power", "KEY_POWER"}, {"Ambient", "KEY_AMBIENT"},
    {"PictureMode", "KEY_PMODE"}, {"AspectRatio", "KEY_ASPECT"}, {"Sleep", "KEY_SLEEP"},
    {"0", "KEY_0"}, {"1", "KEY_1"}, {"2", "KEY_2"}, {"3", "KEY_3"}, {"4", "KEY_4"},
    {"5", "KEY_5"}, {"6", "KEY_6"}, {"7", "KEY_7"}, {"8", "KEY_8"}, {"9", "KEY_9"},
    {NULL, NULL}
};

/* Samsung app ids (the TV's apps API). The first one is the newest, more follow for older models. */
static const map_t s_apps[] = {
    {"youtube", "111299001912"}, {"netflix", "3201907018807"}, {"prime", "3201910019365"},
    {"primevideo", "3201910019365"}, {"disney", "3201901017640"}, {"disney+", "3201901017640"},
    {"netflix", "11101200001"}, {"prime", "3201512006785"},
    {"primevideo", "3201512006785"}, {"spotify", "3201606009684"}, {"plex", "3201512006963"}, {"appletv", "3201807016597"},
    {"apple", "3201807016597"}, {"max", "3202301029760"}, {"twitch", "3202203026841"},
    {"browser", "org.tizen.browser"}, {NULL, NULL}
};

static const char *lookup(const map_t *m, const char *name) {
    for (; m->name; m++) if (plg_streq(m->name, name)) return m->key;
    return NULL;
}

/* "KEY_..." passes through; else a friendly name, NULL when unknown */
static const char *map_key(const char *cmd) {
    if (plg_prefix(cmd, "KEY_")) return cmd;
    return lookup(s_keys, cmd);
}

/* Why send_json() failed */
static const char *remote_missing(void) {
    return s_ws.fd >= 0 && !s_tv.ready ? "The TV asks to allow the Hub: choose Allow on the TV" : "The TV does not answer";
}

static int launch_app(const char *host, int port, const char *id) {
    char esc[160], json[400];
    plg_json_escape(id, esc, sizeof(esc));
    snprintf(json, sizeof(json),
             "{\"method\":\"ms.channel.emit\",\"params\":{\"event\":\"ed.apps.launch\",\"to\":\"host\","
             "\"data\":{\"appId\":\"%s\",\"action_type\":\"%s\"}}}",
             esc, strchr(esc, '.') ? "NATIVE_LAUNCH" : "DEEP_LINK");
    return send_json(host, port, json);
}

static int send_text(const char *host, int port, const char *text) {
    char b64[700], json[900];
    plg_base64((const unsigned char *)text, strlen(text), b64, sizeof(b64));
    snprintf(json, sizeof(json),
             "{\"method\":\"ms.remote.control\",\"params\":{\"Cmd\":\"%s\",\"DataOfCmd\":\"base64\","
             "\"TypeOfRemote\":\"SendInputString\"}}", b64);
    if (send_json(host, port, json) == 0) return 0;
    printf("[-] " ID ": text not sent\n");
    return -1;
}

/* ---- The power state for the Hub (docs/API.md 13.4) ---- */

/* The TVs of the Hub's devices with "stateSource": "plugin" are asked for their PowerState, and any
 * TV when a power command needs it. Nothing here waits: every step is one turn of main()'s poll(). */
#define MAX_DEVS 8
#ifndef STILL_MS
#define STILL_MS 2500 /* after a power or input command that went another way: an unchanged state is reported once then */
#endif
#ifndef POLL_MS
#define POLL_MS 2000        /* a TV that answers is asked this often, */
#define POLL_SILENT_MS 5000 /* one that gave no PowerState POLL_MISSES times this often, */
#define POLL_FAST_MS 500    /* and any TV this often, */
#define FAST_FOR_MS 15000   /* for this long after a power command or until its power changes */
#endif
#ifndef POLL_WAIT_MS
#define POLL_WAIT_MS 1500   /* for the connection, and again for the answer */
#endif
#define POLL_MISSES 3       /* polls in a row without "on" or "standby" before that counts */
#ifndef LOOKUP_AGAIN_MS
#define LOOKUP_AGAIN_MS 60000 /* the name of a TV that is not on is looked up again this often */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 5000   /* a step that checks the power waits for a report made after its command */
#endif
#define REPORT_GAP_MS 1100  /* the Hub refuses a second report within 1 s */
#ifndef HOLD_REPORT_MS
#define HOLD_REPORT_MS 5000 /* POLL_MISSES polls without an answer take a little less */
#endif

enum { PW_UNKNOWN, PW_ON, PW_OFF };
/* How a poll ended. A_NO_STATE: the TV is there and does not say (no PowerState before 2018, an
 * error, a connection without an answer). A_NOT_ASKED: no network, or no address for the name. */
enum { A_ON = 1, A_STANDBY, A_NO_STATE, A_SILENT, A_NOT_ASKED };
enum { ST_IDLE, ST_LOOKUP, ST_CONNECT, ST_ANSWER };

typedef struct {
    char host[64]; /* as configured; empty: a free slot */
    struct in_addr ip;
    uint64_t lookup_at;
    int stage, fd;
    pid_t pid; /* the lookup's child process */
    uint64_t asked_at, deadline, due;
    int power, available;
    int seen;        /* a TV answered here once: only then silence means off */
    int last, count; /* how the last polls ended, and how many in a row did */
    uint64_t fast_until;
    uint64_t hold_until; /* no report before this: what is known is older than a power command */
    uint64_t still_at;   /* an event of the Hub: the state is reported then also when it stayed the same */
    int lead;            /* PW_ON, PW_OFF: where the power command of that event leads */
    int want;            /* PW_ON, PW_OFF: where that command leads; PW_UNKNOWN: a toggle */
    int dev;             /* a device of the Hub reports it; else it is here for a command only */
    int cmd;             /* PW_ON, PW_OFF: a power command waits for this poll (control.h) */
    int cmd_key;         /* IP Control did not do it: with the power key */
    int cmd_port;
    char cmd_id[32], mac[32];
    uint64_t wake_until, wake_next; /* Wake-on-LAN is repeated */
    size_t len;
    char buf[4096];
} watch_t;

typedef struct {
    char id[64], host[64];
    int n_in;
    struct { char name[64], value[32]; } in[12]; /* its inputs: the name on the Hub, and the TV's */
    char links[sizeof(((inv_t *)0)->links)];     /* the devices linked to it, as in the list */
} hdev_t;

/* The IP Control settings of every samsung-tv device: a pairing datagram does not carry them */
typedef struct { char host[64]; int ip_control, port, art_off; } set_t;

static set_t s_set[16], s_set_new[16];
static int s_nset, s_nset_new;
#define MAX_WATCH (MAX_DEVS + 2)
static watch_t s_watch[MAX_WATCH]; /* one per host: two devices may be the same TV */
static hdev_t s_dev[MAX_DEVS], s_new[MAX_DEVS]; /* s_new: the list being read */
static int s_ndev, s_nnew;
static inv_t s_inv = {.fd = -1};
static int s_dirty; /* there is something new to report */
static uint64_t s_reported;

static void watch_close(watch_t *t) {
    if (t->stage == ST_IDLE) return;
    close(t->fd);
    if (t->stage == ST_LOOKUP) {
        kill(t->pid, SIGKILL);
        while (waitpid(t->pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    t->stage = ST_IDLE;
}

/* A poll now, then often. No report until it ended: the Hub takes each report that comes after a
 * command as read after it, also one that says what was true before. */
static void look_now(watch_t *t, int want) {
    uint64_t now = plg_mono_ms();
    t->want = want;
    t->lead = 0;
    watch_close(t);
    t->due = now;
    t->fast_until = now + FAST_FOR_MS;
    t->hold_until = now + HOLD_REPORT_MS;
}

/* A poll now that holds no report */
static void look_soon(watch_t *t) {
    watch_close(t);
    t->due = plg_mono_ms();
}

static void power_sent(const char *host, int want) {
    for (int i = 0; i < MAX_WATCH; i++) if (s_watch[i].host[0] && plg_streq(s_watch[i].host, host)) look_now(&s_watch[i], want);
}

static void power_decide(watch_t *t, int how);
static void wake_poll(watch_t *t, int how);
static void model_seen(const char *host, const char *page);

/* A poll ended. "on" and "standby" count at once, anything else after POLL_MISSES in a row. */
static void poll_end(watch_t *t, int how) {
    watch_close(t);
    if (how == A_ON) model_seen(t->host, t->buf);
    t->due = 0;
    if (t->cmd) power_decide(t, how);
    else if (t->wake_until) wake_poll(t, how);
    if (t->due) return; /* a command went out: the next poll counts */
    t->count = how == t->last ? t->count + 1 : 1;
    t->last = how;
    if (how <= A_NO_STATE) t->seen = 1;
    if (how <= A_STANDBY || t->count >= POLL_MISSES) {
        int power = how == A_ON ? PW_ON : how == A_STANDBY || (how == A_SILENT && t->seen) ? PW_OFF : PW_UNKNOWN;
        int available = power != PW_UNKNOWN || how == A_NO_STATE;
        if (power != t->power || available != t->available) {
            printf("[*] " ID ": %s is %s\n", tv_name(t->host), power == PW_ON ? "on" : power == PW_OFF ? "off" :
                   available ? "there, but does not say whether it is on" : "not known to be on or off");
            t->power = power;
            t->available = available;
            /* not where the command of an event leads: that is still to come, or the TV missed it */
            if (!t->lead || power == t->lead) t->fast_until = 0;
            s_dirty = 1;
        }
        /* the TV was there already: a step that waits for it needs a report after its command */
        if ((t->hold_until && power == t->want) || (t->lead && power == t->lead)) {
            s_dirty = 1;
            t->lead = 0;
        }
        t->hold_until = 0;
    }
    t->due = t->asked_at + (plg_mono_ms() < t->fast_until ? POLL_FAST_MS :
                            how <= A_STANDBY || t->count < POLL_MISSES ? POLL_MS : POLL_SILENT_MS);
}

/* What the answer in t->buf says */
static int answer_of(const watch_t *t) {
    char st[16];
    const char *sp = strchr(t->buf, ' ');
    if (strncmp(t->buf, "HTTP/", 5) != 0 || !sp || atoi(sp + 1) != 200) return A_NO_STATE;
    plg_json_str(t->buf, "PowerState", st, sizeof(st));
    return strcmp(st, "on") == 0 ? A_ON : strcmp(st, "standby") == 0 ? A_STANDBY : A_NO_STATE;
}

static void dial(watch_t *t) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(8001);
    sin.sin_addr = t->ip;
    t->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (t->fd < 0) {
        poll_end(t, A_NOT_ASKED);
        return;
    }
    t->stage = ST_CONNECT;
    t->deadline = plg_mono_ms() + POLL_WAIT_MS;
    fcntl(t->fd, F_SETFL, fcntl(t->fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(t->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        poll_end(t, errno == ECONNREFUSED ? A_SILENT : A_NOT_ASKED); /* no route, no network */
    } else if (!NET_UP(t->fd)) {
        poll_end(t, A_NOT_ASKED);
    }
}

/* A host name is looked up in a child process, and nothing waits for it */
static int address_start(watch_t *t) {
    int p[2];
    if (!plg_host_name_ok(t->host) || pipe(p) != 0) return -1;
    t->pid = fork();
    if (t->pid == 0) {
        char ip[16] = "";
        _exit(PLG_RESOLVE(t->host, ip) == 0 && write(p[1], ip, sizeof(ip)) == (ssize_t)sizeof(ip) ? 0 : 1);
    }
    close(p[1]); /* a child that fails closes the pipe: read() then gives 0 */
    if (t->pid < 0) {
        close(p[0]);
        return -1;
    }
    t->fd = p[0];
    t->stage = ST_LOOKUP;
    t->deadline = plg_mono_ms() + POLL_WAIT_MS;
    return 0;
}

/* ip: "" when the lookup failed. The last address stays then: a name can go with its TV. */
static void address_end(watch_t *t, const char *ip) {
    int ok = plg_parse_ipv4(ip, &t->ip) == 0;
    watch_close(t);
    t->lookup_at = plg_mono_ms() + (ok ? LOOKUP_AGAIN_MS : LOOKUP_AGAIN_MS / 6);
    if (ok && name_of(t->host)->pid <= 0) lookup_end(name_of(t->host), ip); /* commands use it too */
    if (t->ip.s_addr) dial(t);
    else poll_end(t, A_NOT_ASKED);
}

static void poll_start(watch_t *t, uint64_t now) {
    t->asked_at = now;
    t->len = 0;
    t->buf[0] = '\0';
    if (plg_parse_ipv4(t->host, &t->ip) != 0 && now >= t->lookup_at && (!t->ip.s_addr || t->power != PW_ON)) {
        if (address_start(t) != 0) address_end(t, "");
    } else if (t->ip.s_addr) {
        dial(t);
    } else {
        poll_end(t, A_NOT_ASKED);
    }
}

/* poll() found something on t->fd */
static void watch_event(watch_t *t) {
    if (t->stage == ST_LOOKUP) {
        char ip[16];
        if (read(t->fd, ip, sizeof(ip)) != (ssize_t)sizeof(ip)) ip[0] = '\0';
        address_end(t, ip);
    } else if (t->stage == ST_CONNECT) {
        int err = 0;
        socklen_t len = sizeof(err);
        char req[200];
        int n = snprintf(req, sizeof(req), "GET /api/v2/ HTTP/1.1\r\nHost: %s:8001\r\nUser-Agent: Harmony-NG\r\n"
                         "Connection: close\r\n\r\n", t->host);
        if (getsockopt(t->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err ||
            send(t->fd, req, (size_t)n, MSG_NOSIGNAL) != n) {
            poll_end(t, A_SILENT);
            return;
        }
        t->stage = ST_ANSWER;
        t->deadline = plg_mono_ms() + POLL_WAIT_MS;
    } else if (t->stage == ST_ANSWER) {
        ssize_t n = recv(t->fd, t->buf + t->len, sizeof(t->buf) - 1 - t->len, 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n > 0) t->buf[t->len += (size_t)n] = '\0';
        int how = answer_of(t);
        if (how != A_NO_STATE || n <= 0 || t->len == sizeof(t->buf) - 1) poll_end(t, how);
    }
}

/* Call after watch_event(): an answer that is there already is not a missed one, also when a
 * command kept the loop past the deadline */
static void wake_step(watch_t *t, uint64_t now);
static void watch_step(watch_t *t, uint64_t now) {
    wake_step(t, now);
    if (!t->dev && !t->cmd && !t->wake_until) { /* its command is done, or its device gone */
        watch_close(t);
        t->host[0] = '\0';
        return;
    }
    if (t->stage != ST_IDLE && now >= t->deadline) {
        if (t->stage == ST_LOOKUP) address_end(t, "");
        else poll_end(t, t->stage == ST_CONNECT ? A_SILENT : answer_of(t));
    }
    if (t->stage == ST_IDLE && now >= t->due) poll_start(t, now);
}

static const char *input_value(const char *cmd);
static void inv_device(const char *dev, const char *cfg) {
    char v[64], host[64];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    if (!cfg[0]) cfg = dev;
    plg_json_str(cfg, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(cfg, "ip_address", host, sizeof(host));
    if (host[0] && s_nset_new < (int)(sizeof(s_set_new) / sizeof(s_set_new[0]))) {
        set_t *e = &s_set_new[s_nset_new++];
        snprintf(e->host, sizeof(e->host), "%s", host);
        e->port = (int)plg_json_num(cfg, "ip_control_port", 0, 1, 65535);
        plg_json_str(cfg, "ip_control", v, sizeof(v));
        e->ip_control = !v[0] || plg_json_true(cfg, "ip_control"); /* an older device has no such setting */
        plg_json_str(cfg, "art_mode_off", v, sizeof(v));
        e->art_off = !v[0] || plg_json_true(cfg, "art_mode_off");
    }
    if (s_nnew == MAX_DEVS) return;
    hdev_t *d = &s_new[s_nnew];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    snprintf(d->host, sizeof(d->host), "%s", host);
    snprintf(d->links, sizeof(d->links), "%s", s_inv.links);
    for (int i = 0; i < s_nnew; i++) if (strcmp(s_new[i].id, d->id) == 0) return; /* refused with the whole report */
    const char *name, *cmd, *value;
    for (int i = 0; d->n_in < (int)(sizeof(d->in) / sizeof(d->in[0])) && (name = inv_input(&s_inv, i, &cmd)); i++) {
        value = input_value(cmd);
        snprintf(d->in[d->n_in].name, sizeof(d->in[0].name), "%s", name);
        snprintf(d->in[d->n_in++].value, sizeof(d->in[0].value), "%.31s", value ? value : "");
    }
    if (d->id[0] && d->host[0]) s_nnew++;
}

static watch_t *watch_of(const char *host) {
    for (int i = 0; i < MAX_WATCH; i++) if (plg_streq(s_watch[i].host, host)) return &s_watch[i];
    return NULL;
}

/* The one of host, a new one when there is none. NULL when all are taken. */
static watch_t *watch_take(const char *host) {
    watch_t *t = watch_of(host);
    if (t || !(t = watch_of(""))) return t;
    memset(t, 0, sizeof(*t));
    snprintf(t->host, sizeof(t->host), "%s", host);
    return t;
}

static void linked_again(void);
/* The whole list was read: it replaces the devices known until now. A TV that stays keeps its state. */
static void inv_done(void) {
    int same = s_nnew == s_ndev;
    for (int i = 0; same && i < s_ndev; i++) same = !memcmp(&s_new[i], &s_dev[i], sizeof(s_new[i]));
    if (same) return;
    memcpy(s_dev, s_new, sizeof(s_dev));
    s_ndev = s_nnew;
    s_dirty = 1;
    linked_again();
    printf("[*] " ID ": reporting the power of %d device(s) to the Hub\n", s_ndev);
    for (int i = 0; i < MAX_WATCH; i++) {
        int used = 0;
        for (int k = 0; k < s_ndev; k++) used |= plg_streq(s_dev[k].host, s_watch[i].host);
        if (!used) s_watch[i].dev = 0; /* watch_step() frees it */
    }
    for (int i = 0; i < s_ndev; i++) {
        watch_t *t = watch_take(s_dev[i].host);
        if (!t || t->dev) continue;
        t->dev = 1;
        /* a token or a learned MAC: it was a TV before the plugin started, silence means off */
        char token[200], mac[200];
        path_for("token", t->host, token, sizeof(token));
        wol_mac_path(s_data, t->host, mac, sizeof(mac));
        t->seen = access(token, F_OK) == 0 || access(mac, F_OK) == 0;
        if (!t->cmd) look_now(t, PW_UNKNOWN);
    }
}

/* When the next report is due */
static uint64_t report_at(void) {
    if (!s_dirty && !s_ndev) return UINT64_MAX;
    uint64_t at = s_dirty ? 0 : s_reported + HEARTBEAT_MS;
    for (int i = 0; i < MAX_WATCH; i++) {
        const watch_t *t = &s_watch[i];
        if (!t->dev) continue;
        /* a TV that was on misses polls: it may be off, so "on" is not said again */
        if (!s_dirty && t->power == PW_ON && t->last > A_STANDBY) at = s_reported + 3 * HEARTBEAT_MS;
    }
    for (int i = 0; i < MAX_WATCH; i++) if (s_watch[i].dev && s_watch[i].still_at && !s_dirty) at = s_watch[i].still_at;
    for (int i = 0; i < MAX_WATCH; i++) if (s_watch[i].dev && at < s_watch[i].hold_until) at = s_watch[i].hold_until;
    return s_reported && at < s_reported + REPORT_GAP_MS ? s_reported + REPORT_GAP_MS : at;
}

static void state_report(const hdev_t *d, const watch_t *t, hub_state_t *h);
/* Every device each time; none left: an empty report, once */
static void report(int fd) {
    for (int i = 0; i < s_ndev; i++) {
        const watch_t *t = watch_of(s_dev[i].host);
        if (!t) continue;
        hub_state_t h = {.id = s_dev[i].id, .available = t->available, .volume = -1, .muted = -1,
                         .power = t->power == PW_ON ? "on" : t->power == PW_OFF ? "off" : "unknown"};
        state_report(&s_dev[i], t, &h);
        hub_state_add(&h);
    }
    errno = 0; /* hub_state_send() does not say whether the Hub took it */
    hub_state_send(fd, ID);
    s_dirty = errno != 0; /* again after REPORT_GAP_MS */
    s_reported = plg_mono_ms();
    for (int i = 0; i < MAX_WATCH; i++) if (s_watch[i].still_at <= s_reported) s_watch[i].still_at = 0;
}

static void list_read(void) {
    if (s_inv.fd >= 0) close(s_inv.fd);
    s_nnew = s_nset_new = 0;
    inv_start(&s_inv);
    if (s_inv.fd >= 0 && plg_event_on("config_changed")) s_inv.next += 9 * INVENTORY_MS; /* seldom: an event can get lost */
}

/* ---- Pairing ---- */

#define ALLOW_HINT "choose Allow on the TV. If you refuse twice, the TV may block the Hub"

static void ipc_path(const char *host, int port, char *out, size_t sz) {
    snprintf(out, sz, "%s/ipc-%s-%d.pin", s_data, host, port);
    if (s_probe && access(out, F_OK) != 0) out[0] = '\0'; /* --probe writes no file */
}

static int ipc_token(const char *host, char *out, size_t sz) {
    char path[200];
    path_for("ipc-token", host, path, sizeof(path));
    out[0] = '\0';
    return plg_read_file(path, out, sz) > 0;
}

#include "control.h"
#include "links.h"
#include "state.h"
#include "apps.h"

/* Asks the port for the TV's state. Without a token, or with an old one, the TV refuses that without
 * a question on its screen: IP Control is there. */
static void pair_look(void) {
    char pin[200], token[128];
    int port = s_pair.ports[s_pair.port];
    s_pair.stage = PAIR_LOOK;
    ipc_path(s_pair.host, port, pin, sizeof(pin));
    if (!ipc_token(s_pair.host, token, sizeof(token))) snprintf(token, sizeof(token), "0");
    s_ipc.x.got[0] = '\0';
    ipc_start(&s_ipc, s_pair.ip, port, pin, 0, "getTVStates", "", token, IPC_ANSWER_MS);
    s_who = WHO_PAIR;
}

/* The TV's question for IP Control. Once for each press: a refused Hub can stay blocked. */
static void pair_ask(void) {
    char pin[200];
    int port = s_pair.ports[s_pair.port], left = (int)(s_pair.until_ms - plg_mono_ms());
    s_pair.stage = PAIR_ASK;
    printf("[*] " ID ": %s asks its user to allow IP Control\n", tv_name(s_pair.host));
    ipc_path(s_pair.host, port, pin, sizeof(pin));
    ipc_start(&s_ipc, s_pair.ip, port, pin, 1, "createAccessToken", "", NULL, left > 1000 ? left : 1000);
    s_who = WHO_PAIR;
}

/* The token works: what the TV can do is read, all of it again */
static void pair_check(void) {
    tv_t *tv = tv_of(s_pair.host);
    s_pair.stage = PAIR_CHECK;
    tv->ip = s_pair.ip;
    tv->port = s_pair.ports[s_pair.port];
    tv->off = tv->bad_token = 0;
    s_probe_ipc = tv->port;
    ipc_rest(&s_ipc, tv->ip, 0);
    check_start(tv);
    tv->find = 1;
}

/* A request of the pairing ended */
static void pair_ipc(int how) {
    char token[128], path[200];
    if (s_pair.stage == PAIR_ASK) {
        ipc_str(&s_ipc, "AccessToken", token, sizeof(token));
        if (how == IPC_OK && token[0]) {
            path_for("ipc-token", s_pair.host, path, sizeof(path));
            if (plg_write_file(path, token, 0600) == 0) pair_check();
            else pair_end(0, "The Hub could not save the TV's token");
        } else if (how == IPC_GONE && !s_ipc.sent) {
            pair_end(0, "IP Control of the TV does not answer: press Pair with TV again");
        } else {
            pair_end(0, "The remote control is paired, IP Control is not: the TV refused, or nobody answered its question. "
                        "Press Pair with TV again and " ALLOW_HINT);
        }
        return;
    }
    if (how == IPC_GONE && !s_probe && s_ipc.x.got[0] && s_ipc.x.expect[0] && strcmp(s_ipc.x.got, s_ipc.x.expect) != 0) {
        /* the user pairs: a TV with a new key is taken, but it does not get the token of the old one */
        ipc_path(s_pair.host, s_pair.ports[s_pair.port], path, sizeof(path));
        unlink(path);
        path_for("ipc-token", s_pair.host, path, sizeof(path));
        unlink(path);
        pair_look();
        return;
    }
    /* an answer that is no JSON-RPC comes from something else on that port */
    if (how == IPC_GONE || (how == IPC_ERROR && !s_ipc.code)) {
        if (s_pair.port == 0 && s_pair.ports[1]) {
            s_pair.port = 1;
            pair_look();
            return;
        }
        pair_end(1, "Remote paired. For direct HDMI inputs, turn on IP Remote on the TV (Settings, Connection, Network, "
                    "Expert Settings; up to 2021: Settings, General, Network, Expert Settings) and press Pair with TV again");
    } else if (how == IPC_OK || (how == IPC_ERROR && ipc_token(s_pair.host, token, sizeof(token)))) {
        pair_check();
    } else if (s_pair.asked) {
        s_probe_ipc = s_pair.ports[s_pair.port];
        pair_end(1, "Remote paired. This TV also has IP Control: press Pair with TV again and " ALLOW_HINT);
    } else {
        pair_ask();
    }
}

/* The remote control is paired: IP Control next, once the device's settings are read */
static void pair_step(void) {
    if (!s_pair.host[0]) return;
    if (plg_mono_ms() > s_pair.until_ms) {
        if (s_pair.stage == PAIR_REMOTE) pair_end(0, "No answer on the TV: press Allow when it asks, then pair again");
        else if (s_pair.stage == PAIR_CHECK) pair_end(1, "Paired: remote control and IP Control");
        else if (s_pair.stage != PAIR_ASK) pair_end(1, "Remote paired. Press Pair with TV again to set up IP Control");
        return; /* the request of PAIR_ASK ends by itself */
    }
    if (s_pair.stage == PAIR_CHECK) {
        tv_t *tv = tv_of(s_pair.host);
        char msg[200];
        if (tv->check || tv->find) return;
        snprintf(msg, sizeof(msg), "Paired: remote control and IP Control%s%s%s%s%s. Ready", tv->can[M_INPUT] & CAN_READ ? ", inputs" : "",
                 tv->can[M_PICTURE] & CAN_READ ? ", picture" : "", tv->can[M_SOUND] & CAN_READ ? ", sound" : "",
                 tv->can[M_SPEAKER] & CAN_READ ? ", speaker" : "", tv->upnp.port ? ", volume" : "");
        pair_end(1, msg);
        return;
    }
    if (s_pair.stage != PAIR_LIST || s_inv.fd >= 0 || ipc_busy(&s_ipc) || s_njobs) return;
    s_pair.ports[0] = 1516; /* 2020 and later */
    s_pair.ports[1] = 1515;
    s_pair.port = 0;
    for (int i = 0; i < s_nset; i++) {
        if (!plg_streq(s_set[i].host, s_pair.host)) continue;
        if (!s_set[i].ip_control) {
            pair_end(1, "Paired: the TV allowed the Hub");
            return;
        }
        if (s_set[i].port) s_pair.ports[0] = s_set[i].port, s_pair.ports[1] = 0;
        break;
    }
    pair_look();
}

static void pair_start(const char *host, int port, long timeout_s) {
    static char body[4096];
    char model[32], ip[16];
    if (s_pair.host[0] && (s_pair.stage == PAIR_LOOK || s_pair.stage == PAIR_ASK)) ipc_stop(&s_ipc);
    memset(&s_pair, 0, sizeof(s_pair));
    if (plg_parse_ipv4(addr_of(host, ip), &s_pair.ip) != 0) {
        pair_end(0, "Enter the TV's address (IPv4 or a host name the Hub can resolve)");
        return;
    }
    if (plg_http(ip, 8001, "GET", "/api/v2/", "", NULL, body, sizeof(body), 1500) == 200) {
        plg_json_str(body, "modelName", model, sizeof(model));
        if (plg_prefix(model, "HW-")) {
            pair_end(0, "This is a soundbar. Use the Samsung Soundbar plugin");
            return;
        }
        model_seen(host, body);
    }
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    s_pair.until_ms = plg_mono_ms() + (uint64_t)(timeout_s > 5 ? timeout_s - 2 : 3) * 1000;
    list_read(); /* the settings may be as new as this press */
    tv_close(); /* a new connection: the TV shows the prompt to a client that has no token */
    if (tv_connect(host, port) == 0 || !s_pair.host[0]) return;
    if (s_ws.fd < 0) pair_end(0, "The TV does not answer: turn it on and check the address");
    else s_pair.asked = 1;
}

/* What happened on the Hub without this plugin. Only reads follow, never a command. */
static void on_event(const char *name, const char *buf) {
    char id[64], cmd[64], power[8], input[64], action[12];
    if (strcmp(name, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) s_inv.next = 0; /* also after a read that is under way */
    if (strcmp(name, "device_state") == 0) linked_event(buf);
    if (strcmp(name, "command_sent") != 0) return;
    plg_json_str(buf, "device", id, sizeof(id));
    plg_json_str(buf, "command", cmd, sizeof(cmd));
    plg_json_str(buf, "power", power, sizeof(power));
    plg_json_str(buf, "input", input, sizeof(input));
    plg_json_str(buf, "action", action, sizeof(action));
    for (int i = 0; i < s_ndev; i++) {
        const char *host = s_dev[i].host;
        watch_t *t = watch_of(host);
        int own = strcmp(id, s_dev[i].id) == 0;
        if (!t || (!own && !plg_json_has(buf, "linkedTo", s_dev[i].id))) continue;
        if (power[0]) { /* of a linked device too: a soundbar can switch its TV on */
            if (!t->cmd && !t->hold_until) look_soon(t);
            t->fast_until = plg_mono_ms() + FAST_FOR_MS;
            t->still_at = plg_mono_ms() + STILL_MS;
            if (own) t->lead = strcmp(power, "on") == 0 ? PW_ON : strcmp(power, "off") == 0 ? PW_OFF : PW_UNKNOWN;
        }
        if (!own) continue;
        if (input[0]) t->still_at = plg_mono_ms() + STILL_MS;
        /* the old input stays known until the TV names another one: it can miss an infrared command */
        if (input[0] || plg_prefix(cmd, "Vol") || plg_prefix(cmd, "Mute") || (strcmp(action, "release") != 0 && input_value(cmd))) state_changed(host, 0);
    }
}

static void handle(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) { /* first: an event is never a command */
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    take_hub_name(buf);
    int port = (int)plg_json_int(buf, "port", 8002);
    if (port <= 0 || port > 65535) port = 8002;

    if (plg_streq(m.action, "start_pair")) {
        pair_start(m.host, port, plg_json_int(buf, "timeout_s", 45));
        return;
    }
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        if (plg_once(&m)) plg_reply(s_sock, &m, 0, "Enter the TV's address in the device's settings");
        return;
    }
    const char *cmd = m.command;
    tv_settings(m.host, buf);

    if (plg_streq(cmd, "Connect") || plg_streq(cmd, "Disconnect")) {
        if (!plg_once(&m)) return;
        if (plg_streq(cmd, "Disconnect")) {
            release_held();
            if (s_ws.fd >= 0) printf("[*] " ID ": disconnected from %s\n", tv_name(s_tv.host));
            tv_close();
        } else if (tv_connect(m.host, port) != 0) {
            printf("[-] " ID ": Connect to %s failed\n", tv_name(m.host));
            plg_reply(s_sock, &m, 0, remote_missing());
            return;
        }
        plg_reply(s_sock, &m, 1, "");
        return;
    }
    if (plg_streq(cmd, "PowerOn") || plg_streq(cmd, "PowerOff") || plg_streq(cmd, "WakeOnLan")) {
        if (!plg_once(&m)) return;
        char mac[32], ip[16];
        plg_json_str(buf, "mac", mac, sizeof(mac));
        release_held();
        if (plg_streq(cmd, "WakeOnLan")) {
            int sent = wol_wake_at(s_data, m.host, addr_of(m.host, ip), mac) == 0;
            plg_reply(s_sock, &m, sent, sent ? "" : "The MAC address of the TV is not known");
            power_sent(m.host, PW_ON);
        } else {
            power_command(&m, port, mac, plg_streq(cmd, "PowerOn"));
        }
        return;
    }
    if (plg_prefix(cmd, "text:")) {
        if (!plg_once(&m)) return;
        release_held();
        int sent = send_text(m.host, port, cmd + 5) == 0;
        plg_reply(s_sock, &m, sent, sent ? "" : remote_missing());
        return;
    }
    if (app_command(&m, port) || volume_command(&m, port) || control_command(&m, port)) return;

    const char *key = map_key(cmd);
    if (!key) {
        printf("[-] " ID ": unknown command '%s'\n", cmd);
        if (plg_once(&m)) plg_reply(s_sock, &m, 0, "The plugin does not know this command");
        return;
    }
    int same = s_held.key[0] && strcmp(s_held.key, key) == 0 && strcmp(s_tv.host, m.host) == 0;
    if (m.is_release) {
        if (same) release_held(); /* else the hold deadline released it already */
        return;
    }
    if (m.is_repeat && same) { /* the TV repeats a held key itself */
        s_held.last_ms = plg_mono_ms();
        return;
    }
    release_held();
    int hold = m.is_press || m.is_repeat; /* a repeat without a held key: its press was lost */
    if (send_key(m.host, port, hold ? "Press" : "Click", key) != 0) {
        key_other_way(&m, port, key);
        return;
    }
    key_sent(m.host, key);
    if (hold) {
        snprintf(s_held.key, sizeof(s_held.key), "%s", key);
        s_held.last_ms = plg_mono_ms();
    }
    if (plg_once(&m)) plg_reply(s_sock, &m, 1, ""); /* sent: the TV never confirms a key */
    if (plg_prefix(key, "KEY_POWER") && !m.is_repeat) power_sent(m.host, PW_UNKNOWN);
}

/* samsung_tv --probe <host>: what a TV has, for a report about a model we do not have. It only reads, uses
 * the tokens that are there and never asks for one, and prints no address, MAC, token or ID. */
static int probe_start(const char *host) {
    static char body[4096];
    char v[48];
    tv_t *tv;
    if (plg_resolve_ipv4(host, &s_pair.ip) != 0) {
        printf("No address for this name\n");
        return -1;
    }
    if (plg_http(host, 8001, "GET", "/api/v2/", "", NULL, body, sizeof(body), 1500) == 200) {
        static const char *const field[] = {"modelName", "model", "type", "PowerState", "FrameTVSupport", "TokenAuthSupport", "OS", "firmwareVersion"};
        model_seen(host, body);
        for (size_t i = 0; i < sizeof(field) / sizeof(field[0]); i++) {
            plg_json_str(body, field[i], v, sizeof(v));
            printf("%s: %s\n", field[i], v[0] ? v : "-");
        }
    } else {
        printf("Port 8001 does not answer\n");
    }
    for (int port = 8001; port <= 8002; port++) {
        int s = plg_tcp_connect(host, port, 1500);
        printf("Port %d: %s\n", port, s >= 0 ? "open" : "closed");
        if (s >= 0) close(s);
    }
    fflush(stdout);
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    s_pair.until_ms = plg_mono_ms() + 40000;
    s_pair.stage = PAIR_LIST;
    s_pair.asked = 1; /* no question on the TV */
    tv = tv_of(host);
    tv->ip = name_of(host)->ip = s_pair.ip;
    name_of(host)->again = plg_mono_ms() + LOOKUP_KEEP_MS;
    tv->upnp.port = 0;
    tv->find = 1;
    return 0;
}

/* 1 when it is done and printed */
static int probe_step(const char *host, int out) {
    const tv_t *tv = tv_of(host);
    if (s_pair.host[0] || tv->check || tv->find || upnp_busy(&s_upnp) || ipc_busy(&s_ipc)) return 0;
    dprintf(out, "UPnP volume: %s", tv->upnp.port ? "" : "no\n");
    if (tv->upnp.port) dprintf(out, "%d%s\n", tv->upnp.port, tv->upnp.path);
    dprintf(out, "IP Control: ");
    if (!s_probe_ipc) dprintf(out, "no, or switched off\n");
    else dprintf(out, "%d%s\n", s_probe_ipc, tv->port == s_probe_ipc && tv->can[M_PICTURE] + tv->can[M_STATES] ? "" : ", not paired");
    for (int i = 0; s_probe_ipc && i < M_COUNT; i++) {
        if (tv->can[i]) dprintf(out, "  %s: %s\n", s_method[i], tv->can[i] & CAN_NOT ? "no" : "yes");
    }
    return 1;
}

/* Datagrams for a TV whose address is being looked up, in their order */
static struct { char host[64], buf[4096]; } s_wait[6];
static int s_nwait;

static void take(const char *buf) {
    char event[32];
    plg_msg_t m;
    int wait = 0;
    if (plg_event(buf, event, sizeof(event))) {
        handle(buf);
        return;
    }
    plg_parse(buf, &m);
    if (m.host[0]) {
        if (plg_streq(m.action, "start_pair")) name_of(m.host)->fresh = 1; /* the user checks the address */
        wait = lookup_ip(name_of(m.host)) == 0;
        for (int i = 0; i < s_nwait; i++) wait |= plg_streq(s_wait[i].host, m.host);
    }
    if (!wait) {
        handle(buf);
    } else if (m.is_repeat) {
        return; /* the press is waiting */
    } else if (s_nwait == (int)(sizeof(s_wait) / sizeof(s_wait[0]))) {
        if (plg_once(&m)) plg_reply(s_sock, &m, 0, "Too many commands at once");
    } else {
        snprintf(s_wait[s_nwait].host, sizeof(s_wait[0].host), "%s", m.host);
        snprintf(s_wait[s_nwait++].buf, sizeof(s_wait[0].buf), "%s", buf);
    }
}

/* 1: one of them was taken */
static int take_waiting(void) {
    int n = s_nwait;
    static char buf[sizeof(s_wait[0].buf)];
    for (int i = 0; i < s_nwait;) {
        if (lookup_ip(name_of(s_wait[i].host)) == 0) {
            i++;
            continue;
        }
        memcpy(buf, s_wait[i].buf, sizeof(buf));
        memmove(&s_wait[i], &s_wait[i + 1], (size_t)(--s_nwait - i) * sizeof(s_wait[0]));
        handle(buf);
    }
    return s_nwait < n;
}

int main(int argc, char **argv) {
    char path[128] = "";
    int fd = -1, out = -1;
    if (argc == 3 && strcmp(argv[1], "--probe") == 0) s_probe = 1;
    else if ((fd = plg_open(argc, argv, ID, path, sizeof(path))) < 0) return 1;
    s_data = plg_data_dir(ID);
    ipc_init(&s_ipc);
    upnp_init(&s_upnp);
    upnp_init(&s_http);
    s_sock = fd;
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports: nothing to poll */
    int reports = !s_probe && hub && hub[0];
    char buf[4096];
    if (s_probe) {
        signal(SIGPIPE, SIG_IGN);
        if (probe_start(argv[2]) != 0) return 1;
        out = dup(1); /* the messages of the check have addresses in them */
        if (out < 0 || !freopen("/dev/null", "w", stdout)) return 1;
    }
    while (plg_running) {
        if (s_probe && probe_step(argv[2], out)) return 0;
        struct pollfd pfd[7 + MAX_WATCH + N_NAMES] = { { .fd = fd, .events = POLLIN }, { .fd = s_ws.fd, .events = POLLIN },
                                            { .fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT },
                                            { .fd = s_ipc.fd, .events = s_ipc.events },
                                            { .fd = s_upnp.fd, .events = s_upnp.events },
                                            { .fd = s_http.fd, .events = s_http.events } };
        int busy = s_held.key[0] || s_pair.host[0];
        uint64_t now = plg_mono_ms(), wake = ws_pending(&s_ws) ? now : now + (busy ? 100 : 1000);
        if (reports && report_at() < wake) wake = report_at();
        if (reports && s_inv.fd < 0 && s_inv.next < wake) wake = s_inv.next;
        if (reports && linked_due() < wake) wake = linked_due();
        pfd[6 + MAX_WATCH + N_NAMES] = (struct pollfd){ .fd = s_states_of.fd, .events = s_states_of.sent ? POLLIN : POLLOUT };
        if (ipc_due(&s_ipc) < wake) wake = ipc_due(&s_ipc);
        if (upnp_due(&s_upnp) < wake) wake = upnp_due(&s_upnp);
        if (upnp_due(&s_http) < wake) wake = upnp_due(&s_http);
        if (apps_due() < wake) wake = apps_due();
        if (reports && state_due() < wake) wake = state_due();
        for (int i = 0; i < MAX_WATCH; i++) {
            const watch_t *t = &s_watch[i];
            int asking = t->host[0] && t->stage != ST_IDLE;
            pfd[6 + i] = (struct pollfd){ .fd = asking ? t->fd : -1, .events = t->stage == ST_CONNECT ? POLLOUT : POLLIN };
            uint64_t at = asking ? t->deadline : t->due;
            if (t->host[0] && at < wake) wake = at;
            if (t->wake_until && t->wake_next < wake) wake = t->wake_next;
        }
        for (int i = 0; i < N_NAMES; i++) {
            pfd[6 + MAX_WATCH + i] = (struct pollfd){ .fd = lookup_fd(&s_name[i]), .events = POLLIN };
            if (lookup_due(&s_name[i]) < wake) wake = lookup_due(&s_name[i]);
        }
        int pr = poll(pfd, 7 + MAX_WATCH + N_NAMES, wake > now ? (int)(wake - now) : 0);
        if (pr < 0 && errno != EINTR) break;
        for (int i = 0; i < N_NAMES; i++) {
            int ended = lookup_step(&s_name[i], pr > 0 ? pfd[6 + MAX_WATCH + i].revents : 0);
            watch_t *t = ended && s_name[i].ip.s_addr ? watch_of(s_name[i].host) : NULL;
            if (t) t->ip = s_name[i].ip;
        }
        if (s_nwait && take_waiting()) { /* what poll() found may be about connections that are closed now */
            apps_step();
            control_step();
            continue;
        }
        if (s_ws.fd >= 0 && (ws_pending(&s_ws) || (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)))) pump(0);
        if (s_held.key[0] && plg_mono_ms() - s_held.last_ms > PLG_HOLD_DEADLINE_MS) {
            printf("[-] " ID ": %s had no repeat or release for %d ms, releasing it\n", s_held.key, PLG_HOLD_DEADLINE_MS);
            release_held();
        }
        int how = ipc_step(&s_ipc, pfd[3].fd == s_ipc.fd ? pfd[3].revents : 0);
        if (how) control_answer(how);
        how = upnp_step(&s_upnp, pfd[4].fd == s_upnp.fd ? pfd[4].revents : 0);
        if (how) upnp_answer(how);
        how = upnp_step(&s_http, pfd[5].fd == s_http.fd ? pfd[5].revents : 0);
        if (how) apps_answer(how);
        pair_step();
        for (int i = 0; i < MAX_WATCH; i++) {
            if (pfd[6 + i].revents) watch_event(&s_watch[i]);
            if (s_watch[i].host[0]) watch_step(&s_watch[i], plg_mono_ms());
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, pfd[2].revents, inv_device)) {
            memcpy(s_set, s_set_new, sizeof(s_set));
            s_nset = s_nset_new;
            for (size_t i = 0; i < sizeof(s_tvs) / sizeof(s_tvs[0]); i++) if (s_tvs[i].host[0]) tv_setting(&s_tvs[i]);
            if (reports) inv_done();
        }
        if (reports && s_inv.fd < 0 && plg_mono_ms() >= s_inv.next) list_read();
        if (s_states_of.fd >= 0 && inv_step(&s_states_of, pfd[6 + MAX_WATCH + N_NAMES].revents, linked_state)) linked_done();
        if (reports && plg_mono_ms() >= linked_due()) linked_read();
        /* a report only when no command waits: it could be a power command, and the report older */
        if (pr > 0 && (pfd[0].revents & POLLIN)) {
            if (plg_recv(fd, buf, sizeof(buf), 0) > 0) take(buf);
            apps_step();
            control_step();
            continue;
        }
        apps_step();
        control_step();
        if (reports && plg_mono_ms() >= report_at()) {
            report(fd);
        }
    }
    for (int i = 0; i < MAX_WATCH; i++) watch_close(&s_watch[i]);
    for (int i = 0; i < N_NAMES; i++) lookup_stop(&s_name[i]);
    if (s_inv.fd >= 0) close(s_inv.fd);
    if (s_states_of.fd >= 0) close(s_states_of.fd);
    ipc_stop(&s_ipc);
    upnp_stop(&s_upnp);
    upnp_stop(&s_http);
    release_held();
    tv_close();
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
