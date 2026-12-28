/* What samsung-tv tells the Hub besides the power: input, app, volume and mute. And the commands for
 * volume and mute, which use the same UPnP connection. Part of samsung_tv.c, after control.h.
 *
 * Input and app come over IP Control. The TV keeps naming the last HDMI input while an app is on the
 * screen, so the input counts only when the TV also says that there is no app. Volume and mute come
 * over UPnP, which also works while a soundbar is selected, else over IP Control. With an external
 * speaker the TV does not see a change made on the soundbar itself until its next volume key. So the volume
 * is then that of the linked device (links.h), and the TV's own without one. IP Control says "muteOff" then
 * even when the soundbar is muted, so that mute is unknown. */

#ifndef READ_MS
#define READ_MS 10000     /* a TV that is on is read this often, */
#endif
#ifndef READ_SOON_MS
#define READ_SOON_MS 1000 /* and after a command this much later, and at 2 and 4 times this */
#endif
#define FIND_AGAIN_MS 300000 /* no UPnP: looked for again this often, or with a volume command */

static upnp_t s_upnp; /* one request at a time, for all TVs */
enum { U_NONE, U_FIND, U_READ, U_JOB };
static int s_upnp_for;
static char s_upnp_host[64], s_state_host[64];
static int s_state_method, s_upnp_mute; /* what is being read */

/* A volume or mute command (kind: V_SET...) */
typedef struct { char id[32], host[64]; int port, kind, value; } vjob_t;
static vjob_t s_vjobs[6];
static int s_nvjobs;

/* The input a command selects, as the TV names it. NULL: it selects none. A user's own name for an
 * infrared command counts too when it is clear ("HDMI 1", "InputHdmi1"). */
static const char *input_value(const char *cmd) {
    for (const act_t *a = s_acts; a->cmd; a++) if (a->method == M_INPUT && plg_streq(a->cmd, cmd)) return a->value;
    if (plg_prefix(cmd, "input:")) return cmd + 6;
    if (plg_prefix(cmd, "KEY_")) cmd += 4;
    else if (plg_prefix(cmd, "Input")) cmd += 5;
    char word[24];
    size_t n = 0;
    for (; *cmd && n + 1 < sizeof(word); cmd++) if (isalnum((unsigned char)*cmd)) word[n++] = *cmd;
    word[n] = '\0';
    for (const act_t *a = s_acts; a->cmd; a++) if (a->method == M_INPUT && plg_streq(a->value, word)) return a->value;
    return NULL;
}

static int input_command(const char *cmd) {
    return input_value(cmd) != NULL;
}

/* ---- When to read ---- */

static uint64_t next_read(const tv_t *tv, uint64_t now) {
    for (int k = 1; k <= 4; k *= 2) if (tv->changed && tv->changed + (uint64_t)(k * READ_SOON_MS) > now) return tv->changed + (uint64_t)(k * READ_SOON_MS);
    return now + READ_MS;
}

/* Something may change on the TV: read it soon. input: what is known of the input and the app ends here */
static void state_changed(const char *host, int input) {
    tv_t *tv = tv_of(host);
    uint64_t now = plg_mono_ms();
    tv->changed = now;
    tv->ipc_at = tv->vol_at = now + READ_SOON_MS;
    tv->step = tv->vol_step = 0; /* what is being read now is older */
    if (!input) return;
    tv->input_at = now;
    if (tv->st.input[0] || tv->st.app[0]) s_dirty = 1;
    tv->st.input[0] = tv->st.app[0] = '\0';
    tv->st.app_known = 0;
}

/* A key went out over the remote connection */
static void key_sent(const char *host, const char *key) {
    if (plg_prefix(key, "KEY_HDMI") || plg_streq(key, "KEY_TV") || plg_streq(key, "KEY_SOURCE")) state_changed(host, 1);
    else if (plg_prefix(key, "KEY_VOL") || plg_streq(key, "KEY_MUTE") || plg_streq(key, "KEY_HOME")) state_changed(host, 0);
}

