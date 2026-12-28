/* IP Control of samsung-tv: the commands that use it, what each TV can do, and power. Part of
 * samsung_tv.c (it uses the remote connection and the power polls there), in a file of its own to
 * keep both readable.
 *
 * A command has a list of ways, and takes the first one this TV has: no model name or year decides.
 * What a TV refused as "no such method" is stored in caps-<host> and not tried again. */

/* ---- What a TV can do ---- */

/* The methods the plugin knows. Their names are in the caps file, so the order can change. */
enum { M_POWER, M_STATES, M_VIDEO, M_INPUT, M_PICTURE, M_SOUND, M_SPEAKER, M_EXTERNAL, M_BACKLIGHT, M_CONTRAST,
       M_BRIGHTNESS, M_SHARPNESS, M_COLOR, M_TINT, M_ART, M_VOLSTEP, M_KEY, M_VOLUME, M_MUTE, M_APP, M_COUNT };
static const char *const s_method[M_COUNT] = {
    "powerControl", "getTVStates", "getVideoStates", "inputSourceControl", "pictureModeControl", "soundModeControl",
    "speakerSelectControl", "externalSpeakerControl", "backlightControl", "contrastControl", "brightnessControl",
    "sharpnessControl", "colorControl", "tintControl", "artModeControl", "volumeUpDnControl", "remoteKeyControl",
    "directVolumeControl", "muteControl", "directAccessControl"
};
enum { CAN_READ = 1, CAN_SET = 2, CAN_NOT = 4 }; /* 0: unconfirmed */

enum { V_SET, V_MUTE, V_STEP, V_TOGGLE }; /* volume_job(): the last two read the value first */

/* The state for the Hub (state.h) */
typedef struct {
    char input[32], app[36];     /* as the TV names them. input counts only with app_known and no app */
    int app_known, external;     /* external: another speaker than the TV's own is selected */
    int volume, muted;           /* over UPnP; -1: not known */
    int ipc_volume, ipc_muted;   /* over IP Control */
    int power;                   /* over IP Control, for a TV without PowerState */
    int art;                     /* The Frame shows art */
} state_t;

typedef struct {
    char host[64];        /* empty: a free slot */
    struct in_addr ip;
    char model[32];       /* "modelName" on port 8001 */
    int port;             /* IP Control, 0: never found */
    unsigned char can[M_COUNT];
    char speaker[64];     /* the external speaker used last */
    int off;              /* IP Control is turned off in the device's settings */
    int frame;            /* The Frame: it has an Art Mode */
    int art_off;          /* the setting: Art Mode counts as off */
    int bad_token;        /* the TV rejected the token: until the next pairing (or start) */
    int lookup;           /* a host name: look its address up again before the next request */
    int check;            /* what it can do is being read: the next one of s_checks, from 1 */
    uint64_t used;
    upnp_at_t upnp;       /* the volume service, port 0: not found */
    int find;             /* look for it: a pairing */
    uint64_t upnp_rest;
    state_t st;
    int on;               /* it is being read */
    int step, vol_step;   /* where the reads are */
    int no_speaker;       /* getTVStates does not say which speaker is used */
    int mute_read;        /* its mute then, kept back until the speaker is known */
    int refused[M_COUNT];
    uint64_t ipc_at, vol_at, changed; /* the next reads; the last command that may change something */
    uint64_t input_at, read_began, vol_began; /* a read that began before input_at is too old for the input */
} tv_t;

static tv_t s_tvs[MAX_DEVS + 2];

static void state_clear(tv_t *tv) {
    memset(&tv->st, 0, sizeof(tv->st));
    tv->st.volume = tv->st.muted = tv->st.ipc_volume = tv->st.ipc_muted = -1;
    tv->mute_read = -1;
    tv->on = tv->step = tv->vol_step = 0;
}

static void caps_save(const tv_t *tv) {
    char path[200], text[1023];
    if (s_probe) return; /* the running plugin has its own */
    size_t n = (size_t)snprintf(text, sizeof(text), "model %s\nport %d\n", tv->model, tv->port);
    if (tv->frame) n += (size_t)snprintf(text + n, sizeof(text) - n, "frame 1\n");
    if (tv->speaker[0]) n += (size_t)snprintf(text + n, sizeof(text) - n, "speaker %s\n", tv->speaker);
    if (tv->upnp.port) n += (size_t)snprintf(text + n, sizeof(text) - n, "upnp %d%s\n", tv->upnp.port, tv->upnp.path);
    for (int i = 0; i < M_COUNT; i++) {
        if (tv->can[i]) n += (size_t)snprintf(text + n, sizeof(text) - n, "%s %s%s%s\n", s_method[i], tv->can[i] & CAN_READ ? "r" : "",
                                              tv->can[i] & CAN_SET ? "s" : "", tv->can[i] & CAN_NOT ? "n" : "");
    }
    path_for("caps", tv->host, path, sizeof(path));
    plg_write_file(path, text, 0644); /* only when it changed */
}

