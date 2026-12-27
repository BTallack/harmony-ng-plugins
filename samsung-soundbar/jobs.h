/* The commands of samsung-soundbar. Part of samsung_soundbar.c, after bar.h.
 *
 * Each command becomes a job of its soundbar, one at a time. A job is done when the soundbar confirmed
 * the new value, or when the value read back is the new one. */

typedef struct { const char *cmd; int kind, fn; const char *wam, *ipc; const char *what; int delta; } act_t;
static const act_t s_acts[] = {
    /* the sound of the TV over eARC or ARC: soundbars with WAM call that input "optical" */
    {"InputTV", K_SET, F_INPUT, "optical|arc", "E_ARC|ARC", "the TV input", 0},
    {"InputHDMI1", K_SET, F_INPUT, "hdmi1", "HDMI_IN1", "HDMI 1", 0}, {"InputHDMI2", K_SET, F_INPUT, "hdmi2", "HDMI_IN2", "HDMI 2", 0},
    {"InputBluetooth", K_SET, F_INPUT, "bt", "BT", "Bluetooth", 0}, {"InputOptical", K_SET, F_INPUT, "optical", "D_IN", "the optical input", 0},
    {"InputWiFi", K_SET, F_INPUT, "wifi", "WIFI_IDLE", "Wi-Fi", 0}, {"InputAux", K_SET, F_INPUT, "aux", "", "AUX", 0},
    {"InputCoaxial", K_SET, F_INPUT, "coaxial", "", "the coaxial input", 0}, {"InputUSB", K_SET, F_INPUT, "usb", "", "USB", 0},
    {"InputTVSpeakers", K_TVSPEAKERS, F_INPUT, "avsource", "", "the TV speakers", 0},
    {"SoundStandard", K_SET, F_SOUND, "standard", "STANDARD", "", 0}, {"SoundSurround", K_SET, F_SOUND, "surround", "SURROUND", "", 0},
    {"SoundGame", K_SET, F_SOUND, "game", "GAME", "", 0}, {"SoundAdaptive", K_SET, F_SOUND, "adaptive sound", "ADAPTIVE", "", 0},
    {"SoundMovie", K_SET, F_SOUND, "movie", "MOVIE", "", 0}, {"SoundMusic", K_SET, F_SOUND, "music", "MUSIC", "", 0},
    {"SoundClearVoice", K_SET, F_SOUND, "clear voice", "CLEARVOICE", "", 0}, {"SoundDTSVirtualX", K_SET, F_SOUND, "dts virtual:x", "DTS_VIRTUAL_X", "", 0},
    {"PowerOn", K_POWER, F_POWER, "1", "", "", 0}, {"PowerOff", K_POWER, F_POWER, "0", "", "", 0}, {"PowerToggle", K_POWER, F_POWER, "", "", "", 0},
    {"MuteOn", K_SET, F_MUTE, "on", "", "to mute", 0}, {"MuteOff", K_SET, F_MUTE, "off", "", "to unmute", 0},
    {"MuteToggle", K_MUTE, F_MUTE, "", "", "", 0}, {"VolumeMute", K_MUTE, F_MUTE, "", "", "", 0}, {"Mute", K_MUTE, F_MUTE, "", "", "", 0},
    {"EQNone", K_EQ, F_EQ, "NONE", "", "", 0}, {"EQPop", K_EQ, F_EQ, "POP", "", "", 0}, {"EQJazz", K_EQ, F_EQ, "JAZZ", "", "", 0},
    {"EQClassic", K_EQ, F_EQ, "CLASSIC", "", "", 0}, {"EQCustom", K_EQ, F_EQ, "CUSTOM", "", "", 0},
    {"WooferUp", K_STEP, F_WOOFER, "", "", "woofer", 1}, {"WooferDown", K_STEP, F_WOOFER, "", "", "woofer", -1},
    {"BassUp", K_STEP, F_BASS, "", "", "bass", 1}, {"BassDown", K_STEP, F_BASS, "", "", "bass", -1},
    {"TrebleUp", K_STEP, F_TREBLE, "", "", "treble", 1}, {"TrebleDown", K_STEP, F_TREBLE, "", "", "treble", -1},
    {"RearUp", K_STEP, F_REAR, "", "", "rear level", 1}, {"RearDown", K_STEP, F_REAR, "", "", "rear level", -1},
    {"VoiceFeedbackOn", K_SET, F_VOICE, "on", "", "voice feedback", 0}, {"VoiceFeedbackOff", K_SET, F_VOICE, "off", "", "voice feedback", 0},
    {NULL, 0, 0, NULL, NULL, NULL, 0}
};

/* Never sent, whatever the user writes: resets, network, region, update server and service mode, a
 * method that can hang the soundbar, and two that give away or disturb its Wi-Fi */
static const char s_never[] = "FactoryReset|SetAp|SetApManual|SetIpInfo|SetBuyer|SetSwuServerType|SetSwuTestServer|SetManualSpeakerUpgrade|"
    "SetDebugMode|SetUartOnOff|SetBtDut|SetShopMode|SetUrlPlayback|GetApPasswordInfo|GetApList";

static int s_sock = -1; /* the plugin's socket: replies go out of it */
static void key_done(int status);

static void reply(const char *id, int ok, const char *why) {
    plg_msg_t m;
    if (!id[0]) return;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(s_sock, &m, ok, ok ? "" : why);
}

/* ---- Inputs and their names ---- */

/* The letters and digits of a name without "Input" before it, for a user's own names ("HDMI 1") */
static void input_word(const char *name, char *out, size_t sz) {
    size_t n = 0;
    if (plg_prefix(name, "Input")) name += 5;
    for (; *name && n + 1 < sz; name++) if (isalnum((unsigned char)*name)) out[n++] = *name;
    out[n] = '\0';
}

/* The input command that a command or a name on the Hub means, NULL: none */
static const act_t *input_act(const char *cmd) {
    static const char *const alias[][2] = {{"ARC", "TV"}, {"eARC", "TV"}, {"TVARC", "TV"}, {"DIN", "Optical"}, {"BT", "Bluetooth"}, {"HDMI", "HDMI1"}};
    char want[24], have[24];
    input_word(cmd, want, sizeof(want));
    for (size_t i = 0; i < sizeof(alias) / sizeof(alias[0]); i++) if (plg_streq(alias[i][0], want)) snprintf(want, sizeof(want), "%s", alias[i][1]);
    for (const act_t *a = s_acts; a->cmd; a++) {
        if (a->fn != F_INPUT) continue;
        input_word(a->cmd, have, sizeof(have));
        if (plg_streq(want, have)) return a;
    }
    return NULL;
}