/* The TV of a report is on, as far as is known: only then it is read */
static int readable(const watch_t *t) {
    return t->host[0] && t->dev && (t->power == PW_ON || (t->power == PW_UNKNOWN && t->available));
}

static int may_read_ipc(tv_t *tv) {
    return !ipc_busy(&s_ipc) && !s_njobs && !s_held.key[0] && !s_pair.host[0] && !ipc_missing(tv);
}

static int may_read_upnp(void) {
    return !upnp_busy(&s_upnp) && !s_nvjobs && !s_held.key[0];
}

/* When main() has to wake up for a read */
static uint64_t state_due(void) {
    uint64_t at = UINT64_MAX;
    for (int i = 0; i < MAX_WATCH; i++) {
        if (!readable(&s_watch[i])) continue;
        tv_t *tv = tv_of(s_watch[i].host);
        if (tv->ipc_at < at && may_read_ipc(tv)) at = tv->ipc_at;
        if (tv->vol_at < at && may_read_upnp()) at = tv->vol_at;
    }
    return at;
}

/* ---- IP Control ---- */

/* What is read, in this order. 0: that was all. */
static int state_method(const tv_t *tv, const watch_t *t, int step) {
    if (step == 0) return t->power != PW_ON && tv->can[M_POWER] != CAN_NOT ? M_POWER + 1 : -1; /* no PowerState (before 2018) */
    if (step == 1) return tv->frame && tv->can[M_ART] != CAN_NOT ? M_ART + 1 : -1;
    if (step == 2) return tv->can[M_STATES] != CAN_NOT ? M_STATES + 1 : tv->can[M_INPUT] != CAN_NOT ? M_INPUT + 1 : -1;
    if (step == 3) return tv->no_speaker && tv->can[M_SPEAKER] != CAN_NOT ? M_SPEAKER + 1 : -1;
    if (step == 4) return tv->can[M_APP] != CAN_NOT ? M_APP + 1 : -1;
    return 0;
}

static void state_read(tv_t *tv, const watch_t *t) {
    int m;
    if (!tv->step) tv->read_began = plg_mono_ms();
    while ((m = state_method(tv, t, tv->step)) < 0) tv->step++;
    if (m && ipc_ask(tv, WHO_STATE, s_method[m - 1], "") == 0) {
        tv->step++;
        s_state_method = m - 1;
        snprintf(s_state_host, sizeof(s_state_host), "%s", tv->host);
        return;
    }
    tv->step = 0;
    tv->ipc_at = next_read(tv, plg_mono_ms());
}

static int percent(int n) {
    return n > 100 ? -1 : n;
}

