/* What samsung-soundbar knows of each soundbar, and one request to it. Part of samsung_soundbar.c.
 *
 * No model name or year decides. A soundbar has up to three ways in: WAM, IP Control, and UPnP for volume
 * and mute. Each function takes the first way that this soundbar has (way_of()). What a way cannot do is
 * learned from its answers and stored in caps-<host>. */

enum { W_WAM, W_IPC, W_UPNP, W_COUNT };
enum { F_POWER, F_VOLUME, F_MUTE, F_INPUT, F_SPEAKER, F_SOUND, F_EQ, F_EQLIST, F_BASS, F_TREBLE, F_WOOFER, F_REAR,
       F_SLEEP, F_VOICE, F_PLAY, F_VERSION, F_MODEL, F_FEATURE, F_COUNT };

/* WAM: how a function is read and set, the message that answers both, and the field with the value */
static const struct { const char *name, *get, *set, *param, *type, *reply, *field; } s_wam[F_COUNT] = {
    [F_POWER] = {"power", "GetPowerStatus", "SetPowerStatus", "powerstatus", "dec", "PowerStatus", "powerStatus"},
    [F_VOLUME] = {"volume", "GetVolume", "SetVolume", "volume", "dec", "VolumeLevel", "volume"},
    [F_MUTE] = {"mute", "GetMute", "SetMute", "mute", "str", "MuteStatus", "mute"},
    [F_INPUT] = {"input", "GetFunc", "SetFunc", "function", "str", "CurrentFunc", "function"},
    [F_SPEAKER] = {"speaker", "GetSpeakerStatus", NULL, NULL, NULL, "SpeakerStatus", "mode"},
    [F_SOUND] = {"sound", "GetSoundMode", "SetSoundMode", "soundmode", "str", "SoundMode", "soundMode"},
    [F_EQ] = {"eq", "GetCurrentEQMode", "Set7bandEQMode", "presetindex", "dec", "CurrentEQMode", "presetindex"},
    [F_EQLIST] = {"eqlist", "Get7BandEQList", NULL, NULL, NULL, "7BandEQList", "listcount"},
    [F_BASS] = {"bass", "GetEQBass", "SetEQBass", "eqbass", "dec", "EQBass", "eqbass"},
    [F_TREBLE] = {"treble", "GetEQTreble", "SetEQTreble", "eqtreble", "dec", "EQTreble", "eqtreble"},
    [F_WOOFER] = {"woofer", "GetWooferLevel", "SetWooferLevel", "wooferlevel", "dec", "WooferLevel", "level"},
    [F_REAR] = {"rear", "GetRearLevel", "SetRearLevel", "level", "dec", "RearLevel", "level"},
    [F_SLEEP] = {"sleep", "GetSleepTimer", "SetSleepTimer", "sleeptime", "dec", "SleepTime", "sleepoption"},
    [F_VOICE] = {"voice", "GetAudioUI", "SetAudioUI", "audioui", "str", "AudioUI", "audioui"},
    [F_PLAY] = {"play", "GetPlayStatus", NULL, NULL, NULL, "PlayStatus", "playstatus"}, /* CPM */
    [F_VERSION] = {"version", "GetSoftwareVersion", NULL, NULL, NULL, "SoftwareVersion", "version"},
    [F_MODEL] = {"model", "GetMainInfo", NULL, NULL, NULL, "MainInfo", "spkmodelname"},
    [F_FEATURE] = {"feature", "GetFeature", NULL, NULL, NULL, "Feature", "numofhdmi"}, /* its list of inputs */
};
/* IP Control: the methods, and the name of the value */
static const struct { const char *get, *set, *field; } s_ipm[F_COUNT] = {
    [F_POWER] = {"powerControl", "powerControl", "power"},
    [F_VOLUME] = {"getVolume", "volumeControl", "volume"},
    [F_MUTE] = {"getMute", "muteControl", "mute"},
    [F_INPUT] = {"inputSelectControl", "inputSelectControl", "inputSource"},
    [F_SOUND] = {"soundModeControl", "soundModeControl", "soundMode"},
    [F_MODEL] = {"getIdentifier", NULL, "identifier"},
};
#define BIT(f) (1u << (f))
/* For the Hub's state, and for a check of what the soundbar has. F_PLAY is never read on another input
 * than Wi-Fi: the soundbar then tells every client that it is on Wi-Fi. */
#define READ_STATE (BIT(F_POWER) | BIT(F_VOLUME) | BIT(F_MUTE) | BIT(F_INPUT) | BIT(F_SPEAKER))
#define READ_ALL (BIT(F_COUNT) - 1 - BIT(F_PLAY))