/* For the Hub's list of inputs (hub_devices.h) */
static int input_command(const char *cmd) {
    return plg_prefix(cmd, "input:") || (plg_prefix(cmd, "Input") && input_act(cmd));
}

/* The sound comes from the speakers of the TV */
static int on_tv_speakers(const bar_t *b) {
    return b->cur[F_SPEAKER][0] && !plg_streq(b->cur[F_SPEAKER], "normal");
}

/* The input the soundbar is on is the one this command selects */
static int input_is(const bar_t *b, const char *cmd, int tv_speakers) {
    const char *now = b->cur[F_INPUT];
    const act_t *a = input_act(cmd);
    if ((a && a->kind == K_TVSPEAKERS) || plg_streq(cmd, "input:avsource")) return tv_speakers;
    if (tv_speakers || !now[0]) return 0;
    if (plg_prefix(cmd, "input:")) return same_input(cmd + 6, now);
    if (!a) return 0;
    if (strcmp(a->cmd, "InputTV") == 0) return b->tv_in[0] ? plg_streq(now, b->tv_in) || in_list("earc|E_ARC|ARC", now) : in_list("arc|earc|optical|E_ARC", now);
    return in_list(a->wam, now) || in_list(a->ipc, now);
}

/* ---- Jobs ---- */

static void job_drop(bar_t *b) {
    if (!b->njobs) return;
    b->njobs--;
    memmove(&b->jobs[0], &b->jobs[1], (size_t)b->njobs * sizeof(b->jobs[0]));
}

static void job_end(bar_t *b, int ok, const char *why) {
    job_t *j = &b->jobs[0];
    if (!ok) printf("[-] " ID ": %s: %s\n", bar_name(b), why);
    reply(j->id, ok, why);
    if (j->fn >= 0 && BIT(j->fn) & READ_STATE) {
        s_dirty = 1; /* a step that waits for the state needs a report after its command */
        if (!b->wam) b->read_at = plg_mono_ms() + READ_SOON_MS;
    }
    if (j->kind == K_VOLUME) {
        b->vol_want = -1;
        b->vol_delta = 0;
    }
    b->job_at = 0;
    job_drop(b);
}

static job_t *job_add(bar_t *b, const char *id, int kind, int fn, const char *val, const char *what) {
    if (fn == F_INPUT) b->hold = 0; /* the last one counts */
    if (b->njobs == (int)(sizeof(b->jobs) / sizeof(b->jobs[0]))) {
        reply(id, 0, "Too many commands at once");
        return NULL;
    }
    job_t *j = &b->jobs[b->njobs++];
    memset(j, 0, sizeof(*j));
    snprintf(j->id, sizeof(j->id), "%s", id);
    snprintf(j->val, sizeof(j->val), "%s", val);
    snprintf(j->what, sizeof(j->what), "%s", what);
    j->kind = kind;
    j->fn = fn;
    j->since = plg_mono_ms();
    if (b->njobs == 1 || b->jobs[0].kind == K_SOUND) b->job_at = 0; /* that one lets others go first */
    return j;
}

#define IPC_HINT "Turn on IP control in the SmartThings app: soundbar, Settings, IP control"

/* Why there is no way for this function */
static const char *no_way(const bar_t *b, int fn) {
    if (b->tv) return "This is a TV. Use the Samsung Smart TV plugin";
    if (b->away || (!b->wam && !b->ipc && !b->upnp.port)) return b->ipc_off ? IPC_HINT : "The soundbar does not answer";
    if (!b->wam && !b->ipc) return b->ipc_off ? IPC_HINT : "Only volume and mute work over the network on this soundbar";
    return "This soundbar does not have this function";
}

/* Why a request got no answer. r: A_GONE or A_TOKEN */
static const char *no_answer(const bar_t *b, int r) {
    if (r == A_TOKEN) return b->ipc_off ? IPC_HINT : "The soundbar does not let the Hub in now, maybe because of another app. Try again later";
    if (b->other_key) return "The soundbar has another key than before: press Find and check to trust it";
    return "The soundbar does not answer";
}

/* Another way may do it: from the beginning with the next one */
static void job_next_way(bar_t *b, const char *why) {
    job_t *j = &b->jobs[0];
    j->way++;
    j->phase = j->alt = j->tries = 0;
    if (way_of(b, j->fn, 1, j->way) < 0) job_end(b, 0, why);
}

/* The values to try over way w */
static const char *job_values(const job_t *j, int w) {
    return w == W_IPC && (j->fn == F_INPUT || j->fn == F_SOUND) ? j->ipv : j->val;
}

/* An input as it is in b->no: both ways have a "BT" */
static void no_name(int w, const char *value, char *out, size_t sz) {
    snprintf(out, sz, "%s%.40s", w == W_IPC ? "ip:" : "", value);
}

static int job_sound(bar_t *b);

/* The value of the job was refused, or did nothing */
static void job_value_no(bar_t *b, const char *value) {
    job_t *j = &b->jobs[0];
    char why[100], name[48];
    if (j->fn == F_INPUT) {
        size_t n = strlen(b->no);
        no_name(b->way, value, name, sizeof(name));
        /* stored when it said so, when its own list has no such input, else when it did nothing twice. Never
         * when its list has it, or when it was just switched on. */
        if (just_on(b)) j->early = 1;
        int wam = b->way == W_WAM, maybe = j->early || (wam && in_list(b->has, value));
        int certain = !maybe && ((b->sure && strcmp(b->cur[F_POWER], "1") == 0) || (wam && in_list(b->hasnt, value)));
        if (!certain && !maybe) {
            certain = strcmp(b->missed_in, name) == 0;
            snprintf(b->missed_in, sizeof(b->missed_in), "%s", certain ? "" : name);
        }
        if (!certain) j->unsure = 1;
        if (certain && !in_list(b->no, name) && n + strlen(name) + 2 < sizeof(b->no) && strcmp(b->cur[F_POWER], "0") != 0) {
            snprintf(b->no + n, sizeof(b->no) - n, "%s%s", n ? "|" : "", name);
            caps_save(b);
        }
        j->alt++; /* the next value, from the start */
        j->phase = 0;
        return;
    }
    if (j->fn == F_SOUND && b->way == W_WAM && job_sound(b)) return;
    snprintf(why, sizeof(why), "The soundbar refused %s", j->what[0] ? j->what : value);
    if (j->fn == F_SOUND) snprintf(why, sizeof(why), "This soundbar does not have this sound mode");
    job_next_way(b, why);
}