/* The answer to one of them */
static void state_answer(int how) {
    tv_t *tv = tv_of(s_state_host);
    int m = s_state_method, ok = how == IPC_OK;
    state_t st = tv->st;
    char v[40];
    ipc_learn(tv, how);
    if (m == M_POWER) {
        ipc_str(&s_ipc, "power", v, sizeof(v));
        st.power = !ok ? PW_UNKNOWN : plg_streq(v, "powerOn") ? PW_ON : plg_streq(v, "powerOff") ? PW_OFF : PW_UNKNOWN;
        if (st.power == PW_OFF) {
            tv->step = 0;
            tv->ipc_at = next_read(tv, plg_mono_ms());
        }
    } else if (m == M_ART) {
        ipc_str(&s_ipc, "artMode", v, sizeof(v));
        st.art = ok && plg_streq(v, "artModeOn");
        if (st.art) { /* the rest is not there now */
            tv->step = 0;
            tv->ipc_at = next_read(tv, plg_mono_ms());
            st.input[0] = st.app[0] = '\0';
            st.app_known = 0;
        }
    } else if (m == M_APP) {
        ipc_str(&s_ipc, "applicationName", v, sizeof(v));
        st.app_known = ok && v[0];
        snprintf(st.app, sizeof(st.app), "%.32s", !ok || plg_streq(v, "unknown") ? "" : v);
        ipc_text(st.app);
    } else if (m == M_SPEAKER) {
        ipc_str(&s_ipc, "speakerSelect", v, sizeof(v));
        if (ok) st.external = v[0] && !plg_streq(v, "Internal");
        st.ipc_muted = tv->mute_read;
    } else {
        ipc_str(&s_ipc, "inputSource", v, sizeof(v));
        snprintf(st.input, sizeof(st.input), "%.31s", ok ? v : "");
        ipc_str(&s_ipc, "volume", v, sizeof(v));
        st.ipc_volume = ok && isdigit((unsigned char)v[0]) ? percent(atoi(v)) : -1;
        ipc_str(&s_ipc, "mute", v, sizeof(v));
        tv->mute_read = !ok ? -1 : plg_streq(v, "muteOn") ? 1 : plg_streq(v, "muteOff") ? 0 : -1;
        ipc_str(&s_ipc, "speakerSelect", v, sizeof(v));
        if (ok) tv->no_speaker = !v[0]; /* it is read on its own then */
        if (v[0]) st.external = ok && !plg_streq(v, "Internal");
        if (!ok || v[0] || tv->can[M_SPEAKER] == CAN_NOT) st.ipc_muted = tv->mute_read; /* else with the speaker, read next */
    }
    if (tv->read_began <= tv->input_at) { /* the read is older than a command */
        st.input[0] = st.app[0] = '\0';
        st.app_known = 0;
    }
    if (how == IPC_GONE || how == IPC_TOKEN) {
        tv->step = 0;
        tv->ipc_at = next_read(tv, plg_mono_ms());
        st.input[0] = st.app[0] = '\0';
        st.app_known = 0;
    }
    /* a function this TV may not have: "no such method", or refused three times */
    if (ok) tv->refused[m] = 0;
    if (how == IPC_ERROR && (s_ipc.code == IPC_E_NO_METHOD || s_ipc.code == IPC_E_NOT_SUPPORTED ||
                             (s_ipc.code == IPC_E_REFUSED && m != M_ART && ++tv->refused[m] >= 3)) && !s_view.host[0]) {
        snprintf(s_view.host, sizeof(s_view.host), "%s", tv->host);
        s_view.method = m;
    }
    if (memcmp(&st, &tv->st, sizeof(st)) != 0) s_dirty = 1;
    tv->st = st;
}

/* ---- UPnP: commands ---- */

static void vjob_end(int ok, const char *why) {
    if (!ok) printf("[-] " ID ": %s: %s\n", tv_name(s_vjobs[0].host), why);
    else state_changed(s_vjobs[0].host, 0);
    reply(s_vjobs[0].id, ok, why);
    s_nvjobs--;
    memmove(&s_vjobs[0], &s_vjobs[1], (size_t)s_nvjobs * sizeof(s_vjobs[0]));
}

static void volume_job(const char *id, const char *host, int port, int kind, int value) {
    if (s_nvjobs == (int)(sizeof(s_vjobs) / sizeof(s_vjobs[0]))) {
        reply(id, 0, "Too many commands at once");
        return;
    }
    vjob_t *v = &s_vjobs[s_nvjobs++];
    snprintf(v->id, sizeof(v->id), "%s", id);
    snprintf(v->host, sizeof(v->host), "%s", host);
    v->port = port;
    v->kind = kind;
    v->value = value;
}

/* UPnP did not do it: IP Control, which cannot do it with an external speaker */
static void vjob_other_way(void) {
    vjob_t v = s_vjobs[0];
    tv_t *tv = tv_of(v.host);
    const char *why = ipc_missing(tv);
    int m = v.kind == V_SET ? M_VOLUME : M_MUTE;
    if (v.kind > V_MUTE || why || tv->can[m] == CAN_NOT) {
        vjob_end(0, "The TV does not answer, or offers no volume over the network");
        return;
    }
    job_t j;
    memset(&j, 0, sizeof(j));
    snprintf(j.id, sizeof(j.id), "%s", v.id);
    snprintf(j.host, sizeof(j.host), "%s", v.host);
    snprintf(j.name, sizeof(j.name), "%s", s_method[m]);
    snprintf(j.what, sizeof(j.what), "%s", m == M_VOLUME ? "the volume" : "to mute or unmute");
    if (m == M_VOLUME) snprintf(j.params, sizeof(j.params), "\"volume\":%d", v.value);
    else snprintf(j.params, sizeof(j.params), "\"mute\":\"%s\"", v.value ? "muteOn" : "muteOff");
    j.method = m;
    j.port = v.port;
    s_vjobs[0].id[0] = '\0'; /* the reply comes with the job */
    vjob_end(1, "");
    job_add(&j);
}

