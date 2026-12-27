/* Samsung Smart TV (Tizen, 2016 and later) over the TV's remote control WebSocket:
 * wss://<tv>:8002 with a token the TV gives once the user allows the Hub on the TV screen
 * (2018 and later), or ws://<tv>:8001 without one (2016, 2017). Keys (tap and hold), app
 * launch, text, power state over http://<tv>:8001/api/v2/ (also reported to the Hub),
 * Wake-on-LAN when the TV is off the network. One poll() loop, no threads. Protocol as in
 * samsungtvws (MIT). */
#include <net/if.h>
#include <sys/ioctl.h>
#include "events.h"
#include "hub_devices.h"
#include "tls.h"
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
static struct { char host[64]; uint64_t until_ms; } s_pair; /* a pairing waiting for Allow */
static struct { char key[48]; uint64_t last_ms; } s_held;   /* key down on the TV (Press sent) */
static const char *s_data;

static void path_for(const char *kind, const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s-%s", s_data, kind, host);
}

static void tv_close(void) {
    ws_close(&s_ws);
    s_tv.ready = 0;
    s_tv.host[0] = '\0';
}

static void pair_end(int ok, const char *msg) {
    plg_status(ID, ok, "start_pair", ok ? "done" : "error", msg, "");
    printf("[%c] " ID ": %s\n", ok ? '+' : '-', msg);
    s_pair.host[0] = '\0';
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

/* An event from the TV */
static void on_msg(const char *msg) {
    char event[64];
    plg_json_str(msg, "event", event, sizeof(event));
    if (strcmp(event, "ms.channel.connect") == 0) {
        s_tv.ready = 1;
        char token[64], path[200];
        issued_token(msg, token, sizeof(token));
        if (token[0]) {
            path_for("token", s_tv.host, path, sizeof(path));
            if (plg_write_file(path, token, 0600) == 0) printf("[*] " ID ": token of %s saved\n", s_tv.host);
        }
        printf("[+] " ID ": connected to %s:%d\n", s_tv.host, s_tv.port);
        wol_learn(s_data, s_tv.host);
        if (s_pair.host[0] && strcmp(s_pair.host, s_tv.host) == 0) pair_end(1, "Paired: the TV allowed the Hub");
    } else if (strcmp(event, "ms.channel.unauthorized") == 0 || strcmp(event, "ms.channel.timeOut") == 0) {
        printf("[-] " ID ": %s refused the Hub (%s): allow it on the TV, or in its Device Connection Manager\n",
               s_tv.host, event);
        if (s_pair.host[0]) pair_end(0, "The TV refused the Hub (Deny on the TV, or no answer)");
        tv_close();
    }
}

/* Reads every frame waiting (socket and TLS buffer) */
static void pump(int wait_ms) {
    static char msg[8192];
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
    char token[80] = "", path[512], pin[200];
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
    if (ws_connect(&s_ws, host, port, path, secure ? &s_tls : NULL, pin, CONNECT_MS) != 0) {
        s_tv.host[0] = '\0';
        return -1;
    }
    pump(READY_WAIT_MS);
    if (s_tv.ready) return 0;
    if (s_ws.fd >= 0) printf("[*] " ID ": %s shows its Allow prompt: accept the Hub on the TV\n", host);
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

/* Samsung app ids (the TV's apps API) */
static const map_t s_apps[] = {
    {"youtube", "111299001912"}, {"netflix", "3201907018807"}, {"prime", "3201910019365"},
    {"primevideo", "3201910019365"}, {"disney", "3201901017640"}, {"disney+", "3201901017640"},
    {"spotify", "3201606009684"}, {"plex", "3201512006963"}, {"appletv", "3201807016597"},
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

/* "on", "standby", or "" when the TV does not say (before 2018) or does not answer */
static void power_state(const char *host, char *out, size_t sz) {
    static char body[4096];
    out[0] = '\0';
    if (plg_http(host, 8001, "GET", "/api/v2/", "", NULL, body, sizeof(body), 1500) == 200) {
        plg_json_str(body, "PowerState", out, sz);
    }
}

static void do_power(const char *host, int port, const char *cmd, const char *mac) {
    char st[16];
    if (plg_streq(cmd, "PowerOn")) {
        power_state(host, st, sizeof(st));
        if (strcmp(st, "on") == 0) return;
        if (strcmp(st, "standby") == 0) { /* the TV answers in standby: its power key wakes it */
            send_key(host, port, "Click", "KEY_POWER");
            return;
        }
        /* No answer: asleep, or an older model that does not report. An open connection says
         * nothing here: a TV that goes to sleep does not close it, and ws_alive() trusts it for
         * IDLE_PING_MS after the TV's last ping. So it is closed, and the wake packet goes out at
         * once: a TV that is on ignores it. */
        tv_close();
        if (wol_wake(s_data, host, mac, "", 0) != 0 && tv_connect(host, port) != 0) {
            printf("[-] " ID ": %s is off and its MAC is not known: set the MAC Address, or turn the TV on once "
                   "while the plugin runs\n", host);
        }
    } else { /* PowerOff: the power key only while the TV is on (it toggles) */
        power_state(host, st, sizeof(st));
        if (strcmp(st, "standby") == 0) return;
        send_key(host, port, "Click", "KEY_POWER");
    }
}

static void launch_app(const char *host, int port, const char *app) {
    const char *id = lookup(s_apps, app);
    char esc[160], json[400];
    plg_json_escape(id ? id : app, esc, sizeof(esc));
    snprintf(json, sizeof(json),
             "{\"method\":\"ms.channel.emit\",\"params\":{\"event\":\"ed.apps.launch\",\"to\":\"host\","
             "\"data\":{\"appId\":\"%s\",\"action_type\":\"%s\"}}}",
             esc, strchr(esc, '.') ? "NATIVE_LAUNCH" : "DEEP_LINK");
    if (send_json(host, port, json) != 0) printf("[-] " ID ": app '%s' not launched\n", app);
}

static void send_text(const char *host, int port, const char *text) {
    char b64[700], json[900];
    plg_base64((const unsigned char *)text, strlen(text), b64, sizeof(b64));
    snprintf(json, sizeof(json),
             "{\"method\":\"ms.remote.control\",\"params\":{\"Cmd\":\"%s\",\"DataOfCmd\":\"base64\","
             "\"TypeOfRemote\":\"SendInputString\"}}", b64);
    if (send_json(host, port, json) != 0) printf("[-] " ID ": text not sent\n");
}

/* ---- The power state for the Hub (docs/API.md 13.4) ---- */

/* The TVs of the Hub's devices with "stateSource": "plugin" are asked for their PowerState, with
 * the same GET as power_state(). Nothing here waits: every step is one turn of main()'s poll(). */
#define MAX_DEVS 8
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
/* After a power command that went past this plugin (command_sent) a change is reported at once, an
 * unchanged state once, after this long: not sooner, or the change that comes right after it would wait
 * for REPORT_GAP_MS */
#ifndef TELL_AFTER_MS
#define TELL_AFTER_MS 2000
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
    uint64_t tell_from;  /* command_sent: the first answer from here on is reported also when it says nothing new */
    int want;            /* PW_ON, PW_OFF: where that command leads; PW_UNKNOWN: a toggle */
    size_t len;
    char buf[4096];
} watch_t;

typedef struct { char id[64], host[64]; } hdev_t;

static watch_t s_watch[MAX_DEVS]; /* one per host: two devices may be the same TV */
static hdev_t s_dev[MAX_DEVS], s_new[MAX_DEVS]; /* s_new: the list being read */
static int s_ndev, s_nnew;
static inv_t s_inv = {.fd = -1};
static int s_dirty; /* there is something new to report */
static uint64_t s_reported;

/* The interface this socket goes out of has a link. Without this check a Hub that lost its Wi-Fi
 * would call every TV off. */
PLG_FN int net_up(int fd) {
    struct sockaddr_in me, a;
    socklen_t len = sizeof(me);
    struct ifreq ifr[16];
    struct ifconf ic = {.ifc_len = sizeof(ifr), .ifc_req = ifr};
    if (getsockname(fd, (struct sockaddr *)&me, &len) != 0 || ioctl(fd, SIOCGIFCONF, &ic) != 0)
        return 1; /* cannot tell */
    for (int i = 0; i < ic.ifc_len / (int)sizeof(ifr[0]); i++) {
        memcpy(&a, &ifr[i].ifr_addr, sizeof(a));
        if (a.sin_family != AF_INET || a.sin_addr.s_addr != me.sin_addr.s_addr) continue;
        if (ioctl(fd, SIOCGIFFLAGS, &ifr[i]) != 0) return 1;
        return (ifr[i].ifr_flags & IFF_UP) && (ifr[i].ifr_flags & IFF_RUNNING);
    }
    return 0;
}
#ifndef NET_UP
#define NET_UP net_up /* a test puts its own here */
#endif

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
    watch_close(t);
    t->due = now;
    t->fast_until = now + FAST_FOR_MS;
    t->hold_until = now + HOLD_REPORT_MS;
}

static void power_sent(const char *host, int want) {
    for (int i = 0; i < MAX_DEVS; i++) if (s_watch[i].host[0] && plg_streq(s_watch[i].host, host)) look_now(&s_watch[i], want);
}

/* A poll ended. "on" and "standby" count at once, anything else after POLL_MISSES in a row. */
static void poll_end(watch_t *t, int how) {
    watch_close(t);
    t->count = how == t->last ? t->count + 1 : 1;
    t->last = how;
    if (how <= A_NO_STATE) t->seen = 1;
    if (how <= A_STANDBY || t->count >= POLL_MISSES) {
        int power = how == A_ON ? PW_ON : how == A_STANDBY || (how == A_SILENT && t->seen) ? PW_OFF : PW_UNKNOWN;
        int available = power != PW_UNKNOWN || how == A_NO_STATE;
        if (power != t->power || available != t->available) {
            printf("[*] " ID ": %s is %s\n", t->host, power == PW_ON ? "on" : power == PW_OFF ? "off" :
                   available ? "there, but does not say whether it is on" : "not known to be on or off");
            t->power = power;
            t->available = available;
            /* not where the command leads: that is still to come, or the TV missed the command */
            if (t->want == PW_UNKNOWN || power == t->want) t->fast_until = t->tell_from = 0;
            s_dirty = 1;
        }
        /* the TV was there already: a step that waits for it needs a report after its command */
        int there = t->hold_until && power == t->want;
        if (there || (t->tell_from && plg_mono_ms() >= t->tell_from)) {
            s_dirty = 1;
            t->tell_from = 0;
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

/* After a command_sent half as long: three polls without an answer, a TV that sleeps, must be over soon after
 * TELL_AFTER_MS, or the step that waits for them gives up without knowing */
static uint64_t poll_wait(const watch_t *t) { return t->tell_from ? POLL_WAIT_MS / 2 : POLL_WAIT_MS; }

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
    t->deadline = plg_mono_ms() + poll_wait(t);
    fcntl(t->fd, F_SETFL, fcntl(t->fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(t->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        poll_end(t, errno == ECONNREFUSED ? A_SILENT : A_NOT_ASKED); /* no route, no network */
    } else if (!NET_UP(t->fd)) {
        poll_end(t, A_NOT_ASKED);
    }
}

/* A host name is looked up in a child process, as plg_lookup() does, but without waiting for it */
static int lookup_start(watch_t *t) {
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
    t->deadline = plg_mono_ms() + poll_wait(t);
    return 0;
}

/* ip: "" when the lookup failed. The last address stays then: a name can go with its TV. */
static void lookup_end(watch_t *t, const char *ip) {
    int ok = plg_parse_ipv4(ip, &t->ip) == 0;
    watch_close(t);
    t->lookup_at = plg_mono_ms() + (ok ? LOOKUP_AGAIN_MS : LOOKUP_AGAIN_MS / 6);
    if (t->ip.s_addr) dial(t);
    else poll_end(t, A_NOT_ASKED);
}

static void poll_start(watch_t *t, uint64_t now) {
    t->asked_at = now;
    t->len = 0;
    t->buf[0] = '\0';
    if (plg_parse_ipv4(t->host, &t->ip) != 0 && now >= t->lookup_at && (!t->ip.s_addr || t->power != PW_ON)) {
        if (lookup_start(t) != 0) lookup_end(t, "");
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
        lookup_end(t, ip);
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
        t->deadline = plg_mono_ms() + poll_wait(t);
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
static void watch_step(watch_t *t, uint64_t now) {
    if (t->stage != ST_IDLE && now >= t->deadline) {
        if (t->stage == ST_LOOKUP) lookup_end(t, "");
        else poll_end(t, t->stage == ST_CONNECT ? A_SILENT : answer_of(t));
    }
    if (t->stage == ST_IDLE && now >= t->due) poll_start(t, now);
}

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    if (s_nnew == MAX_DEVS) return;
    hdev_t *d = &s_new[s_nnew];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    plg_json_str(cfg[0] ? cfg : dev, "host", d->host, sizeof(d->host));
    if (!d->host[0]) plg_json_str(cfg[0] ? cfg : dev, "ip_address", d->host, sizeof(d->host));
    for (int i = 0; i < s_nnew; i++) if (strcmp(s_new[i].id, d->id) == 0) return; /* refused with the whole report */
    if (d->id[0] && d->host[0]) s_nnew++;
}

static watch_t *watch_of(const char *host) {
    for (int i = 0; i < MAX_DEVS; i++) if (plg_streq(s_watch[i].host, host)) return &s_watch[i];
    return NULL;
}

/* The whole list was read: it replaces the devices known until now. A TV that stays keeps its state. */
static void inv_done(void) {
    int same = s_nnew == s_ndev;
    for (int i = 0; same && i < s_ndev; i++) same = !strcmp(s_new[i].id, s_dev[i].id) && !strcmp(s_new[i].host, s_dev[i].host);
    if (same) return;
    memcpy(s_dev, s_new, sizeof(s_dev));
    s_ndev = s_nnew;
    s_dirty = 1;
    printf("[*] " ID ": reporting the power of %d device(s) to the Hub\n", s_ndev);
    for (int i = 0; i < MAX_DEVS; i++) {
        int used = 0;
        for (int k = 0; k < s_ndev; k++) used |= plg_streq(s_dev[k].host, s_watch[i].host);
        if (used) continue;
        watch_close(&s_watch[i]);
        s_watch[i].host[0] = '\0';
    }
    for (int i = 0; i < s_ndev; i++) {
        watch_t *t = watch_of(s_dev[i].host);
        if (t || !(t = watch_of(""))) continue;
        memset(t, 0, sizeof(*t));
        snprintf(t->host, sizeof(t->host), "%s", s_dev[i].host);
        /* a token or a learned MAC: it was a TV before the plugin started, silence means off */
        char token[200], mac[200];
        path_for("token", t->host, token, sizeof(token));
        wol_mac_path(s_data, t->host, mac, sizeof(mac));
        t->seen = access(token, F_OK) == 0 || access(mac, F_OK) == 0;
        look_now(t, PW_UNKNOWN);
    }
}

/* When the next report is due */
static uint64_t report_at(void) {
    if (!s_dirty && !s_ndev) return UINT64_MAX;
    uint64_t at = s_dirty ? 0 : s_reported + HEARTBEAT_MS;
    for (int i = 0; i < MAX_DEVS; i++) {
        const watch_t *t = &s_watch[i];
        if (!t->host[0]) continue;
        /* a TV that was on misses polls: it may be off, so "on" is not said again */
        if (!s_dirty && t->power == PW_ON && t->last > A_STANDBY) at = s_reported + 3 * HEARTBEAT_MS;
    }
    for (int i = 0; i < MAX_DEVS; i++) if (s_watch[i].host[0] && at < s_watch[i].hold_until) at = s_watch[i].hold_until;
    return s_reported && at < s_reported + REPORT_GAP_MS ? s_reported + REPORT_GAP_MS : at;
}

/* Every device each time; none left: an empty report, once */
static void report(int fd) {
    for (int i = 0; i < s_ndev; i++) {
        const watch_t *t = watch_of(s_dev[i].host);
        if (!t) continue;
        hub_state_add(&(hub_state_t){.id = s_dev[i].id, .available = t->available, .volume = -1, .muted = -1,
                                     .power = t->power == PW_ON ? "on" : t->power == PW_OFF ? "off" : "unknown"});
    }
    errno = 0; /* hub_state_send() does not say whether the Hub took it */
    hub_state_send(fd, ID);
    s_dirty = errno != 0; /* again after REPORT_GAP_MS */
    s_reported = plg_mono_ms();
}

/* What the Hub did without this plugin (manifest "events"). A power command that went to the TV over
 * infrared, or to a device the user linked to it: the TV is asked often, as after a power command of
 * this plugin. A step that checks the power also has to hear that the TV did not react, or it would
 * wait for the next HEARTBEAT_MS. Nothing goes to the TV but the question. */
static void on_event(const char *name, const char *buf) {
    if (strcmp(name, "config_changed") == 0) {
        if (plg_json_has(buf, "files", "devices")) s_inv.next = 0; /* also right after a read that is under way */
        return;
    }
    if (strcmp(name, "command_sent") != 0) return;
    char dev[64], power[16];
    plg_json_str(buf, "device", dev, sizeof(dev));
    plg_json_str(buf, "power", power, sizeof(power));
    if (!power[0]) return;
    int want = strcmp(power, "on") == 0 ? PW_ON : strcmp(power, "off") == 0 ? PW_OFF : PW_UNKNOWN;
    for (int i = 0; i < s_ndev; i++) {
        int own = strcmp(s_dev[i].id, dev) == 0;
        if (!own && !plg_json_has(buf, "linkedTo", s_dev[i].id)) continue;
        watch_t *t = watch_of(s_dev[i].host);
        if (!t) continue;
        look_now(t, own ? want : PW_UNKNOWN);
        t->tell_from = plg_mono_ms() + TELL_AFTER_MS;
    }
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    take_hub_name(buf);
    int port = (int)plg_json_int(buf, "port", 8002);
    if (port <= 0 || port > 65535) port = 8002;

    if (plg_streq(m.action, "start_pair")) {
        struct in_addr a;
        if (plg_resolve_ipv4(m.host, &a) != 0) {
            plg_status(ID, 0, "start_pair", "error", "Enter the TV's address (IPv4 or a host name the Hub can resolve)", "");
            return;
        }
        long t = plg_json_int(buf, "timeout_s", 45);
        snprintf(s_pair.host, sizeof(s_pair.host), "%s", m.host);
        s_pair.until_ms = plg_mono_ms() + (uint64_t)(t > 5 ? t - 2 : 3) * 1000;
        tv_close(); /* a new connection: the TV shows the prompt to a client that has no token */
        if (tv_connect(m.host, port) != 0 && s_ws.fd < 0) pair_end(0, "The TV does not answer: turn it on and check the address");
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    const char *cmd = m.command;

    if (plg_streq(cmd, "Connect") || plg_streq(cmd, "Disconnect")) {
        if (!plg_once(&m)) return;
        if (plg_streq(cmd, "Disconnect")) {
            release_held();
            if (s_ws.fd >= 0) printf("[*] " ID ": disconnected from %s\n", s_tv.host);
            tv_close();
        } else if (tv_connect(m.host, port) != 0) {
            printf("[-] " ID ": Connect to %s failed\n", m.host);
        }
        return;
    }
    if (plg_streq(cmd, "PowerOn") || plg_streq(cmd, "PowerOff") || plg_streq(cmd, "WakeOnLan")) {
        if (!plg_once(&m)) return;
        char mac[32];
        plg_json_str(buf, "mac", mac, sizeof(mac));
        release_held();
        if (plg_streq(cmd, "WakeOnLan")) wol_wake(s_data, m.host, mac, "", 0);
        else do_power(m.host, port, cmd, mac);
        power_sent(m.host, plg_streq(cmd, "PowerOff") ? PW_OFF : PW_ON);
        return;
    }
    if (plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:") || plg_prefix(cmd, "text:")) {
        if (!plg_once(&m)) return;
        release_held();
        if (plg_prefix(cmd, "text:")) send_text(m.host, port, cmd + 5);
        else launch_app(m.host, port, strchr(cmd, ':') + 1);
        return;
    }

    const char *key = map_key(cmd);
    if (!key) {
        printf("[-] " ID ": unknown command '%s'\n", cmd);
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
    if (m.is_press || m.is_repeat) { /* a repeat without a held key: its press was lost */
        if (send_key(m.host, port, "Press", key) == 0) {
            snprintf(s_held.key, sizeof(s_held.key), "%s", key);
            s_held.last_ms = plg_mono_ms();
        }
    } else if (send_key(m.host, port, "Click", key) != 0) {
        printf("[-] " ID ": %s not sent to %s\n", key, m.host);
    }
    if (plg_prefix(key, "KEY_POWER") && !m.is_repeat) power_sent(m.host, PW_UNKNOWN);
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_data = plg_data_dir(ID);
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports: nothing to poll */
    int reports = hub && hub[0];
    int told = plg_event_on("config_changed"); /* the Hub says when its device list changed */
    char buf[4096], event[32];
    while (plg_running) {
        struct pollfd pfd[3 + MAX_DEVS] = { { .fd = fd, .events = POLLIN }, { .fd = s_ws.fd, .events = POLLIN },
                                            { .fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT } };
        int busy = s_held.key[0] || s_pair.host[0];
        uint64_t now = plg_mono_ms(), wake = ws_pending(&s_ws) ? now : now + (busy ? 100 : 1000);
        if (reports && report_at() < wake) wake = report_at();
        if (reports && s_inv.fd < 0 && s_inv.next < wake) wake = s_inv.next;
        for (int i = 0; i < MAX_DEVS; i++) {
            const watch_t *t = &s_watch[i];
            int asking = t->host[0] && t->stage != ST_IDLE;
            pfd[3 + i] = (struct pollfd){ .fd = asking ? t->fd : -1, .events = t->stage == ST_CONNECT ? POLLOUT : POLLIN };
            uint64_t at = asking ? t->deadline : t->due;
            if (t->host[0] && at < wake) wake = at;
        }
        int pr = poll(pfd, 3 + MAX_DEVS, wake > now ? (int)(wake - now) : 0);
        if (pr < 0 && errno != EINTR) break;
        if (s_ws.fd >= 0 && (ws_pending(&s_ws) || (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)))) pump(0);
        if (s_held.key[0] && plg_mono_ms() - s_held.last_ms > PLG_HOLD_DEADLINE_MS) {
            printf("[-] " ID ": %s had no repeat or release for %d ms, releasing it\n", s_held.key, PLG_HOLD_DEADLINE_MS);
            release_held();
        }
        if (s_pair.host[0] && plg_mono_ms() > s_pair.until_ms) pair_end(0, "No answer on the TV: press Allow when it asks, then pair again");
        for (int i = 0; i < MAX_DEVS; i++) {
            if (pfd[3 + i].revents) watch_event(&s_watch[i]);
            if (s_watch[i].host[0]) watch_step(&s_watch[i], plg_mono_ms());
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, pfd[2].revents, inv_device)) inv_done();
        if (reports && s_inv.fd < 0 && plg_mono_ms() >= s_inv.next) {
            s_nnew = 0;
            inv_start(&s_inv);
            if (told && s_inv.fd >= 0) s_inv.next += 9 * INVENTORY_MS; /* an event can get lost */
        }
        /* a report only when no command waits: it could be a power command, and the report older */
        if (pr > 0 && (pfd[0].revents & POLLIN)) {
            if (plg_recv(fd, buf, sizeof(buf), 0) > 0) {
                if (plg_event(buf, event, sizeof(event))) on_event(event, buf); /* first: never a command */
                else handle(buf);
            }
        } else if (reports && plg_mono_ms() >= report_at()) {
            report(fd);
        }
    }
    for (int i = 0; i < MAX_DEVS; i++) watch_close(&s_watch[i]);
    if (s_inv.fd >= 0) close(s_inv.fd);
    release_held();
    tv_close();
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