/* Volume and mute without a method to set them, only with the keys of the remote */
static int by_key(const bar_t *b, int f) {
    return b->ipc && !b->wam && !b->no_keys && b->can[W_IPC][f] & CAN_NOT_SET;
}

/* K_SET: sets the value, and reads it back when the answer does not show it */
static int run_set(bar_t *b, job_t *j) {
    char v[48], name[48];
    int w = way_of(b, j->fn, 1, j->way);
    if (j->fn == F_MUTE && by_key(b, F_MUTE)) {
        j->kind = K_MUTE_KEY;
        j->phase = 0;
        return 1;
    }
    if (w < 0) {
        if (j->fn != F_SOUND || !job_sound(b)) job_end(b, 0, no_way(b, j->fn));
        return 1;
    }
    /* on this input already: a HW-Q900T does not answer then, so look first, once. Sent anyway on the TV
     * speakers, while it is off, or was just switched on: the command may change that. */
    if (!j->phase && !j->tries && j->fn == F_INPUT && w == W_WAM && b->ev.stage == WAM_OPEN && !on_tv_speakers(b)
        && strcmp(b->cur[F_POWER], "1") == 0 && plg_mono_ms() >= b->on_at + JUST_ON_MS
        && list_item(j->val, j->alt, v, sizeof(v)) && value_is(b, F_INPUT, v)) {
        j->tries = 1;
        j->phase = 2;
    }
    if (j->phase) return ask(b, FOR_JOB, w, j->fn, NULL);
    while (list_item(job_values(j, w), j->alt, v, sizeof(v))) {
        no_name(w, v, name, sizeof(name));
        if (j->fn != F_INPUT || !in_list(b->no, name)) return ask(b, FOR_JOB, w, j->fn, v);
        j->alt++;
    }
    if (j->early && just_on(b)) { /* it was not listening yet: all of them again */
        j->alt = 0;
        b->job_at = plg_mono_ms() + 300;
        return 1;
    }
    job_next_way(b, j->fn == F_INPUT ? j->unsure ? "The soundbar did not switch the input" : "This soundbar does not have this input" : no_way(b, j->fn));
    return 1;
}

static void set_answer(bar_t *b, job_t *j, int r) {
    char v[48];
    int tv = j->fn == F_INPUT && strcmp(j->what, "the TV input") == 0;
    uint64_t now = plg_mono_ms();
    if (!list_item(job_values(j, b->way), j->alt, v, sizeof(v))) v[0] = '\0';
    if (j->phase == 2 && r != A_GONE) { /* the look before the command */
        if (r == A_SILENT && j->tries++ < 2) return; /* it got lost: once more, the command would take 3 s */
        j->phase = 0;
        if (r != A_OK || !value_is(b, F_INPUT, v)) return;
        b->missed_in[0] = '\0';
        job_end(b, 1, "");
        return;
    }
    if (r == A_GONE && j->phase && j->fn == F_POWER && strcmp(v, "0") == 0) {
        job_end(b, 1, ""); /* it closed its port: off */
        return;
    }
    if (r == A_GONE || r == A_TOKEN) {
        job_next_way(b, no_answer(b, r));
        return;
    }
    if (!j->phase && r == A_NONE) {
        caps_set(b, b->way, j->fn, CAN_NOT_SET);
        if (j->fn == F_MUTE && by_key(b, F_MUTE)) return;
        j->way--; /* the ways moved up by one */
        job_next_way(b, no_way(b, j->fn));
        return;
    }
    if (!j->phase && r == A_REFUSED) {
        job_value_no(b, v);
        return;
    }
    if (r == A_OK && (value_is(b, j->fn, v) || (tv && in_list("arc|optical|earc|E_ARC", b->cur[F_INPUT])))) {
        caps_set(b, b->way, j->fn, CAN_SET);
        if (tv && b->way == W_WAM && strcmp(b->tv_in, b->cur[F_INPUT]) != 0) {
            snprintf(b->tv_in, sizeof(b->tv_in), "%.15s", b->cur[F_INPUT]);
            caps_save(b);
        }
        if (b->missed_fn == j->fn + 1) b->missed_fn = 0;
        if (j->fn == F_INPUT) b->missed_in[0] = '\0';
        job_end(b, 1, "");
        return;
    }
    if (!j->phase) { /* no confirmation: look what it is now. IP Control never confirms, and needs a moment */
        j->phase = 1;
        if (b->way != W_IPC) return;
        b->job_at = now + 200;
        j->until = now + (j->fn == F_POWER ? 3500 : 2000);
        return;
    }
    if (b->way == W_IPC && now < j->until) {
        b->job_at = now + 400;
        return;
    }
    if (r != A_OK && (j->fn != F_INPUT || !just_on(b))) {
        job_next_way(b, "The soundbar did not confirm the command");
        return;
    }
    /* it did nothing. Twice with different values: the function can only be read. Not so for a sound mode, which
     * the TV can hold: see sound_answer(). */
    if (b->way == W_WAM && j->fn != F_INPUT) {
        if (just_on(b)) b->missed_fn = 0;
        else if (j->fn != F_SOUND && b->missed_fn == j->fn + 1 && !plg_streq(b->missed, v)) {
            caps_set(b, W_WAM, j->fn, CAN_NOT_SET);
            j->way--;
        }
        if (!just_on(b)) b->missed_fn = j->fn + 1;
        snprintf(b->missed, sizeof(b->missed), "%.31s", v);
    }
    job_value_no(b, v);
}