/* Volume, MuteOn and MuteOff. 1 when m is one of them. */
static int volume_command(const plg_msg_t *m, int port) {
    int mute = plg_streq(m->command, "MuteOn") ? 1 : plg_streq(m->command, "MuteOff") ? 0 : -1;
    if (mute < 0 && !plg_streq(m->command, "Volume")) return 0;
    if (!plg_once(m)) return 1;
    release_held();
    if (mute < 0 && (m->value < 0 || m->value > 100)) reply(m->id, 0, "This command has a wrong value");
    else volume_job(m->id, m->host, port, mute < 0 ? V_SET : V_MUTE, mute < 0 ? (int)m->value : mute);
    return 1;
}

/* ---- UPnP: requests ---- */

static void upnp_look(tv_t *tv) {
    s_upnp_for = U_FIND;
    snprintf(s_upnp_host, sizeof(s_upnp_host), "%s", tv->host);
    upnp_find(&s_upnp, tv->ip);
}

static int upnp_send(tv_t *tv, int what, const char *action, const char *name, int value) {
    if (upnp_ask(&s_upnp, tv->ip, &tv->upnp, action, name, value) != 0) return -1;
    s_upnp_for = what;
    snprintf(s_upnp_host, sizeof(s_upnp_host), "%s", tv->host);
    return 0;
}

static void upnp_answer(int how) {
    int what = s_upnp_for;
    tv_t *tv = tv_of(s_upnp_host);
    uint64_t now = plg_mono_ms();
    s_upnp_for = U_NONE;
    if (how == UPNP_GONE && tv->upnp.port && what != U_FIND) tv->upnp.port = 0; /* it may have moved: look again */
    if (what == U_FIND) {
        tv->find = 0;
        tv->upnp_rest = how == UPNP_OK ? 0 : now + IPC_REST_MS;
        if (how == UPNP_OK) {
            tv->upnp = s_upnp.at;
            caps_save(tv);
        } else {
            tv->vol_at = now + FIND_AGAIN_MS;
        }
        return; /* a command that waits goes on in upnp_next() */
    }
    if (what == U_JOB && s_nvjobs) {
        vjob_t *v = &s_vjobs[0];
        if (how == UPNP_GONE) tv->upnp_rest = now + IPC_REST_MS;
        int is = v->kind == V_STEP ? percent(upnp_num(&s_upnp, "CurrentVolume")) : 0;
        if (how != UPNP_OK || is < 0) {
            vjob_other_way();
        } else if (v->kind == V_STEP) {
            int n = is + v->value;
            v->kind = V_SET;
            v->value = n < 0 ? 0 : n > 100 ? 100 : n;
        } else if (v->kind == V_TOGGLE) {
            v->kind = V_MUTE;
            v->value = upnp_num(&s_upnp, "CurrentMute") != 1;
        } else {
            vjob_end(1, "");
        }
        return;
    }
    if (tv->vol_began <= tv->changed) return; /* older than a command: read again when vol_at says so */
    state_t st = tv->st;
    if (!s_upnp_mute) st.volume = how == UPNP_OK ? percent(upnp_num(&s_upnp, "CurrentVolume")) : -1;
    else st.muted = how == UPNP_OK ? upnp_num(&s_upnp, "CurrentMute") : -1;
    if (how == UPNP_GONE) st.volume = st.muted = -1;
    tv->vol_step = how != UPNP_GONE && !s_upnp_mute; /* the volume was read: mute next */
    if (!tv->vol_step) tv->vol_at = next_read(tv, now);
    if (memcmp(&st, &tv->st, sizeof(st)) != 0) s_dirty = 1;
    tv->st = st;
}