enum { CAN_READ = 1, CAN_SET = 2, CAN_NOT = 4, CAN_NOT_SET = 8 }; /* 0: unconfirmed */
/* How a request ended. A_UNSURE: accepted, but the answer does not show the value. A_NONE: no such function.
 * A_TOKEN: IP Control does not let the Hub in */
enum { A_OK = 1, A_UNSURE, A_REFUSED, A_NONE, A_SILENT, A_GONE, A_TOKEN };
enum { D_WAM = 1, D_WAM_2, D_PAGE, D_IPC, D_UPNP, D_READ }; /* the steps of a check */
enum { FOR_JOB = 1, FOR_READ, FOR_DETECT, FOR_WAKE };

/* A command on its way */
enum { K_SET, K_STEP, K_VOLUME, K_MUTE, K_MUTE_KEY, K_POWER, K_EQ, K_RAW, K_TVSPEAKERS, K_SOUND };
typedef struct {
    char id[32];             /* for the reply */
    int kind, fn, way, phase, alt, sent;
    char val[48];            /* WAM: the value, or several to try: "arc|optical" */
    char what[40];           /* for messages */
    char ipv[48];            /* the same for IP Control, for inputs and sound modes */
    char raw[400], ep[4];    /* K_RAW: the XML and its address. IP Control: "IP", and the method in val */
    int delta, left, tries, unsure; /* unsure: an input did nothing, but it may be there */
    char first[24], last[24]; /* K_SOUND: the sound mode at the beginning, and the last one read, */
    int early;               /* an input: it was tried right after power on */
    int gap, check;          /* the time from a press to reading it, and: it is only looked at whether the mode stays */
    uint64_t until, since;   /* a new value is read again until then */
} job_t;

typedef struct {
    char host[64]; /* empty: a free slot */
    struct in_addr ip;
    lookup_t name;         /* the address of its host name */
    uint64_t used;
    /* stored */
    char model[32], version[48];
    int wam, ipc;  /* their ports, 0: none */
    upnp_at_t upnp;
    unsigned char can[W_COUNT][F_COUNT];
    char tv_in[16]; /* the value of InputTV that worked */
    char no[160];   /* inputs it refused: "aux|usb|ip:ARC" */
    char has[80], hasnt[80]; /* WAM: the inputs its own list says yes and no to. Not in one of them: not known */
    /* state */
    char cur[F_COUNT][32]; /* "" not known */
    char eqs[160];         /* "0=NONE|1=POP|" */
    int rear_off;          /* no rear speakers connected */
    int dev;               /* a device of the Hub reports it */
    int seen;              /* a soundbar answered here once: only then silence means off */
    int misses, away, no_net;
    uint32_t want, silent; /* functions to read; the ones that gave no answer once */
    uint64_t read_at, ev_at, ev_open_at;
    int ev_tries, ev_short, learned; /* ev_short: so many event connections in a row ended soon */
    /* finding its connections: 0 not running */
    int detect, found, user_check;
    int tv, no_tv;         /* it is a TV; it is certainly none */
    uint64_t detect_at;
    /* requests */
    wam_t cmd, ev, slow;   /* slow: a command whose answer takes long and that nobody waits for */
    int asking, way, fn, set, closed; /* closed: its port refused the connection */
    int sure;              /* a refusal that is certainly the answer to our request */
    char asked[48];        /* the value being set */
    uint64_t asked_at, on_at; /* when the last request began (not the one that reads a new value back), and when it was seen going on */
    /* IP Control */
    int bad_token, ipc_off, other_key, ipc_ms, no_keys, rested;
    char token[200];       /* one that could not be saved */
    uint64_t token_at, tokens[3], token_rest; /* the last requests for one */
    int missed_fn;         /* a WAM value that did not change, by function + 1 */
    char missed[32], missed_in[48]; /* an input that did nothing, without a word */
    job_t jobs[8];
    int njobs;
    uint64_t job_at;       /* the first one goes on then */
    int vol_want, vol_delta, max_volume; /* vol_want: -1 none */
    char mac[32], sound_ir[IR_MAX]; /* sound_ir: the infrared code of its SOUND MODE key */
    uint64_t wake_until, wake_next, wake_look; /* the end, the next packet, and with a held input the next look */
    job_t held;            /* the last input command that came while it was being woken */
    int hold;
    /* an event of the Hub: it is read often until then, or until it goes on or off */
    uint64_t look_until, look_next, still_at; /* still_at: its state is reported then also when it stayed the same */
    int look_was;
} bar_t;