/* K_MUTE_KEY: MUTE only toggles, so it is pressed when the soundbar says that it has to */
static void mute_key_answer(bar_t *b, job_t *j, int r) {
    int is = plg_streq(b->cur[F_MUTE], j->val);
    if (r == A_NONE && j->phase == 1) {
        b->no_keys = 1;
        j->kind = K_SET; /* over UPnP, if it has that */
        j->phase = 0;
    } else if (r != A_OK) {
        job_end(b, 0, r == A_GONE || r == A_TOKEN ? no_answer(b, r) : "The soundbar refused it");
    } else if (j->phase != 1 && is) {
        job_end(b, 1, "");
    } else if (j->phase == 2 && j->tries++ >= 4) {
        job_end(b, 0, "The soundbar did not confirm the command");
    } else if (j->phase == 2) {
        b->job_at = plg_mono_ms() + 300;
    } else {
        j->phase++;
        if (j->phase == 2) b->job_at = plg_mono_ms() + 150;
    }
}

/* K_STEP: a level one up or down. Its limits are not known: when it does not change, it is there. */
static int run_step(bar_t *b, job_t *j) {
    char v[16];
    int w = way_of(b, j->fn, 1, 0);
    if (w < 0 && j->fn == F_WOOFER && b->ipc && !b->no_keys) return ask_key(b, j->delta > 0 ? "WOOFER_PLUS" : "WOOFER_MINUS");
    if (w < 0) {
        job_end(b, 0, no_way(b, j->fn));
        return 1;
    }
    if (!j->phase) return ask(b, FOR_JOB, w, j->fn, NULL);
    snprintf(v, sizeof(v), "%d", j->sent);
    return ask(b, FOR_JOB, w, j->fn, v);
}

static void step_answer(bar_t *b, job_t *j, int r) {
    if (r == A_GONE || r == A_TOKEN) {
        job_end(b, 0, no_answer(b, r));
    } else if (b->fn < 0) { /* a key: the level cannot be read */
        if (r == A_NONE) b->no_keys = 1;
        job_end(b, r == A_OK, "This soundbar does not have this function");
    } else if (j->phase) {
        if (r == A_OK) caps_set(b, b->way, j->fn, CAN_SET);
        job_end(b, r != A_REFUSED && r != A_NONE, "The soundbar refused it");
    } else if (r != A_OK) {
        if ((r == A_REFUSED && b->sure) || (b->silent & BIT(j->fn) && !just_on(b))) caps_set(b, b->way, j->fn, CAN_NOT);
        if (!just_on(b)) b->silent |= BIT(j->fn);
        job_end(b, 0, b->can[b->way][j->fn] & CAN_READ ? "The soundbar does not answer now" : "This soundbar does not have this function");
    } else if (j->fn == F_REAR && b->rear_off) {
        job_end(b, 0, "The rear speakers are not connected");
    } else {
        j->sent = atoi(b->cur[j->fn]) + j->delta;
        j->phase = 1;
    }
}

/* K_VOLUME: to b->vol_want, which moves on while a button is held. The steps add up when the soundbar is
 * slower than the button. j->delta: it came from VolumeUp or VolumeDown. */
static int run_volume(bar_t *b, job_t *j) {
    char v[16];
    int w = way_of(b, F_VOLUME, 1, j->way);
    if (by_key(b, F_VOLUME) && (j->delta || w < 0)) {
        if (j->left) return ask_key(b, j->left > 0 ? "VOL_UP" : "VOL_DOWN");
        return ask(b, FOR_JOB, W_IPC, F_VOLUME, NULL);
    }
    if (w < 0) {
        job_end(b, 0, no_way(b, F_VOLUME));
        return 1;
    }
    if (b->vol_want < 0 || j->phase == 2) return ask(b, FOR_JOB, w, F_VOLUME, NULL);
    j->sent = b->vol_want;
    j->phase = 1;
    snprintf(v, sizeof(v), "%d", j->sent);
    return ask(b, FOR_JOB, w, F_VOLUME, v);
}

/* One step from "from": never past the user's limit, and not down to it when it is already higher */
static int volume_step(const bar_t *b, int from, int delta) {
    int to = from + delta, top = from > b->max_volume ? from : b->max_volume;
    return to < 0 ? 0 : to > top ? top : to;
}

/* With keys: as many presses as are missing, then a look, because presses can get lost */
static void volume_key_answer(bar_t *b, job_t *j, int r) {
    int now = atoi(b->cur[F_VOLUME]);
    if (r == A_NONE && b->fn < 0) {
        b->no_keys = 1;
        j->left = j->phase = 0; /* over UPnP, if it has that */
        return;
    }
    if (r != A_OK) {
        job_end(b, 0, r == A_GONE || r == A_TOKEN ? no_answer(b, r) : "The soundbar refused the volume");
        return;
    }
    if (j->id[0] && plg_mono_ms() > j->since + 3500) { /* a long way: the Hub does not wait for the end */
        reply(j->id, 1, "");
        j->id[0] = '\0';
    }
    if (b->fn < 0) {
        j->left -= j->left > 0 ? 1 : -1;
        if (!j->left) b->job_at = plg_mono_ms() + 150;
        return;
    }
    if (b->vol_want < 0) {
        b->vol_want = volume_step(b, now, b->vol_delta);
        b->vol_delta = 0;
    }
    j->tries = j->phase && now == j->sent ? j->tries + 1 : 0;
    j->phase = 1;
    j->sent = now;
    if (now == b->vol_want) job_end(b, 1, "");
    else if (j->tries >= 2) job_end(b, 0, "The soundbar did not change the volume");
    else j->left = b->vol_want - now;
}

static void volume_answer(bar_t *b, job_t *j, int r) {
    int now = atoi(b->cur[F_VOLUME]);
    if (b->fn < 0 || (b->way == W_IPC && by_key(b, F_VOLUME) && (j->delta || way_of(b, F_VOLUME, 1, j->way) < 0))) {
        volume_key_answer(b, j, r);
    } else if (r == A_NONE && j->phase == 1) {
        caps_set(b, b->way, F_VOLUME, CAN_NOT_SET);
        j->phase = 0; /* keys, or the next way */
    } else if (r == A_GONE || r == A_TOKEN || (r != A_OK && j->phase != 1)) {
        job_next_way(b, no_answer(b, r));
    } else if (!j->phase) {
        b->vol_want = volume_step(b, now, b->vol_delta);
        b->vol_delta = 0;
    } else if (r == A_REFUSED) {
        job_next_way(b, "The soundbar refused the volume");
    } else if (b->vol_want != j->sent) {
        j->phase = 1; /* the button moved on */
    } else if (j->phase == 1 && r != A_OK) {
        j->phase = 2; /* no confirmation: look */
        if (b->way == W_IPC) b->job_at = plg_mono_ms() + 100;
    } else if (now == j->sent) {
        caps_set(b, b->way, F_VOLUME, CAN_SET);
        job_end(b, 1, "");
    } else if (b->way == W_IPC && j->tries++ < 4) {
        b->job_at = plg_mono_ms() + 300;
    } else {
        job_next_way(b, "The soundbar did not change the volume");
    }
}