/* The next request, when none is running: commands, then a pairing, then the state */
static void upnp_next(void) {
    while (s_nvjobs && !upnp_busy(&s_upnp)) {
        vjob_t *v = &s_vjobs[0];
        tv_t *tv = tv_of(v->host);
        int err = 0;
        if (tv_address(tv) != 0 || (!tv->upnp.port && plg_mono_ms() < tv->upnp_rest)) vjob_other_way();
        else if (!tv->upnp.port) upnp_look(tv);
        else if (v->kind == V_STEP) err = upnp_send(tv, U_JOB, "GetVolume", NULL, 0);
        else if (v->kind == V_TOGGLE) err = upnp_send(tv, U_JOB, "GetMute", NULL, 0);
        else if (v->kind == V_SET) err = upnp_send(tv, U_JOB, "SetVolume", "DesiredVolume", v->value);
        else err = upnp_send(tv, U_JOB, "SetMute", "DesiredMute", v->value);
        if (err) vjob_other_way();
    }
    for (size_t i = 0; i < sizeof(s_tvs) / sizeof(s_tvs[0]) && !upnp_busy(&s_upnp); i++) {
        if (s_tvs[i].find && tv_address(&s_tvs[i]) == 0) upnp_look(&s_tvs[i]);
        else s_tvs[i].find = 0;
    }
}

/* The state reads that are due */
static void state_step(void) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < MAX_WATCH; i++) {
        const watch_t *t = &s_watch[i];
        if (!t->host[0] || !t->dev) continue;
        tv_t *tv = tv_of(t->host);
        if (!readable(t)) {
            if (tv->on) state_clear(tv);
            continue;
        }
        if (!tv->on) { /* it was switched on: the input comes a little later than the power */
            state_changed(t->host, 1);
            tv->on = 1;
            tv->changed = tv->input_at = now - 1; /* the reads that begin now count */
            tv->ipc_at = tv->vol_at = now;
        }
        if (now >= tv->ipc_at && may_read_ipc(tv)) state_read(tv, t);
        if (now >= tv->vol_at && may_read_upnp() && tv_address(tv) == 0) {
            if (!tv->upnp.port) upnp_look(tv);
            else if (upnp_send(tv, U_READ, tv->vol_step ? "GetMute" : "GetVolume", NULL, 0) == 0) {
                s_upnp_mute = tv->vol_step;
                tv->vol_began = now;
            }
        }
    }
}

/* Fills the report of a device */
static void state_report(const hdev_t *d, const watch_t *t, hub_state_t *h) {
    const tv_t *tv = tv_of(d->host);
    const state_t *s = &tv->st;
    if (t->power == PW_UNKNOWN && t->available && s->power != PW_UNKNOWN) h->power = s->power == PW_ON ? "on" : "off";
    if (s->art && tv->art_off && tv->on && strcmp(h->power, "on") == 0) h->power = "off";
    if (!tv->on || s->art || strcmp(h->power, "off") == 0) return;
    h->app = s->app;
    /* IP Control off or its token rejected: the speaker is not known any more */
    const linked_t *l = s->external && !tv->off && !tv->bad_token ? linked_speaker(d) : NULL;
    h->volume = l ? l->volume : tv->upnp.port ? s->volume : s->ipc_volume;
    h->muted = l ? l->muted : tv->upnp.port ? s->muted : s->external ? -1 : s->ipc_muted;
    if (!s->input[0] || s->app[0] || !s->app_known) return;
    for (int i = 0; i < d->n_in; i++) if (plg_streq(d->in[i].value, s->input)) { h->input = d->in[i].name; return; }
    if (d->n_in) return; /* the Hub takes only names of the device's list */
    for (const act_t *a = s_acts; a->cmd; a++) if (a->method == M_INPUT && plg_streq(a->value, s->input)) { h->input = a->cmd; return; }
}