#define MAX_DEVS 8
static bar_t s_bars[MAX_DEVS + 2];
static const char *s_data;
static int s_probe;       /* --probe: the check runs without a Hub */
static int s_dirty;       /* there is something new to report */
static upnp_t s_upnp;     /* one request at a time, for all soundbars */
static bar_t *s_upnp_bar; /* whose */
static ipc_t s_ipc;       /* the same for IP Control */
static bar_t *s_ipc_bar;
static bar_t *s_key_bar;  /* whose infrared key the Hub sends now (ir_key.h) */

#ifndef GET_MS
#define GET_MS 2000 /* an answer usually takes 0.2 s, */
#endif
#ifndef SET_MS
#define SET_MS 3000 /* another input 1 s. The Hub waits 5 s for the reply, and the value is read back after it */
#endif

#define SOUND_MS 1500 /* a sound mode: soon there, and some models never answer. An input right after power on: it is sent again */

/* Right after it was switched on a soundbar can stay silent, or do nothing: that says nothing about what it has */
#ifndef JUST_ON_MS
#define JUST_ON_MS 5000
#endif
static int just_on(const bar_t *b) {
    return b->on_at && b->asked_at < b->on_at + JUST_ON_MS;
}

static void answered(bar_t *b, int r);
static void tvspeakers_sent(bar_t *b);
static void ask_ipc(bar_t *b, int f, const char *value);

/* ---- What is stored ---- */

static void caps_path(const bar_t *b, char *out, size_t sz) {
    snprintf(out, sz, "%s/caps-%s", s_data, b->host);
}

static void caps_save(const bar_t *b) {
    static const char *const way[] = {"wam", "ipc", "upnp"};
    char path[200], text[1279];
    if (s_probe) return; /* the running plugin has its own */
    size_t n = (size_t)snprintf(text, sizeof(text), "model %s\nversion %s\nwam %d\nipc %d\nupnp %d%s\ntv %s\nno %s\nhas %s\nhasnt %s\n", b->model, b->version, b->wam, b->ipc,
                                b->upnp.port, b->upnp.path, b->tv_in, b->no, b->has, b->hasnt);
    for (int w = 0; w < W_COUNT; w++) {
        for (int f = 0; f < F_COUNT; f++) {
            int c = b->can[w][f];
            if (c && n < sizeof(text)) n += (size_t)snprintf(text + n, sizeof(text) - n, "%s.%s %s%s%s%s\n", way[w], s_wam[f].name,
                                                             c & CAN_READ ? "r" : "", c & CAN_SET ? "s" : "", c & CAN_NOT ? "n" : "", c & CAN_NOT_SET ? "x" : "");
        }
    }
    caps_path(b, path, sizeof(path));
    plg_write_file(path, text, 0644); /* only when it changed */
}