static void volume_command(bar_t *b, const plg_msg_t *m, int delta) {
    job_t *run = NULL;
    for (int i = 0; i < b->njobs; i++) if (b->jobs[i].kind == K_VOLUME) run = &b->jobs[i];
    if (delta && m->is_repeat && by_key(b, F_VOLUME)) delta = delta > 0 ? 1 : -1; /* one press moves one step */
    int from = b->vol_want >= 0 ? b->vol_want : b->ev.stage == WAM_OPEN && b->cur[F_VOLUME][0] ? atoi(b->cur[F_VOLUME]) : -1;
    if (!delta) b->vol_want = (int)m->value > b->max_volume ? b->max_volume : (int)m->value;
    else if (from >= 0 && !b->away) b->vol_want = volume_step(b, from, delta);
    else b->vol_delta += delta; /* what it is now has to be read first */
    if (run && run->id[0] && plg_once(m)) {
        reply(m->id, 1, ""); /* the running job takes it along */
    } else if (run) {
        if (plg_once(m)) snprintf(run->id, sizeof(run->id), "%s", m->id);
    } else {
        run = job_add(b, plg_once(m) ? m->id : "", K_VOLUME, F_VOLUME, "", "");
        if (!run) b->vol_want = -1, b->vol_delta = 0;
    }
    if (run) run->delta = delta;
}

/* K_MUTE: the other way round */
static void mute_answer(bar_t *b, job_t *j, int r) {
    if (r != A_OK) {
        job_next_way(b, r == A_GONE || r == A_TOKEN ? no_answer(b, r) : no_way(b, F_MUTE));
        return;
    }
    snprintf(j->val, sizeof(j->val), "%s", plg_streq(b->cur[F_MUTE], "on") ? "off" : "on");
    j->kind = K_SET;
}

/* ---- Power ---- */

#define WAKE_AGAIN_MS 5000
#ifndef WAKE_FOR_MS
#define WAKE_FOR_MS 45000
#endif

/* Wake-on-LAN, now and then again until the soundbar answers. The reply goes out with the first packet. */
static void job_wake(bar_t *b) {
    if (bar_wake(b) != 0) {
        job_end(b, 0, "The soundbar does not answer and its MAC address is not known: enter it, or turn the soundbar on once while the plugin runs");
        return;
    }
    b->wake_until = plg_mono_ms() + WAKE_FOR_MS;
    b->wake_next = plg_mono_ms() + WAKE_AGAIN_MS;
    job_end(b, 1, "");
}

/* K_POWER: what is it now? */
static int run_power(bar_t *b, job_t *j) {
    int w = way_of(b, F_POWER, 1, 0);
    if (w >= 0) return ask(b, FOR_JOB, w, F_POWER, NULL);
    if (b->upnp.port && !b->away) job_end(b, 0, no_way(b, F_POWER));
    else if (strcmp(j->val, "0") != 0) job_wake(b);
    else job_end(b, b->seen, no_way(b, F_POWER));
    return 1;
}

static void power_answer(bar_t *b, job_t *j, int r) {
    if (r == A_OK) {
        int on = strcmp(b->cur[F_POWER], "1") == 0;
        if (j->val[0] && (j->val[0] == '1') == on) {
            job_end(b, 1, "");
            return;
        }
        snprintf(j->val, sizeof(j->val), "%d", !on);
        snprintf(j->what, sizeof(j->what), "%s", on ? "to switch off" : "to switch on");
        j->kind = K_SET;
    } else if (r == A_GONE) {
        if (strcmp(j->val, "0") != 0) job_wake(b);
        else job_end(b, b->seen, no_answer(b, r)); /* off already */
    } else {
        job_end(b, 0, r == A_TOKEN ? no_answer(b, r) : "The soundbar does not say whether it is on");
    }
}

/* A soundbar that is being woken: another packet, and is it there? */
static void detect_start(bar_t *b);

static uint64_t wake_due(const bar_t *b) {
    uint64_t at = b->hold && b->wake_look < b->wake_next ? b->wake_look : b->wake_next;
    return at < b->wake_until ? at : b->wake_until;
}

static int wake_step(bar_t *b, uint64_t now) {
    if (now >= b->wake_until) {
        b->wake_until = 0;
        b->hold = 0;
        printf("[-] " ID ": %s did not wake up within %d s\n", bar_name(b), WAKE_FOR_MS / 1000);
        return 0;
    }
    if (now < wake_due(b)) return 0;
    b->wake_look = now + 1000;
    if (now >= b->wake_next) {
        b->wake_next = now + WAKE_AGAIN_MS;
        bar_wake(b);
    }
    int w = way_of(b, F_POWER, 1, 0);
    if (w >= 0) return ask(b, FOR_WAKE, w, F_POWER, NULL);
    detect_start(b);
    return 1;
}

static void wake_answer(bar_t *b, int r) {
    if (r == A_GONE || r == A_SILENT || r == A_TOKEN || !b->wake_until) return;
    b->wake_until = 0;
    b->on_at = plg_mono_ms(); /* it may not listen to everything yet */
    if (strcmp(b->cur[F_POWER], "0") == 0) job_add(b, "", K_SET, F_POWER, "1", "to switch on");
}

/* ---- Presets, and methods of the user's own ---- */