static void caps_load(tv_t *tv) {
    char path[200], text[1024], *save = NULL;
    path_for("caps", tv->host, path, sizeof(path));
    if (plg_read_file(path, text, sizeof(text)) < 0) return;
    for (char *l = strtok_r(text, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *v = strchr(l, ' ');
        if (!v) continue;
        *v++ = '\0';
        if (strcmp(l, "model") == 0) snprintf(tv->model, sizeof(tv->model), "%s", v);
        else if (strcmp(l, "port") == 0) tv->port = atoi(v);
        else if (strcmp(l, "frame") == 0) tv->frame = 1;
        else if (strcmp(l, "speaker") == 0) snprintf(tv->speaker, sizeof(tv->speaker), "%s", v);
        else if (strcmp(l, "upnp") == 0 && strchr(v, '/')) {
            tv->upnp.port = atoi(v);
            snprintf(tv->upnp.path, sizeof(tv->upnp.path), "%s", strchr(v, '/'));
        }
        for (int i = 0; i < M_COUNT; i++) {
            if (strcmp(l, s_method[i]) != 0) continue;
            tv->can[i] = strchr(v, 'n') ? CAN_NOT : (unsigned char)((strchr(v, 'r') ? CAN_READ : 0) | (strchr(v, 's') ? CAN_SET : 0));
        }
    }
}

/* The device's settings as in the Hub's list; the datagram of a command has them too */
static void tv_setting(tv_t *tv) {
    for (int i = 0; i < s_nset; i++) {
        if (!plg_streq(s_set[i].host, tv->host)) continue;
        tv->off = !s_set[i].ip_control;
        tv->art_off = s_set[i].art_off;
        if (s_set[i].port) tv->port = s_set[i].port;
    }
}

/* The model, and its number when there are several TVs */
static const char *tv_name(const char *host) {
    static char name[48];
    const char *model = "";
    int n = 0, me = 0;
    for (size_t i = 0; i < sizeof(s_tvs) / sizeof(s_tvs[0]); i++) {
        if (!s_tvs[i].host[0]) continue;
        n++;
        if (plg_streq(s_tvs[i].host, host)) me = (int)i + 1, model = s_tvs[i].model;
    }
    snprintf(name, sizeof(name), "%s", model[0] ? model : "the TV");
    if (n > 1 && me) snprintf(name + strlen(name), sizeof(name) - strlen(name), " (%d)", me);
    return name;
}

/* What is known of the TV at host. More TVs than places: the one used longest ago makes room. */
static tv_t *tv_of(const char *host) {
    tv_t *tv = &s_tvs[0];
    for (size_t i = 0; i < sizeof(s_tvs) / sizeof(s_tvs[0]); i++) {
        if (s_tvs[i].host[0] && plg_streq(s_tvs[i].host, host)) {
            s_tvs[i].used = plg_mono_ms();
            return &s_tvs[i];
        }
        if (s_tvs[i].used < tv->used) tv = &s_tvs[i];
    }
    memset(tv, 0, sizeof(*tv));
    snprintf(tv->host, sizeof(tv->host), "%s", host);
    tv->used = plg_mono_ms();
    tv->art_off = 1;
    state_clear(tv);
    caps_load(tv);
    tv_setting(tv);
    return tv;
}

static void caps_set(tv_t *tv, int m, unsigned char can) {
    if (m < 0 || (tv->can[m] | can) == tv->can[m]) return;
    tv->can[m] = can == CAN_NOT ? CAN_NOT : (unsigned char)((tv->can[m] & ~CAN_NOT) | can);
    if (can == CAN_NOT) printf("[*] " ID ": %s has no %s\n", tv_name(tv->host), s_method[m]);
    caps_save(tv);
}

/* Read once, when the TV is paired and when another model answers at its address. pictureModeControl
 * first: it shows whether a "no" of the others counts. Nothing is set: that could be seen or heard. */
static const unsigned char s_checks[] = { M_PICTURE, M_STATES, M_VIDEO, M_POWER, M_INPUT, M_SOUND, M_SPEAKER, M_EXTERNAL, M_APP };

static void check_start(tv_t *tv) {
    memset(tv->can, 0, sizeof(tv->can));
    tv->check = 1;
}

/* A text of the information page. "" when its end is not there yet: a poll ends as soon as it has the power. */
static void page_str(const char *page, const char *key, char *out, size_t sz) {
    char search[40];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(page, search);
    if (p) p = strchr(p + strlen(search), '"');
    if (p) p = strchr(p + 1, '"');
    out[0] = '\0';
    if (p) plg_json_str(page, key, out, sz);
    ipc_text(out);
}

/* The information page names the TV's model */
static void model_seen(const char *host, const char *page) {
    tv_t *tv = tv_of(host);
    char model[32], v[8];
    page_str(page, "FrameTVSupport", v, sizeof(v));
    int frame = v[0] ? strcmp(v, "true") == 0 : tv->frame, was = tv->frame;
    tv->frame = frame;
    page_str(page, "modelName", model, sizeof(model));
    if (!model[0] || strcmp(tv->model, model) == 0) {
        if (frame != was && tv->port) caps_save(tv);
        return;
    }
    int other = tv->model[0] != '\0';
    snprintf(tv->model, sizeof(tv->model), "%s", model);
    if (other) {
        if (!s_probe) printf("[*] " ID ": another TV than before: %s\n", tv_name(host));
        tv->speaker[0] = '\0';
        tv->upnp.port = 0;
        check_start(tv);
    }
    if (tv->port) caps_save(tv);
}

/* The device's settings, with each command */
static void tv_settings(const char *host, const char *buf) {
    tv_t *tv = tv_of(host);
    char v[8];
    plg_json_str(buf, "ip_control", v, sizeof(v));
    tv->off = v[0] && !plg_json_true(buf, "ip_control");
    plg_json_str(buf, "art_mode_off", v, sizeof(v));
    tv->art_off = !v[0] || plg_json_true(buf, "art_mode_off");
    int port = (int)plg_json_num(buf, "ip_control_port", 0, 1, 65535);
    if (port && port != tv->port) tv->port = port;
}

/* ---- Requests ---- */

/* Who waits for the answer */
enum { WHO_NONE, WHO_PAIR, WHO_JOB, WHO_VIEW, WHO_CHECK, WHO_STATE };
static int s_who;
static int s_sock = -1; /* the plugin's socket: replies go out of it */

static void reply(const char *id, int ok, const char *why) {
    plg_msg_t m;
    if (!id[0]) return;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(s_sock, &m, ok, ok ? "" : why);
}

/* NULL when a request can go to the TV over IP Control, else why not */
static const char *ipc_missing(tv_t *tv) {
    char token[128];
    if (tv->off) return "IP Control is turned off in the device's settings";
    if (tv->bad_token) return "The TV rejected the Hub's token: press Pair with TV";
    if (!tv->port || !ipc_token(tv->host, token, sizeof(token))) return "This needs IP Control: press Pair with TV";
    if (s_pair.host[0] && s_pair.stage == PAIR_ASK) return "IP Control is being paired";
    if (tv->ip.s_addr && ipc_resting(&s_ipc, tv->ip)) return "The TV does not answer";
    return NULL;
}

/* The TV's address in tv->ip. -1: not known */
static int tv_address(tv_t *tv) {
    lookup_t *l = name_of(tv->host);
    if (tv->lookup) lookup_doubt(l);
    tv->lookup = 0;
    lookup_ip(l); /* a command came here only after the first lookup: see take() */
    if (l->ip.s_addr) tv->ip = l->ip;
    return tv->ip.s_addr ? 0 : -1;
}

static int ipc_ask(tv_t *tv, int who, const char *method, const char *params) {
    char pin[200], token[128];
    if (tv_address(tv) != 0) return -1;
    ipc_token(tv->host, token, sizeof(token));
    ipc_path(tv->host, tv->port, pin, sizeof(pin));
    if (ipc_start(&s_ipc, tv->ip, tv->port, pin, 0, method, params, token, IPC_ANSWER_MS) != 0) return -1;
    s_who = who;
    return 0;
}

/* The end of a request, for every asker: what it says about the token, the address and the method */
static void ipc_learn(tv_t *tv, int how) {
    if (how == IPC_GONE) tv->lookup = 1; /* the name may have a new address */
    if (how == IPC_TOKEN && !tv->bad_token) {
        tv->bad_token = 1;
        printf("[-] " ID ": %s rejected the Hub's IP Control token: press Pair with TV again\n", tv_name(tv->host));
    }
}

/* ---- Commands ---- */

/* cmd: the method, its parameter and value; key: the remote key to send when the TV has no such method */
typedef struct { const char *cmd; int method; const char *name, *value, *key; } act_t;
static const act_t s_acts[] = {
    {"HDMI 1", M_INPUT, "inputSource", "HDMI1", "KEY_HDMI1"}, {"HDMI 2", M_INPUT, "inputSource", "HDMI2", "KEY_HDMI2"},
    {"HDMI 3", M_INPUT, "inputSource", "HDMI3", "KEY_HDMI3"}, {"HDMI 4", M_INPUT, "inputSource", "HDMI4", "KEY_HDMI4"},
    {"TV", M_INPUT, "inputSource", "TV", "KEY_TV"}, {"InputAV", M_INPUT, "inputSource", "AV1", NULL},
    {"InputComponent", M_INPUT, "inputSource", "COMPONENT1", NULL}, {"InputUSB", M_INPUT, "inputSource", "USB", NULL},
    {"PictureStandard", M_PICTURE, "pictureMode", "Standard", NULL}, {"PictureMovie", M_PICTURE, "pictureMode", "Movie", NULL},
    {"PictureDynamic", M_PICTURE, "pictureMode", "Dynamic", NULL}, {"PictureNatural", M_PICTURE, "pictureMode", "Natural", NULL},
    {"PictureFilmmaker", M_PICTURE, "pictureMode", "FilmmakerMode", NULL}, {"PictureEco", M_PICTURE, "pictureMode", "Eco", NULL},
    {"PictureCalDay", M_PICTURE, "pictureMode", "CAL-DAY", NULL}, {"PictureCalNight", M_PICTURE, "pictureMode", "CAL-NIGHT", NULL},
    {"SoundStandard", M_SOUND, "soundMode", "Standard", NULL}, {"SoundAmplify", M_SOUND, "soundMode", "Amplify", NULL},
    {"SoundMovie", M_SOUND, "soundMode", "Movie", NULL}, {"SoundMusic", M_SOUND, "soundMode", "Music", NULL},
    {"SpeakerTV", M_SPEAKER, "speakerSelect", "Internal", NULL},
    {"SpeakerOptical", M_SPEAKER, "speakerSelect", "AudioOut/Optical", NULL},
    {"ArtModeOn", M_ART, "artMode", "artModeOn", NULL}, {"ArtModeOff", M_ART, "artMode", "artModeOff", NULL},
    {"Reboot", M_POWER, "power", "reboot", NULL},
    {NULL, 0, NULL, NULL, NULL}
};
/* A command with the user's own value: <prefix><value> */
static const act_t s_prefixes[] = {
    {"input:", M_INPUT, "inputSource", NULL, NULL}, {"picture:", M_PICTURE, "pictureMode", NULL, NULL},
    {"sound:", M_SOUND, "soundMode", NULL, NULL}, {NULL, 0, NULL, NULL, NULL}
};
/* A command with a number ("value" of the datagram) */
static const struct { const char *cmd; int method; const char *name; int lo, hi; } s_levels[] = {
    {"Backlight", M_BACKLIGHT, "backlight", 0, 50}, {"Contrast", M_CONTRAST, "contrast", 0, 50},
    {"Brightness", M_BRIGHTNESS, "brightness", -5, 5}, {"Sharpness", M_SHARPNESS, "sharpness", 0, 20},
    {"Color", M_COLOR, "color", 0, 50}, {"Tint", M_TINT, "tint", -15, 15}, {NULL, 0, NULL, 0, 0}
};
/* Remote keys that IP Control has too, for a TV whose remote connection does not work */
static const map_t s_ipc_keys[] = {
    {"KEY_UP", "cursorUp"}, {"KEY_DOWN", "cursorDn"}, {"KEY_LEFT", "cursorLeft"}, {"KEY_RIGHT", "cursorRight"},
    {"KEY_MENU", "menu"}, {"KEY_HOME", "firstScreen"}, {"KEY_ENTER", "enter"}, {"KEY_FF", "fastforward"},
    {"KEY_REWIND", "rewind"}, {"KEY_PLAY", "play"}, {"KEY_STOP", "stop"}, {"KEY_PAUSE", "pause"}, {"KEY_RETURN", "return"},
    {"KEY_EXIT", "exit"}, {"KEY_CAPTION", "caption"}, {"KEY_RED", "red"}, {"KEY_GREEN", "green"}, {"KEY_YELLOW", "yellow"},
    {"KEY_CYAN", "blue"}, {"KEY_AMBIENT", "ambient"}, {"KEY_0", "number0"}, {"KEY_1", "number1"}, {"KEY_2", "number2"},
    {"KEY_3", "number3"}, {"KEY_4", "number4"}, {"KEY_5", "number5"}, {"KEY_6", "number6"}, {"KEY_7", "number7"},
    {"KEY_8", "number8"}, {"KEY_9", "number9"}, {NULL, NULL}
};

/* A command on its way over IP Control */
/* J_SPEAKERS reads the list of external speakers first, J_ART whether Art Mode is on, to end it */
enum { J_SET, J_SPEAKERS, J_POWER, J_ART };
typedef struct {
    char id[32];          /* for the reply */
    char host[64];
    int port;             /* of the remote connection */
    int kind, method;     /* method: M_..., -1: only its name is known */
    char name[48], params[320];
    char what[72];        /* for the reply: what the TV refused; J_SPEAKERS: the wanted device or "" */
    char key[24];         /* the second way */
    int on;               /* J_POWER */
    int own;              /* the user's own method: what the TV says to it is not learned */
} job_t;
static job_t s_jobs[8];
static int s_njobs;
static char s_checking[64]; /* the TV whose abilities are being read */
static struct { char host[64]; int method; } s_view; /* a "no" that counts only when the TV shows a normal picture */

static void power_again(const char *id, const char *host, int port, int on);
static void state_changed(const char *host, int input);
static void state_answer(int how);
static void state_step(void);
static void key_sent(const char *host, const char *key);

/* The first job is done */
static void job_drop(void) {
    if (!s_njobs) return;
    s_njobs--;
    memmove(&s_jobs[0], &s_jobs[1], (size_t)s_njobs * sizeof(s_jobs[0]));
}

static void job_end(int ok, const char *why) {
    if (!ok) printf("[-] " ID ": %s: %s\n", tv_name(s_jobs[0].host), why);
    reply(s_jobs[0].id, ok, why);
    job_drop();
}

/* IP Control did not do it: the next way, or the reason */
static void job_other_way(const char *why) {
    job_t j = s_jobs[0];
    if (j.kind == J_POWER) { /* KEY_POWER toggles: the TV is asked first whether it is still needed */
        job_drop();
        power_again(j.id, j.host, j.port, j.on);
        return;
    }
    if (j.kind == J_ART) { /* whether there is art is not known, but the TV is on */
        job_end(1, "");
        return;
    }
    if (!j.key[0]) {
        job_end(0, why);
        return;
    }
    if (send_key(j.host, j.port, "Click", j.key) == 0) {
        key_sent(j.host, j.key);
        job_end(1, "");
    } else job_end(0, remote_missing());
}

static void job_add(const job_t *j) {
    if (s_njobs == (int)(sizeof(s_jobs) / sizeof(s_jobs[0]))) {
        reply(j->id, 0, "Too many commands at once");
        return;
    }
    s_jobs[s_njobs++] = *j;
}

/* "<method> <name>=<value> ..." of the user's own. 0 when it is wrong. */
static int parse_ip(const char *s, job_t *j) {
    if (!ipc_command(s, j->name, sizeof(j->name), j->params, sizeof(j->params))) return 0;
    j->method = -1;
    j->own = 1;
    for (int i = 0; i < M_COUNT; i++) if (strcmp(s_method[i], j->name) == 0) j->method = i;
    return 1;
}

/* Commands that need IP Control (or go there first). 1 when cmd is one of them. */
static int control_command(const plg_msg_t *m, int port) {
    const char *cmd = m->command, *value = NULL;
    const act_t *a;
    job_t j;
    memset(&j, 0, sizeof(j));
    snprintf(j.id, sizeof(j.id), "%s", m->id);
    snprintf(j.host, sizeof(j.host), "%s", m->host);
    j.port = port;
    j.method = -1;
    for (a = s_acts; a->cmd && !plg_streq(a->cmd, cmd); a++) {}
    if (a->cmd) value = a->value;
    else {
        for (a = s_prefixes; a->cmd && !plg_prefix(cmd, a->cmd); a++) {}
        if (a->cmd) value = cmd + strlen(a->cmd);
    }
    if (a->cmd) {
        j.method = a->method;
        snprintf(j.what, sizeof(j.what), "%s", value);
        snprintf(j.key, sizeof(j.key), "%s", a->key ? a->key : "");
        if (!value[0] || !ipc_param(j.params, sizeof(j.params), a->name, value)) j.method = -2;
    }
    for (int i = 0; s_levels[i].cmd; i++) {
        if (!plg_streq(s_levels[i].cmd, cmd)) continue;
        j.method = m->value < s_levels[i].lo || m->value > s_levels[i].hi ? -2 : s_levels[i].method;
        snprintf(j.what, sizeof(j.what), "%s %ld", s_levels[i].cmd, m->value);
        snprintf(j.params, sizeof(j.params), "\"%s\":%ld", s_levels[i].name, m->value);
    }
    if (plg_streq(cmd, "SpeakerExternal") || plg_prefix(cmd, "speaker:")) {
        j.kind = J_SPEAKERS;
        j.method = M_EXTERNAL;
        if (plg_prefix(cmd, "speaker:")) snprintf(j.what, sizeof(j.what), "%s", cmd + 8);
    }
    int own = plg_prefix(cmd, "ip:");
    if (own && !parse_ip(cmd + 3, &j)) j.method = -2;
    if (own && plg_streq(j.name, "createAccessToken")) {
        if (plg_once(m)) reply(j.id, 0, "Use Pair with TV instead");
        return 1;
    }
    if (own && !j.what[0]) snprintf(j.what, sizeof(j.what), "%s", j.name);
    if (j.method == -1 && !own) return 0;
    if (!plg_once(m)) return 1;
    if (j.method == -2) {
        reply(j.id, 0, "This command has a wrong value");
        return 1;
    }
    if (!own) snprintf(j.name, sizeof(j.name), "%s", s_method[j.method]);
    release_held();
    job_add(&j);
    return 1;
}

#define ART_OFF "\"artMode\":\"artModeOff\""

/* PowerOn on a Frame that is on: Art Mode ends */
static int art_ends(tv_t *tv) {
    return tv->frame && tv->art_off && !ipc_missing(tv) && tv->can[M_ART] != CAN_NOT;
}

static void art_end(const char *id, const char *host, int kind);

/* The external speakers of the TV: "deviceName" and "deviceId" in one object each */
static void job_speaker(tv_t *tv) {
    job_t *j = &s_jobs[0];
    char names[100] = "", name[64], id[64], first[64] = "", first_id[64] = "", esc[140], esc_id[140];
    int count = 0;
    const char *want = j->what[0] ? j->what : tv->speaker;
    for (const char *p = strchr(ipc_body(&s_ipc) + 1, '{'); p; p = strchr(p + 1, '{')) {
        char one[300];
        snprintf(one, sizeof(one), "%.*s", (int)(strcspn(p + 1, "{}") + 1), p);
        plg_json_str(one, "deviceName", name, sizeof(name));
        plg_json_str(one, "deviceId", id, sizeof(id));
        if (!name[0]) continue;
        if (!count++ || plg_streq(name, want)) {
            snprintf(first, sizeof(first), "%s", name);
            snprintf(first_id, sizeof(first_id), "%s", id);
        }
        size_t n = strlen(names);
        snprintf(names + n, sizeof(names) - n, "%s%s", n ? ", " : "", name);
    }
    int found = want[0] && plg_streq(first, want);
    if (!count) {
        job_end(0, "The TV lists no external speaker: is it on?");
    } else if (j->what[0] ? !found : !found && count > 1) {
        char why[160];
        snprintf(why, sizeof(why), j->what[0] ? "The TV does not list this speaker, only: %s" : "Several speakers, use speaker:<name>: %s", names);
        job_end(0, why);
    } else {
        plg_json_escape(first, esc, sizeof(esc));
        plg_json_escape(first_id, esc_id, sizeof(esc_id));
        snprintf(j->params, sizeof(j->params), "\"deviceName\":\"%s\",\"deviceId\":\"%s\"", esc, esc_id);
        snprintf(j->what, sizeof(j->what), "%s", first);
        j->kind = J_SET;
        if (strcmp(tv->speaker, first) != 0) {
            snprintf(tv->speaker, sizeof(tv->speaker), "%s", first);
            ipc_text(tv->speaker);
            caps_save(tv);
        }
    }
}

/* The answer to the first job */
static void job_answer(int how) {
    job_t *j = &s_jobs[0];
    tv_t *tv = tv_of(j->host);
    char why[160], done[8];
    ipc_learn(tv, how);
    ipc_str(&s_ipc, "success", done, sizeof(done));
    if (how == IPC_OK && strcmp(done, "false") != 0) {
        if (!j->own) caps_set(tv, j->method, j->kind == J_SPEAKERS || !j->params[0] ? CAN_READ : CAN_SET);
        if (j->kind == J_SPEAKERS) {
            job_speaker(tv);
            return;
        }
        if (j->kind == J_ART) {
            ipc_str(&s_ipc, "artMode", why, sizeof(why));
            if (plg_streq(why, "artModeOn")) {
                j->kind = J_SET;
                snprintf(j->params, sizeof(j->params), ART_OFF);
                return;
            }
        }
        if (j->params[0]) state_changed(j->host, j->method == M_INPUT || j->method == M_APP || j->method == M_ART);
        int art = j->kind == J_POWER && j->on && art_ends(tv); /* it may wake up with its art */
        char host[64];
        snprintf(host, sizeof(host), "%s", j->host);
        job_end(1, "");
        if (art) art_end("", host, J_SET);
        return;
    }
    if (j->kind == J_ART) {
        job_other_way("");
        return;
    }
    if (how == IPC_GONE) {
        job_other_way("The TV does not answer");
        return;
    }
    if (how == IPC_TOKEN) {
        job_other_way("The TV rejected the Hub's token: press Pair with TV");
        return;
    }
    if (s_ipc.code == IPC_E_NO_METHOD || s_ipc.code == IPC_E_NOT_SUPPORTED) {
        /* many functions are missing for the moment while Ambient Mode or art is on the screen */
        if (j->method >= 0 && j->method != M_PICTURE && !j->own) {
            snprintf(s_view.host, sizeof(s_view.host), "%s", j->host);
            s_view.method = j->method;
        }
        job_other_way("This TV does not have this function (or not in Ambient Mode or Art Mode)");
        return;
    }
    if (s_ipc.code == IPC_E_PARAMS) printf("[-] " ID ": %s takes other parameters for %s\n", tv_name(j->host), j->name);
    snprintf(why, sizeof(why), "The TV refused %.60s now", j->what[0] ? j->what : j->name);
    job_end(0, why);
}

/* The end of Art Mode for a PowerOn. id: who waits for the reply, "": nobody */
static void art_end(const char *id, const char *host, int kind) {
    job_t j;
    memset(&j, 0, sizeof(j));
    snprintf(j.id, sizeof(j.id), "%s", id);
    snprintf(j.host, sizeof(j.host), "%s", host);
    snprintf(j.name, sizeof(j.name), "%s", s_method[M_ART]);
    snprintf(j.params, sizeof(j.params), "%s", kind == J_ART ? "" : ART_OFF);
    snprintf(j.what, sizeof(j.what), "to end Art Mode");
    j.kind = kind;
    j.method = M_ART;
    job_add(&j);
}

/* An answer to "is there a normal picture": pictureModeControl is one of the functions that go in
 * Ambient Mode. Only an answer with a mode proves the picture, so on a TV without it no "no" is
 * stored, and each command takes the 50 ms to ask again. */
static void view_answer(int how) {
    char mode[32];
    tv_t *tv = tv_of(s_view.host);
    ipc_learn(tv, how);
    ipc_str(&s_ipc, "pictureMode", mode, sizeof(mode));
    if (how == IPC_OK && mode[0] && !plg_streq(mode, "Ambient")) caps_set(tv, s_view.method, CAN_NOT);
    s_view.host[0] = '\0';
}

/* An answer to one of s_checks */
static void check_answer(int how) {
    tv_t *tv = tv_of(s_checking);
    if (!tv->check) return;
    int m = s_checks[tv->check - 1];
    char mode[32];
    ipc_learn(tv, how);
    ipc_str(&s_ipc, "pictureMode", mode, sizeof(mode));
    if (how == IPC_OK && !(m == M_PICTURE && plg_streq(mode, "Ambient"))) tv->can[m] = CAN_READ;
    else if (how == IPC_ERROR && (s_ipc.code == IPC_E_NO_METHOD || s_ipc.code == IPC_E_NOT_SUPPORTED) &&
             (tv->can[M_PICTURE] & CAN_READ)) tv->can[m] = CAN_NOT;
    if (how == IPC_GONE || how == IPC_TOKEN || tv->check == (int)sizeof(s_checks)) {
        tv->check = 0;
        caps_save(tv);
    } else {
        tv->check++;
    }
}

/* A request ended */
static void pair_ipc(int how);
static void control_answer(int how) {
    int who = s_who;
    s_who = WHO_NONE;
    if (who == WHO_PAIR) pair_ipc(how);
    else if (who == WHO_JOB) job_answer(how);
    else if (who == WHO_VIEW) view_answer(how);
    else if (who == WHO_CHECK) check_answer(how);
    else if (who == WHO_STATE) state_answer(how);
}

/* The next requests. Commands first, and nothing else while a key is held. */
static void upnp_next(void);
static void volume_job(const char *id, const char *host, int port, int kind, int value);
static void control_step(void) {
    upnp_next(); /* may leave a command to IP Control */
    /* a command that cannot go over IP Control does not wait for a request that runs, such as the TV's question */
    while (s_njobs && !(ipc_busy(&s_ipc) && s_who == WHO_JOB)) {
        job_t *j = &s_jobs[0];
        tv_t *tv = tv_of(j->host);
        const char *why = ipc_missing(tv);
        if (!why && j->method >= 0 && !j->own && tv->can[j->method] == CAN_NOT) why = "This TV does not have this function";
        if (!why && j->method == M_ART && tv->model[0] && !tv->frame) why = "Only The Frame has an Art Mode";
        if (why) job_other_way(why);
        else if (ipc_busy(&s_ipc)) break;
        else if (ipc_ask(tv, WHO_JOB, j->name, j->kind == J_SPEAKERS ? "" : j->params) != 0) job_other_way("The TV does not answer");
    }
    if (s_view.host[0] && !ipc_busy(&s_ipc)) {
        tv_t *tv = tv_of(s_view.host);
        if (ipc_missing(tv) || ipc_ask(tv, WHO_VIEW, s_method[M_PICTURE], "") != 0) s_view.host[0] = '\0';
    }
    for (size_t i = 0; i < sizeof(s_tvs) / sizeof(s_tvs[0]) && !ipc_busy(&s_ipc) && !s_held.key[0]; i++) {
        tv_t *tv = &s_tvs[i];
        if (!tv->check) continue;
        snprintf(s_checking, sizeof(s_checking), "%s", tv->host);
        if (ipc_missing(tv) || ipc_ask(tv, WHO_CHECK, s_method[s_checks[tv->check - 1]], "") != 0) tv->check = 0;
    }
    state_step();
}

/* The remote connection did not take a key: IP Control has some of them, UPnP volume and mute */
static void key_other_way(const plg_msg_t *m, int port, const char *key) {
    const char *why = remote_missing(), *name = lookup(s_ipc_keys, key);
    int step = plg_streq(key, "KEY_VOLUP") ? 1 : plg_streq(key, "KEY_VOLDOWN") ? -1 : 0;
    tv_t *tv = tv_of(m->host);
    printf("[-] " ID ": %s not sent to %s\n", key, tv_name(m->host));
    if ((step || plg_streq(key, "KEY_MUTE")) && (ipc_missing(tv) || !step || tv->can[M_VOLSTEP] == CAN_NOT)) {
        volume_job(plg_once(m) ? m->id : "", m->host, port, step ? V_STEP : V_TOGGLE, step);
        return;
    }
    if ((!name && !step) || ipc_missing(tv)) {
        if (plg_once(m)) plg_reply(s_sock, m, 0, why);
        return;
    }
    job_t j;
    memset(&j, 0, sizeof(j));
    snprintf(j.id, sizeof(j.id), "%s", m->id);
    snprintf(j.host, sizeof(j.host), "%s", m->host);
    j.port = port;
    j.method = step ? M_VOLSTEP : M_KEY;
    snprintf(j.name, sizeof(j.name), "%s", s_method[j.method]);
    snprintf(j.what, sizeof(j.what), "%.60s", m->command);
    snprintf(j.params, sizeof(j.params), step ? "\"control\":\"%s\"" : "\"remoteKey\":\"%s\"",
             step > 0 ? "volumeUp" : step ? "volumeDn" : name);
    job_add(&j);
}

/* ---- Power ---- */

#define WAKE_AGAIN_MS 5000   /* a TV that was just switched off ignores the first packets */
#ifndef WAKE_FOR_MS
#define WAKE_FOR_MS 45000
#endif

/* PowerOn and PowerOff begin with a poll of PowerState (watch_t), and go on in power_decide() */
static void power_command(const plg_msg_t *m, int port, const char *mac, int on) {
    watch_t *t = watch_take(m->host);
    if (!t) {
        reply(m->id, 0, "Too many TVs at once");
        return;
    }
    if (t->cmd) reply(t->cmd_id, 0, "Another power command came");
    t->cmd = on ? PW_ON : PW_OFF;
    t->cmd_key = 0;
    t->cmd_port = port;
    t->wake_until = 0;
    snprintf(t->cmd_id, sizeof(t->cmd_id), "%s", m->id);
    snprintf(t->mac, sizeof(t->mac), "%s", mac);
    look_now(t, t->cmd);
}

/* IP Control did not do it: ask the TV once more, then with the power key */
static void power_again(const char *id, const char *host, int port, int on) {
    watch_t *t = watch_take(host);
    if (!t || t->cmd) {
        reply(id, 0, "Another power command came");
        return;
    }
    t->cmd = on ? PW_ON : PW_OFF;
    t->cmd_key = 1;
    t->cmd_port = port;
    snprintf(t->cmd_id, sizeof(t->cmd_id), "%s", id);
    look_now(t, t->cmd);
}

static void power_reply(watch_t *t, int ok, const char *why) {
    if (!ok) printf("[-] " ID ": %s: %s\n", tv_name(t->host), why);
    reply(t->cmd_id, ok, why);
    t->cmd = PW_UNKNOWN;
    t->cmd_id[0] = '\0';
}

/* Over IP Control when the TV has it. 1 when it went out. */
static int power_ipc(watch_t *t, int on) {
    tv_t *tv = tv_of(t->host);
    job_t j;
    if (t->cmd_key || ipc_missing(tv) || tv->can[M_POWER] == CAN_NOT) return 0;
    memset(&j, 0, sizeof(j));
    snprintf(j.id, sizeof(j.id), "%s", t->cmd_id);
    snprintf(j.host, sizeof(j.host), "%s", t->host);
    snprintf(j.name, sizeof(j.name), "%s", s_method[M_POWER]);
    snprintf(j.params, sizeof(j.params), "\"power\":\"%s\"", on ? "powerOn" : "powerOff");
    snprintf(j.what, sizeof(j.what), "%s", on ? "PowerOn" : "PowerOff");
    j.kind = J_POWER;
    j.method = M_POWER;
    j.on = on;
    j.port = t->cmd_port;
    job_add(&j);
    t->cmd = PW_UNKNOWN; /* the reply comes with the job */
    return 1;
}

/* gone: the TV did not answer the poll. When it does not take the key either, it is off. */
static void power_key(watch_t *t, int on, int gone) {
    int ok = send_key(t->host, t->cmd_port, "Click", "KEY_POWER") == 0;
    power_reply(t, ok || gone, remote_missing());
    if (ok) look_now(t, on ? PW_ON : PW_OFF);
}

/* The poll that began a power command, or one while the TV is being woken, ended. 1: the command
 * goes on with another poll. */
static void power_decide(watch_t *t, int how) {
    if (t->cmd == PW_OFF) {
        if (how == A_STANDBY && tv_of(t->host)->frame && power_ipc(t, 0)) look_now(t, PW_OFF); /* some say so with art on the screen */
        else if (how == A_STANDBY) power_reply(t, 1, "");
        else if (how == A_NOT_ASKED) power_reply(t, 0, "The Hub does not reach the TV");
        else if (how != A_SILENT && power_ipc(t, 0)) look_now(t, PW_OFF);
        else power_key(t, 0, how == A_SILENT); /* it toggles, so never in standby */
        return;
    }
    if (how == A_ON && art_ends(tv_of(t->host))) {
        art_end(t->cmd_id, t->host, J_ART);
        t->cmd = PW_UNKNOWN; /* the reply comes with the job */
    } else if (how == A_ON) {
        power_reply(t, 1, "");
    } else if (how == A_STANDBY || (how == A_NO_STATE && !t->cmd_key && !ipc_missing(tv_of(t->host)))) {
        if (power_ipc(t, 1)) look_now(t, PW_ON);
        else power_key(t, 1, 0); /* in standby the TV answers, and its power key wakes it */
    } else {
        /* No answer: asleep, or an older model that does not say. An open connection says nothing
         * here: a TV that goes to sleep does not close it. The wake packet goes out at once (a TV that
         * is on ignores it) and then again until the TV answers. */
        if (plg_streq(s_tv.host, t->host)) tv_close();
        char ip[16];
        int sent = wol_wake_at(s_data, t->host, addr_of(t->host, ip), t->mac) == 0;
        power_reply(t, sent || how == A_NO_STATE, "The TV is off and its MAC address is not known: enter it, or turn the TV on once "
                    "while the plugin runs");
        if (sent && how != A_NO_STATE) {
            t->wake_until = plg_mono_ms() + WAKE_FOR_MS;
            t->wake_next = plg_mono_ms() + WAKE_AGAIN_MS;
        }
    }
}

/* A poll of a TV that is being woken ended */
static void wake_poll(watch_t *t, int how) {
    if (how == A_SILENT || how == A_NOT_ASKED) return;
    t->wake_until = 0; /* it is there */
    if (how != A_STANDBY) return;
    t->cmd = PW_ON;    /* the network is up, the screen is not */
    t->cmd_key = 0;
    look_now(t, PW_ON);
}

static void wake_step(watch_t *t, uint64_t now) {
    if (!t->wake_until) return;
    if (now >= t->wake_until) {
        t->wake_until = 0;
        printf("[-] " ID ": %s did not wake up within %d s\n", tv_name(t->host), WAKE_FOR_MS / 1000);
    } else if (now >= t->wake_next) {
        char ip[16];
        wol_wake_at(s_data, t->host, addr_of(t->host, ip), t->mac);
        t->wake_next = now + WAKE_AGAIN_MS;
    }
}