static int caps_load(bar_t *b) {
    char path[200], text[1280], *save = NULL;
    caps_path(b, path, sizeof(path));
    if (plg_read_file(path, text, sizeof(text)) < 0) return -1;
    for (char *l = strtok_r(text, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *v = strchr(l, ' ');
        if (!v) continue;
        *v++ = '\0';
        if (strcmp(l, "model") == 0) snprintf(b->model, sizeof(b->model), "%s", v);
        else if (strcmp(l, "version") == 0) snprintf(b->version, sizeof(b->version), "%s", v);
        else if (strcmp(l, "wam") == 0) b->wam = atoi(v);
        else if (strcmp(l, "ipc") == 0) b->ipc = b->no_tv = atoi(v);
        else if (strcmp(l, "tv") == 0) snprintf(b->tv_in, sizeof(b->tv_in), "%s", v);
        else if (strcmp(l, "no") == 0) snprintf(b->no, sizeof(b->no), "%s", v);
        else if (strcmp(l, "has") == 0) snprintf(b->has, sizeof(b->has), "%s", v);
        else if (strcmp(l, "hasnt") == 0) snprintf(b->hasnt, sizeof(b->hasnt), "%s", v);
        else if (strcmp(l, "upnp") == 0 && strchr(v, '/')) {
            b->upnp.port = atoi(v);
            snprintf(b->upnp.path, sizeof(b->upnp.path), "%s", strchr(v, '/'));
        }
        int w = strncmp(l, "wam.", 4) == 0 ? W_WAM : strncmp(l, "ipc.", 4) == 0 ? W_IPC : strncmp(l, "upnp.", 5) == 0 ? W_UPNP : -1;
        for (int f = 0; w >= 0 && f < F_COUNT; f++) {
            if (strcmp(strchr(l, '.') + 1, s_wam[f].name) != 0) continue;
            b->can[w][f] = strchr(v, 'n') ? CAN_NOT : (unsigned char)((strchr(v, 'r') ? CAN_READ : 0) | (strchr(v, 's') ? CAN_SET : 0) | (strchr(v, 'x') ? CAN_NOT_SET : 0));
        }
    }
    return 0;
}

static void caps_set(bar_t *b, int w, int f, unsigned char can) {
    unsigned char was = b->can[w][f];
    if (can == CAN_NOT && was & (CAN_READ | CAN_SET)) return; /* it worked before: it is busy, or another client was meant */
    if (can == CAN_NOT) b->can[w][f] = CAN_NOT;
    else if (can == CAN_READ) b->can[w][f] = (unsigned char)((was & ~CAN_NOT) | CAN_READ);
    else b->can[w][f] = (unsigned char)((was & CAN_READ) | can); /* CAN_SET or CAN_NOT_SET */
    if (was == b->can[w][f]) return;
    if (!b->detect) caps_save(b);
}

static void bar_close(bar_t *b) {
    wam_close(&b->cmd);
    wam_close(&b->ev);
    wam_close(&b->slow);
    if (s_upnp_bar == b) {
        upnp_stop(&s_upnp);
        s_upnp_bar = NULL;
    }
    if (s_ipc_bar == b) {
        ipc_stop(&s_ipc);
        s_ipc_bar = NULL;
    }
    if (s_key_bar == b) {
        key_stop();
        s_key_bar = NULL;
    }
    b->asking = 0;
}

/* What is known of the soundbar at host. More of them than places: the one used longest ago makes room. */
static bar_t *bar_of(const char *host) {
    bar_t *b = NULL;
    for (size_t i = 0; i < sizeof(s_bars) / sizeof(s_bars[0]); i++) {
        if (s_bars[i].host[0] && plg_streq(s_bars[i].host, host)) {
            s_bars[i].used = plg_mono_ms();
            return &s_bars[i];
        }
        if (!s_bars[i].dev && (!b || s_bars[i].used < b->used)) b = &s_bars[i];
    }
    bar_close(b);
    lookup_stop(&b->name);
    memset(b, 0, sizeof(*b));
    b->cmd.fd = b->ev.fd = b->slow.fd = -1;
    b->cmd.deadline = b->ev.deadline = b->slow.deadline = UINT64_MAX;
    b->vol_want = -1;
    b->max_volume = 100;
    snprintf(b->host, sizeof(b->host), "%s", host);
    snprintf(b->name.host, sizeof(b->name.host), "%s", host);
    b->used = plg_mono_ms();
    if (caps_load(b) == 0) b->seen = 1;
    else b->detect = 1; /* the first contact */
    return b;
}

/* The soundbar's address in b->ip. 0: it is there, 1: wait, its name is being looked up, -1: not known */
static int bar_ip(bar_t *b) {
    int r = lookup_ip(&b->name);
    b->ip = b->name.ip;
    return r > 0 ? 0 : r ? -1 : 1;
}

/* For the log: no address in it. The number is there when there are several. */
static const char *bar_name(const bar_t *b) {
    static char name[48];
    int n = 0;
    for (size_t i = 0; i < sizeof(s_bars) / sizeof(s_bars[0]); i++) n += s_bars[i].host[0] != '\0';
    snprintf(name, sizeof(name), "%s", b->model[0] ? b->model : "the soundbar");
    if (n > 1) snprintf(name + strlen(name), sizeof(name) - strlen(name), " (%d)", (int)(b - s_bars) + 1);
    return name;
}

/* ---- Ways ---- */

static int way_can(const bar_t *b, int w, int f, int set) {
    if (b->can[w][f] & CAN_NOT || (set && b->can[w][f] & CAN_NOT_SET)) return 0;
    if (w == W_WAM) return b->wam && (set ? s_wam[f].set : s_wam[f].get) != NULL;
    if (w == W_IPC) return b->ipc && (set ? s_ipm[f].set : s_ipm[f].get) != NULL;
    if (f == F_VERSION) return !b->wam && !set; /* the information page, with the same client as UPnP */
    return b->upnp.port && (f == F_VOLUME || f == F_MUTE);
}

/* The way number nth (0 is the best) for a function, -1 when there is none */
static int way_of(const bar_t *b, int f, int set, int nth) {
    for (int i = 0; i < W_COUNT; i++) {
        int w = f != F_SOUND || i > W_IPC ? i : !i; /* sound modes: IP Control first */
        if (way_can(b, w, f, set) && nth-- == 0) return w;
    }
    return -1;
}

/* list "a|b": value is one of them */
static int in_list(const char *list, const char *value) {
    size_t n = strlen(value);
    for (const char *p = list; n && *p; p += strcspn(p, "|"), p += *p == '|') {
        if (strcspn(p, "|") == n && strncasecmp(p, value, n) == 0) return 1;
    }
    return 0;
}

/* Entry nth of the list. 0 when there is none */
static int list_item(const char *list, int nth, char *out, size_t sz) {
    const char *p = list;
    while (nth-- > 0) {
        p += strcspn(p, "|");
        if (!*p++) return 0;
    }
    snprintf(out, sz, "%.*s", (int)strcspn(p, "|"), p);
    return out[0] != '\0';
}

/* ---- State ---- */

/* The name of a Wi-Fi input: "wifidlna" and "wifiidle" were seen */
static int has_wifi(const char *name) {
    for (; *name; name++) if (plg_prefix(name, "wifi")) return 1;
    return 0;
}

static int same_input(const char *a, const char *b) {
    return plg_streq(a, b) || (has_wifi(a) && has_wifi(b));
}

static void learn(bar_t *b, int f, const char *value) {
    if (f == F_POWER && strcmp(value, "0") == 0 && !b->wam) b->want = 0; /* nothing else to read */
    if (strcmp(b->cur[f], value) == 0) return;
    if (f == F_POWER && strcmp(value, "1") == 0) b->on_at = plg_mono_ms();
    if (f == F_POWER && strcmp(value, "1") == 0 && b->cur[F_POWER][0]) b->want |= READ_STATE; /* switched on */
    snprintf(b->cur[f], sizeof(b->cur[f]), "%.31s", value);
    ipc_text(b->cur[f]);
    if (BIT(f) & (READ_STATE | BIT(F_PLAY))) s_dirty = 1;
    /* another input ends the TV speakers mode, and only Wi-Fi has something that plays */
    if (f == F_INPUT && b->cur[F_SPEAKER][0] && !plg_streq(b->cur[F_SPEAKER], "normal")) b->want |= BIT(F_SPEAKER);
    if (f == F_INPUT) {
        b->cur[F_PLAY][0] = '\0';
        b->want &= ~BIT(F_PLAY);
    }
    if (f == F_INPUT && plg_streq(value, "wifi") && b->wam) b->want |= BIT(F_PLAY);
}

/* The Hub's own network, as far as the last connection showed */
static void net_seen(bar_t *b, int up) {
    if (b->no_net == !up) return;
    b->no_net = !up;
    s_dirty = 1;
}

static const char *bar_addr(const bar_t *b, char ip[16]) {
    ip[0] = '\0';
    if (b->ip.s_addr) inet_ntop(AF_INET, &b->ip, ip, 16);
    return ip;
}

/* Its MAC address, for Wake-on-LAN */
static void bar_learn(const bar_t *b) {
    char ip[16];
    if (!s_probe) wol_learn_at(s_data, b->host, bar_addr(b, ip));
}

static int bar_wake(const bar_t *b) {
    char ip[16];
    return wol_wake_at(s_data, b->host, bar_addr(b, ip), b->mac);
}

/* It answered */
static void bar_there(bar_t *b) {
    if (b->away || !b->seen) s_dirty = 1;
    b->seen = 1;
    b->misses = b->away = b->no_net = 0;
    if (b->learned) return;
    b->learned = 1;
    bar_learn(b);
}

/* It did not. refused: there is something, but the port it had before is closed: the way at least one
 * model is in standby */
static void bar_missed(bar_t *b, int refused) {
    if (refused) net_seen(b, NET_UP(-1)); /* an answer: there is a network */
    if (b->no_net) return;
    if (++b->misses < 3 && !refused) return;
    if (!b->away) s_dirty = 1;
    b->away = 1;
    b->want = 0;
    memset(b->cur, 0, sizeof(b->cur));
}

/* ---- WAM ---- */

static int wam_xml_value(const char *v, char *out, size_t sz) {
    size_t n = 0;
    for (; *v; v++) {
        const char *e = *v == '&' ? "&amp;" : *v == '<' ? "&lt;" : *v == '>' ? "&gt;" : *v == '"' ? "&quot;" : NULL;
        int k = e ? snprintf(out + n, sz - n, "%s", e) : snprintf(out + n, sz - n, "%c", *v);
        if (k < 0 || n + (size_t)k >= sz) return -1;
        n += (size_t)k;
    }
    return 0;
}

static int ask_wam(bar_t *b, int f, const char *value) {
    char xml[400], v[100] = "";
    if (value) wam_xml_value(value, v, sizeof(v));
    if (!value) {
        snprintf(xml, sizeof(xml), "<name>%s</name>", s_wam[f].get);
    } else if (f == F_SLEEP) { /* counts in seconds */
        int off = strcmp(value, "0") == 0;
        snprintf(xml, sizeof(xml), "<name>SetSleepTimer</name><p type=\"str\" name=\"option\" val=\"%s\"/><p type=\"dec\" name=\"sleeptime\" val=\"%s\"/>",
                 off ? "off" : "start", v);
    } else {
        snprintf(xml, sizeof(xml), "<name>%s</name><p type=\"%s\" name=\"%s\" val=\"%s\"/>%s", s_wam[f].set, s_wam[f].type, s_wam[f].param, v,
                 f == F_REAR ? "<p type=\"str\" name=\"activate\" val=\"on\"/>" :
                 f == F_INPUT && plg_streq(value, "wifi") ? "<p type=\"str\" name=\"submode\" val=\"dlna\"/>" : ""); /* it ignores "wifi" alone */
    }
    return wam_open(&b->cmd, b->ip, b->wam, f == F_PLAY ? "CPM" : "UIC", xml, "");
}

static void list_add(char *list, size_t sz, const char *value) {
    size_t n = strlen(list);
    if (n + strlen(value) + 2 < sz) snprintf(list + n, sz - n, "%s%s", n ? "|" : "", value);
}

/* GetFeature: <input func="hdmi"><notav>111</notav><av>111</av></input>. A 1 is yes, only 0 is no. Some
 * soundbars leave entries empty: that says nothing. */
static void learn_inputs(bar_t *b, const char *msg) {
    char v[16];
    int hdmi = wam_get(msg, "numofhdmi", v, sizeof(v)) ? atoi(v) : 0;
    b->has[0] = b->hasnt[0] = '\0';
    for (const char *p = strstr(msg, "<input func=\""); p; p = strstr(p + 1, "<input func=\"")) {
        const char *end = strstr(p, "</input>"), *in = strchr(p, '>');
        size_t n = strcspn(p + 13, "\"");
        int yes = 0, no = 0, empty = 0;
        if (!end || !in || in > end) break;
        for (; in < end; in++) {
            yes |= *in == '1';
            no |= *in == '0';
            empty |= in + 1 < end && strncmp(in, "></", 3) == 0;
        }
        if (n >= sizeof(v) || strcspn(p + 13, "|\r\n") < n || (!yes && (!no || empty))) continue;
        snprintf(v, sizeof(v), "%.*s", (int)n, p + 13);
        if (strcmp(v, "hdmi") != 0) {
            list_add(yes ? b->has : b->hasnt, sizeof(b->has), has_wifi(v) ? "wifi" : v);
            continue;
        }
        for (int i = 1; i <= 4; i++) {
            snprintf(v, sizeof(v), "hdmi%d", i);
            if (!yes || hdmi > 0) list_add(yes && i <= hdmi ? b->has : b->hasnt, sizeof(b->has), v);
        }
    }
}

/* The value a request sets is the one that b->cur has now */
static int value_is(const bar_t *b, int f, const char *want) {
    if (f == F_SLEEP) return plg_streq(b->cur[f], strcmp(want, "0") == 0 ? "off" : "start");
    return b->cur[f][0] && (f == F_INPUT ? same_input(b->cur[f], want) : plg_streq(b->cur[f], want));
}

/* The name of a message is one of function f */
static int is_name(int f, const char *name) {
    return plg_streq(name, s_wam[f].reply) || plg_streq(name, s_wam[f].get) || (s_wam[f].set && plg_streq(name, s_wam[f].set));
}

/* The message on the connection of a command belongs to another client: it names another function */
static int is_other(const bar_t *b, const char *method) {
    char name[60];
    for (int k = 0; k < F_COUNT; k++) {
        if (k == b->fn || !is_name(k, method)) continue;
        if (b->fn >= 0) return 1;
        snprintf(name, sizeof(name), "<name>%s<", s_wam[k].get); /* a method of the user's own */
        if (strstr(b->jobs[0].raw, name)) continue;
        snprintf(name, sizeof(name), "<name>%s<", s_wam[k].set ? s_wam[k].set : "-");
        if (!strstr(b->jobs[0].raw, name)) return 1;
    }
    return 0;
}

/* A message, from the events or from a command's connection */
static void wam_message(bar_t *b, const char *msg, int from_cmd) {
    char method[48], v[48];
    int f, has = 0;
    if (!wam_get(msg, "method", method, sizeof(method))) return;
    for (f = 0; f < F_COUNT; f++) if (plg_streq(method, s_wam[f].reply)) break;
    if (f == F_COUNT && from_cmd && b->asking && b->fn >= 0 && !b->set && wam_get(msg, s_wam[b->fn].field, v, sizeof(v))) f = b->fn;
    bar_there(b);
    if (f < F_COUNT && !wam_ng(msg) && (has = wam_get(msg, s_wam[f].field, v, sizeof(v)) || f == F_FEATURE)) {
        if (f == F_EQLIST) {
            size_t n = 0;
            b->eqs[0] = '\0';
            for (const char *p = strstr(msg, "<presetindex>"); p; p = strstr(p + 1, "<presetindex>")) {
                const char *name = strstr(p, "<presetname>");
                if (!name || n + 1 >= sizeof(b->eqs)) break;
                name += 12;
                n += (size_t)snprintf(b->eqs + n, sizeof(b->eqs) - n, "%d=%.*s|", atoi(p + 13), (int)strcspn(name, "<"), name);
            }
        }
        if (f == F_FEATURE) learn_inputs(b, msg);
        if (f == F_INPUT && has_wifi(v)) snprintf(v, sizeof(v), "wifi");
        if (f == F_REAR && wam_get(msg, "connection", method, sizeof(method))) b->rear_off = plg_streq(method, "off");
        /* the function of a play status is the one of Wi-Fi also on another input */
        if (from_cmd && b->asking == FOR_READ && BIT(f) & READ_STATE && b->ev.stage == WAM_OPEN && b->cur[f][0] && !plg_streq(b->cur[f], v)) {
            wam_close(&b->ev); /* its event did not come: that connection may be dead */
            b->ev_at = plg_mono_ms() + RETRY_MS;
        }
        if (f != F_PLAY || plg_streq(b->cur[F_INPUT], "wifi")) learn(b, f, v);
    } else if (plg_streq(method, "StartPlaybackEvent") || plg_streq(method, "StopPlaybackEvent") || plg_streq(method, "PausePlaybackEvent")) {
        if (plg_streq(b->cur[F_INPUT], "wifi")) b->want |= BIT(F_PLAY);
    }
    if (!from_cmd || !b->asking) return;
    char what[48];
    wam_get(msg, "method", what, sizeof(what)); /* "method" may be something else by now */
    if (is_other(b, what) && (wam_ng(msg) || b->fn < 0)) return;
    b->sure = wam_ng(msg) && b->fn >= 0 && is_name(b->fn, what);
    if (wam_ng(msg)) answered(b, A_REFUSED);
    else if (b->fn < 0) answered(b, A_OK); /* a method of the user's own: any answer */
    else if (f != b->fn) { /* EQBass comes after EQMenu, the preset after three others */
        if (b->fn == F_EQ && b->set && plg_streq(method, "7bandEQMode")) answered(b, A_UNSURE);
    } else if (!b->set) answered(b, has ? A_OK : A_REFUSED);
    else if (value_is(b, f, b->asked)) answered(b, A_OK);
    /* else: the change of another client. Ours may still come. */
}

/* ---- One request ---- */

/* Reads a function (value NULL) or sets it. 1: it runs, 0: its connection is busy with another
 * soundbar, try again. Every end comes to answered(), also at once. */
static int ask(bar_t *b, int what, int w, int f, const char *value) {
    if ((w == W_UPNP && upnp_busy(&s_upnp)) || (w == W_IPC && ipc_busy(&s_ipc)) || bar_ip(b) == 1) return 0;
    b->closed = b->sure = b->rested = 0;
    if (value || what != FOR_JOB || !b->jobs[0].phase) b->asked_at = plg_mono_ms();
    b->asking = what;
    b->way = w;
    b->fn = f;
    b->set = value != NULL;
    snprintf(b->asked, sizeof(b->asked), "%s", value ? value : "");
    int rc = bar_ip(b);
    if (rc == 0 && w == W_IPC) {
        ask_ipc(b, f, value);
        return 1;
    }
    if (rc == 0 && w == W_WAM) rc = ask_wam(b, f, value);
    else if (rc == 0 && f == F_VERSION) {
        upnp_http(&s_upnp, b->ip, 8001, "GET", "/api/v2/");
        s_upnp_bar = b;
    } else if (rc == 0) {
        rc = f == F_VOLUME ? upnp_ask(&s_upnp, b->ip, &b->upnp, value ? "SetVolume" : "GetVolume", value ? "DesiredVolume" : NULL, value ? atoi(value) : 0)
                           : upnp_ask(&s_upnp, b->ip, &b->upnp, value ? "SetMute" : "GetMute", value ? "DesiredMute" : NULL, value && strcmp(value, "on") == 0);
        s_upnp_bar = b;
    }
    if (rc != 0) {
        b->closed = w == W_WAM && b->cmd.refused;
        if (w == W_WAM && !b->closed) net_seen(b, 0); /* no route, or no address for the name */
        answered(b, A_GONE);
    }
    return 1;
}

/* What poll() found on the command connection, and its deadline */
static void cmd_step(bar_t *b, short revents) {
    static char msg[WAM_MSG];
    wam_t *c = &b->cmd;
    if (c->stage == WAM_IDLE) return;
    int was = c->stage;
    if (was == WAM_CONNECT) net_seen(b, NET_UP(c->fd));
    if (wam_step(c, revents)) {
        c->deadline = plg_mono_ms() + (b->set && (b->fn == F_SOUND || (b->fn == F_INPUT && just_on(b))) ? SOUND_MS : b->set || b->fn < 0 ? SET_MS : GET_MS);
        if (b->asking == FOR_JOB && b->jobs[0].kind == K_TVSPEAKERS) {
            tvspeakers_sent(b);
            return;
        }
    }
    while (b->asking && b->way == W_WAM && wam_next(c, msg, sizeof(msg))) wam_message(b, msg, 1);
    if (!b->asking || b->way != W_WAM) return;
    b->closed = was == WAM_CONNECT && c->refused;
    if (c->stage == WAM_IDLE) answered(b, was == WAM_CONNECT ? A_GONE : A_SILENT);
    else if (c->stage == WAM_OPEN && plg_mono_ms() >= c->deadline) answered(b, A_SILENT);
}

static void upnp_done(int how) {
    bar_t *b = s_upnp_bar;
    char v[12];
    s_upnp_bar = NULL;
    if (!b) return;
    if (b->asking == FOR_DETECT && b->detect == D_PAGE) {
        char type[32], model[32];
        const char *page = how == UPNP_OK ? s_upnp.in : "";
        plg_json_str(page, "type", type, sizeof(type));
        plg_json_str(page, "modelName", model, sizeof(model));
        b->tv = plg_streq(type, "Samsung SmartTV") && !plg_prefix(model, "HW-");
        b->no_tv = !b->tv && (page[0] || b->user_check);
        ipc_text(model);
        if (plg_prefix(model, "HW-")) snprintf(b->model, sizeof(b->model), "%s", model);
        answered(b, A_OK);
        return;
    }
    if (b->asking == FOR_DETECT) {
        if (how == UPNP_OK) b->upnp = s_upnp.at;
        answered(b, how == UPNP_OK ? A_OK : A_GONE);
        return;
    }
    if (b->fn == F_VERSION) { /* without a page or a version in it: not asked again until it was away */
        char version[32] = "";
        if (how == UPNP_OK) plg_json_str(s_upnp.in, "firmwareVersion", version, sizeof(version));
        int has = version[0] && !plg_streq(version, "Unknown");
        learn(b, F_VERSION, has ? version : "-");
        answered(b, has ? A_OK : A_REFUSED);
        return;
    }
    if (how == UPNP_OK) {
        bar_there(b);
        int n = b->set ? 0 : upnp_num(&s_upnp, b->fn == F_VOLUME ? "CurrentVolume" : "CurrentMute");
        if (b->set) snprintf(v, sizeof(v), "%.7s", b->asked);
        else if (b->fn == F_VOLUME) snprintf(v, sizeof(v), "%d", n > 100 ? 100 : n);
        else snprintf(v, sizeof(v), "%s", n ? "on" : "off");
        if (n >= 0) learn(b, b->fn, v);
        answered(b, n >= 0 ? A_OK : A_REFUSED);
    } else {
        answered(b, how == UPNP_ERROR ? A_REFUSED : A_GONE);
    }
}

/* The request is over: its connection closes before anything else begins */
static void ask_end(bar_t *b) {
    b->asking = 0;
    wam_close(&b->cmd);
}