/* K_EQ: the number of the preset, from the soundbar's own list */
static int run_eq(bar_t *b, job_t *j) {
    char one[40];
    if (way_of(b, F_EQ, 1, 0) != W_WAM) {
        job_end(b, 0, no_way(b, F_EQ));
        return 1;
    }
    if (!b->eqs[0]) return ask(b, FOR_JOB, W_WAM, F_EQLIST, NULL);
    for (int i = 0; list_item(b->eqs, i, one, sizeof(one)); i++) {
        char *name = strchr(one, '=');
        if (!name || !plg_streq(name + 1, j->val)) continue;
        *name = '\0';
        snprintf(j->what, sizeof(j->what), "the preset %.24s", name + 1);
        snprintf(j->val, sizeof(j->val), "%s", one);
        j->kind = K_SET;
        return 1;
    }
    char why[200];
    snprintf(why, sizeof(why), "The soundbar has no such preset, only: %s", b->eqs);
    job_end(b, 0, why);
    return 1;
}

/* ---- Sound modes without a command for them ---- */

/* K_SOUND: at least one model lets the older API only read the sound mode (HW-Q90R). The SOUND MODE key of its
 * remote goes to the next mode: the Hub sends that key as infrared, and the mode is read after each press. The first presses can do nothing (they wake the display), and while an app plays
 * on the TV the TV can hold the mode: then none does anything. */
enum { S_READ, S_KEY, S_WAIT };
#ifndef SOUND_KEY_MS
#define SOUND_KEY_MS 800 /* from a press to the new mode */
#endif
#define SOUND_LOST 5     /* so many presses in a row did nothing: it does not work now */
#define SOUND_PRESSES 16
#define SOUND_IR "G:Samsung 16 and 20 Bit:()(0x0CF0_1x0DE21)():3" /* the same as in manifest.json */

/* The first job goes on as K_SOUND. 0: the mode cannot even be read. */
static int job_sound(bar_t *b) {
    job_t *j = &b->jobs[0];
    if (!b->wam || b->away || !way_can(b, W_WAM, F_SOUND, 0)) return 0;
    j->kind = K_SOUND;
    j->phase = S_READ;
    j->way = j->sent = j->delta = j->left = j->tries = j->unsure = 0;
    j->gap = SOUND_KEY_MS;
    return 1;
}

static int run_sound(bar_t *b, job_t *j) {
    if (b->njobs > 1) { /* nobody waits for the presses: the other commands go first */
        for (int i = 1; i < b->njobs; i++) {
            const job_t *o = &b->jobs[i];
            if (o->fn != F_SOUND && o->fn != F_EQ && (o->kind != K_POWER || o->val[0] == '1')) continue;
            job_end(b, 0, "Another command took its place");
            return 1;
        }
        job_t me = *j;
        job_drop(b);
        b->jobs[b->njobs++] = me;
        b->job_at = 0;
        return 1;
    }
    if (j->phase == S_WAIT && plg_mono_ms() < j->until) {
        b->job_at = j->until;
        return 0;
    }
    if (j->phase != S_KEY) return ask(b, FOR_JOB, W_WAM, F_SOUND, NULL);
    if (!b->sound_ir[0]) {
        job_end(b, 0, "This soundbar changes its sound mode only by infrared: enter the code of its SOUND MODE key in the device's settings");
        return 1;
    }
    if (strlen(b->sound_ir) == sizeof(b->sound_ir) - 1) { /* cut */
        char why[100];
        snprintf(why, sizeof(why), "The infrared code of the SOUND MODE key is too long: at most %d characters", IR_MAX - 2);
        job_end(b, 0, why);
        return 1;
    }
    if (s_key_bar) return 0; /* the key of another soundbar is on its way */
    b->asking = FOR_JOB;
    b->way = W_COUNT;
    b->fn = -1;
    b->set = 1;
    s_key_bar = b;
    int status = key_start(b->sound_ir);
    if (status) key_done(status);
    return 1;
}

static void sound_answer(bar_t *b, job_t *j, int r) {
    const char *is = b->cur[F_SOUND];
    uint64_t now = plg_mono_ms();
    if (j->phase == S_KEY) {
        if (r != A_OK) {
            job_end(b, 0, r == A_REFUSED ? "The Hub does not understand the infrared code of the SOUND MODE key" : "The Hub could not send the infrared code");
            return;
        }
        j->sent++;
        j->delta++; /* presses since the last change */
        j->phase = S_WAIT;
        j->until = now + (uint64_t)j->gap;
        return;
    }
    if (r == A_GONE || r == A_TOKEN) {
        job_end(b, 0, no_answer(b, r));
        return;
    }
    if (r != A_OK) { /* an answer gets lost now and then */
        j->phase = S_WAIT;
        j->until = now + 200;
        if (j->tries++ >= 3) job_end(b, 0, "The soundbar does not tell its sound mode now");
        return;
    }
    j->tries = 0;
    int changed = j->last[0] && !plg_streq(is, j->last);
    if (!j->last[0]) snprintf(j->first, sizeof(j->first), "%.23s", is);
    snprintf(j->last, sizeof(j->last), "%.23s", is);
    if (changed) {
        /* the key works where the network did nothing, so nothing held the mode. Not when it is the wanted one:
         * that may be the network, late. */
        if (j->sent && b->missed_fn == F_SOUND + 1 && !plg_streq(is, j->val)) {
            b->missed_fn = 0;
            caps_set(b, W_WAM, F_SOUND, CAN_NOT_SET);
        }
        if (j->delta > 1 && j->left) j->unsure = 1; /* a mode may have passed unseen */
        if (j->check) { /* it was there, but a press worked later than expected */
            j->gap *= 2;
            j->first[0] = '\0';
        }
        j->left++; /* changes */
        j->delta = 0;
    }
    j->check = 0;
    if (plg_streq(is, j->val)) {
        if (!changed || j->sent <= j->left) {
            job_end(b, 1, "");
            return;
        }
        j->check = 1; /* some presses did nothing, or not yet: does it stay? */
        j->phase = S_WAIT;
        j->until = now + (uint64_t)j->gap;
        return;
    }
    if (changed && plg_streq(is, j->first) && (!j->unsure || j->way++)) {
        job_end(b, 0, "This soundbar does not have this sound mode now"); /* all of them were there */
        return;
    }
    if (j->delta >= SOUND_LOST || j->sent >= SOUND_PRESSES) {
        job_end(b, 0, "The sound mode did not change. While an app plays, the TV can hold it: pause and try again. Or the Hub's infrared does not reach the soundbar");
        return;
    }
    if (j->left && j->id[0] && now > j->since + 3500) { /* it moves: the Hub does not wait for the end */
        reply(j->id, 1, "");
        j->id[0] = '\0';
    }
    j->phase = S_KEY;
}

static int run_raw(bar_t *b, job_t *j) {
    if (strcmp(j->ep, "IP") == 0) {
        if (b->ipc) return ask_method(b, j->val, j->raw);
        job_end(b, 0, b->away || (!b->wam && !b->upnp.port) || b->ipc_off ? no_way(b, F_EQ) : "This soundbar does not have IP control, or it is switched off in the SmartThings app");
        return 1;
    }
    if (!b->wam || b->away) {
        job_end(b, 0, b->wam ? "The soundbar does not answer" : no_way(b, F_EQ));
        return 1;
    }
    if (bar_ip(b) == 1) return 0;
    b->asking = FOR_JOB;
    b->way = W_WAM;
    b->fn = -1;
    b->set = 1;
    b->closed = b->rested = 0;
    if (bar_ip(b) != 0 || wam_open(&b->cmd, b->ip, b->wam, j->ep, j->raw, "") != 0) answered(b, A_GONE);
    return 1;
}

static void raw_answer(bar_t *b, job_t *j, int r) {
    if (r == A_GONE || r == A_TOKEN) job_end(b, 0, no_answer(b, r));
    else if (r == A_REFUSED) job_end(b, 0, "The soundbar refused it");
    else if (r == A_NONE) job_end(b, 0, "This soundbar does not have this function");
    else if (r == A_SILENT) job_end(b, 0, "The soundbar did not answer: it may not have this function");
    else {
        if (plg_streq(j->ep, "CPM") && plg_streq(b->cur[F_INPUT], "wifi")) b->want |= BIT(F_PLAY);
        b->read_at = 0;
        job_end(b, 1, "");
    }
}

static int word_ok(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '_') return 0;
    return n > 0 && n < 48;
}

/* "<Method> <type>:<name>=<value> ..." as XML. A value may have spaces: it ends before the next
 * <type>:<name>=. NULL, or why not. */
static const char *raw_xml(const char *s, char *out, size_t sz) {
    static const char *const wrong = "This command has a wrong value";
    char method[48], value[120], esc[240];
    size_t n = strcspn(s, " ");
    if (!word_ok(s, n)) return wrong;
    snprintf(method, sizeof(method), "%.*s", (int)n, s);
    if (in_list(s_never, method)) return "The plugin never sends this method: it could damage the soundbar's setup";
    size_t o = (size_t)snprintf(out, sz, "<name>%s</name>", method);
    for (s += n; *s;) {
        while (*s == ' ') s++;
        if (!*s) break;
        size_t t = strcspn(s, ":"), k = s[t] ? strcspn(s + t + 1, "=") : 0;
        int type = plg_prefix(s, "dec:") ? 1 : plg_prefix(s, "str:") ? 2 : plg_prefix(s, "cdata:") ? 3 : 0;
        if (!type || !word_ok(s + t + 1, k) || s[t + 1 + k] != '=') return wrong;
        const char *name = s + t + 1, *v = name + k + 1, *end = v + strlen(v);
        for (const char *p = strchr(v, ' '); p; p = strchr(p + 1, ' ')) {
            if (!plg_prefix(p + 1, "dec:") && !plg_prefix(p + 1, "str:") && !plg_prefix(p + 1, "cdata:")) continue;
            const char *w = strchr(p, ':') + 1;
            if (!word_ok(w, strcspn(w, "=")) || !w[strcspn(w, "=")]) continue;
            end = p;
            break;
        }
        if ((size_t)(end - v) >= sizeof(value)) return wrong;
        snprintf(value, sizeof(value), "%.*s", (int)(end - v), v);
        if (wam_xml_value(value, esc, sizeof(esc)) != 0 || (type == 3 && strstr(value, "]]>"))) return wrong;
        int len = type == 3 ? snprintf(out + o, sz - o, "<p type=\"cdata\" name=\"%.*s\" val=\"empty\"><![CDATA[%s]]></p>", (int)k, name, value)
                            : snprintf(out + o, sz - o, "<p type=\"%s\" name=\"%.*s\" val=\"%s\"/>", type == 1 ? "dec" : "str", (int)k, name, esc);
        if (len < 0 || o + (size_t)len >= sz) return wrong;
        o += (size_t)len;
        s = end;
    }
    return NULL;
}

/* K_TVSPEAKERS takes about 7 s. The reply goes out with the command, and its connection moves to
 * b->slow, so that the next command does not wait. */
static void tvspeakers_sent(bar_t *b) {
    wam_close(&b->slow);
    b->slow = b->cmd;
    b->slow.deadline = plg_mono_ms() + 15000;
    b->cmd.fd = -1;
    b->cmd.stage = WAM_IDLE;
    b->cmd.events = 0;
    b->cmd.deadline = UINT64_MAX;
    b->asking = 0;
    job_end(b, 1, "");
}

/* ---- Running them ---- */

/* The first job goes on. 0: it waits for a connection that another soundbar uses. */
static int job_run(bar_t *b) {
    job_t *j = &b->jobs[0];
    /* it is being woken: an input waits for it, and is answered now, like PowerOn */
    if (b->wake_until && j->fn == F_INPUT && (way_of(b, F_INPUT, 1, 0) >= 0 || !b->upnp.port)) {
        b->held = *j;
        b->held.id[0] = '\0';
        b->hold = 1;
        b->wake_look = plg_mono_ms();
        job_end(b, 1, "");
        return 1;
    }
    switch (j->kind) {
    case K_SET: return run_set(b, j);
    case K_STEP: return run_step(b, j);
    case K_VOLUME: return run_volume(b, j);
    case K_MUTE_KEY: return j->phase == 1 ? ask_key(b, "MUTE") : ask(b, FOR_JOB, W_IPC, F_MUTE, NULL);
    case K_POWER: return run_power(b, j);
    case K_EQ: return run_eq(b, j);
    case K_RAW: return run_raw(b, j);
    case K_SOUND: return run_sound(b, j);
    default: break;
    }
    int w = way_of(b, j->fn, j->kind == K_TVSPEAKERS, j->way);
    if (j->kind == K_TVSPEAKERS && w != W_WAM) w = -1; /* no other API has it */
    if (w < 0) {
        job_end(b, 0, no_way(b, j->fn));
        return 1;
    }
    return ask(b, FOR_JOB, w, j->fn, j->kind == K_TVSPEAKERS ? "avsource" : NULL);
}

static void job_answer(bar_t *b, int r) {
    job_t *j = &b->jobs[0];
    if (!b->njobs) return;
    if (r == A_GONE && !b->rested) bar_missed(b, b->closed);
    switch (j->kind) {
    case K_SET: set_answer(b, j, r); break;
    case K_STEP: step_answer(b, j, r); break;
    case K_VOLUME: volume_answer(b, j, r); break;
    case K_MUTE: mute_answer(b, j, r); break;
    case K_MUTE_KEY: mute_key_answer(b, j, r); break;
    case K_POWER: power_answer(b, j, r); break;
    case K_RAW: raw_answer(b, j, r); break;
    case K_SOUND: sound_answer(b, j, r); break;
    case K_EQ:
        if (r == A_OK && b->eqs[0]) return;
        job_end(b, 0, r == A_GONE ? no_answer(b, r) : "This soundbar has no presets");
        break;
    default: job_end(b, 0, "The soundbar does not answer"); break;
    }
}

/* A command of the Hub. buf: the datagram, for the device's settings */
static void command(bar_t *b, const plg_msg_t *m, const char *buf) {
    const char *cmd = m->command;
    int up = plg_streq(cmd, "VolumeUp"), down = plg_streq(cmd, "VolumeDown");
    b->max_volume = (int)plg_json_num(buf, "max_volume", 100, 1, 100);
    plg_json_str(buf, "mac", b->mac, sizeof(b->mac));
    plg_json_str(buf, "sound_ir", b->sound_ir, sizeof(b->sound_ir));
    if (plg_streq(b->sound_ir, "none")) b->sound_ir[0] = '\0'; /* the app puts the default in an empty field */
    /* a device from before this setting, or from a template */
    if (!strstr(buf, "\"sound_ir\"")) snprintf(b->sound_ir, sizeof(b->sound_ir), "%s", SOUND_IR);
    if (up || down) {
        int step = (int)plg_json_num(buf, m->is_repeat ? "hold_step" : "volume_step", m->is_repeat ? 2 : 1, 1, 20);
        if (!m->is_release) volume_command(b, m, up ? step : -step);
        return;
    }
    if (!plg_once(m)) return;
    if (plg_streq(cmd, "Volume")) {
        if (m->value < 0 || m->value > 100) reply(m->id, 0, "This command has a wrong value");
        else volume_command(b, m, 0);
        return;
    }
    if (plg_streq(cmd, "WakeOnLan")) {
        int sent = bar_wake(b) == 0;
        reply(m->id, sent, "The MAC address of the soundbar is not known");
        return;
    }
    if (plg_streq(cmd, "SleepTimer")) {
        char v[16];
        snprintf(v, sizeof(v), "%ld", m->value * 60);
        if (m->value < 0 || m->value > 480) reply(m->id, 0, "This command has a wrong value");
        else job_add(b, m->id, K_SET, F_SLEEP, v, "the sleep timer");
        return;
    }
    static const char *const prefix[] = {"input:", "sound:", "eq:"};
    static const int fn[] = {F_INPUT, F_SOUND, F_EQ};
    for (int i = 0; i < 3; i++) {
        const char *v = cmd + strlen(prefix[i]);
        if (!plg_prefix(cmd, prefix[i])) continue;
        if (!v[0] || strlen(v) >= 32 || strpbrk(v, "|\r\n")) reply(m->id, 0, "This command has a wrong value");
        else if (i == 0 && plg_streq(v, "avsource")) job_add(b, m->id, K_TVSPEAKERS, F_INPUT, "avsource", "");
        else {
            job_t *j = job_add(b, m->id, i == 2 ? K_EQ : K_SET, fn[i], v, "");
            if (j) snprintf(j->ipv, sizeof(j->ipv), "%s", v);
        }
        return;
    }
    if (plg_prefix(cmd, "ip:")) {
        char method[48], params[400];
        int ok = ipc_command(cmd + 3, method, sizeof(method), params, sizeof(params));
        if (ok && plg_streq(method, "createAccessToken")) reply(m->id, 0, "The plugin does this by itself");
        else if (!ok) reply(m->id, 0, "This command has a wrong value");
        else {
            job_t *j = job_add(b, m->id, K_RAW, -1, method, "");
            if (!j) return;
            snprintf(j->raw, sizeof(j->raw), "%s", params);
            snprintf(j->ep, sizeof(j->ep), "IP");
        }
        return;
    }
    int cpm = plg_prefix(cmd, "cpm:");
    const char *play = plg_streq(cmd, "Play") ? "play" : plg_streq(cmd, "Pause") ? "pause" : plg_streq(cmd, "Stop") ? "stop" : NULL;
    if (cpm || play || plg_prefix(cmd, "uic:")) {
        char xml[400], own[80];
        if (play) snprintf(own, sizeof(own), "SetPlaybackControl str:playbackcontrol=%s", play);
        const char *why = raw_xml(play ? own : cmd + 4, xml, sizeof(xml));
        job_t *j = why ? NULL : job_add(b, m->id, K_RAW, -1, "", "");
        if (why) reply(m->id, 0, why);
        if (!j) return;
        snprintf(j->raw, sizeof(j->raw), "%s", xml);
        snprintf(j->ep, sizeof(j->ep), "%s", cpm || play ? "CPM" : "UIC");
        return;
    }
    for (const act_t *a = s_acts; a->cmd; a++) {
        if (!plg_streq(a->cmd, cmd)) continue;
        if (a->kind == K_POWER) b->wake_until = 0; /* PowerOff ends it, PowerOn begins again */
        if (a->kind == K_POWER && a->wam[0] != '1') b->hold = 0;
        int tv = strcmp(a->cmd, "InputTV") == 0;
        const char *val = tv && b->tv_in[0] ? b->tv_in : a->wam;
        job_t *j = job_add(b, m->id, a->kind, a->fn, val, a->what);
        if (j) j->delta = a->delta;
        if (j) snprintf(j->ipv, sizeof(j->ipv), "%s", a->ipc);
        return;
    }
    printf("[-] " ID ": unknown command '%s'\n", cmd);
    reply(m->id, 0, "The plugin does not know this command");
}
