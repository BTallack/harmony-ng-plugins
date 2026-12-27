/* IP Control of newer soundbars (about 2024 and later), on common/samsung_ipc.h: the methods, the token,
 * and the remote keys for what has no method. Part of samsung_soundbar.c, after bar.h.
 *
 * The soundbar gives its token without a question, but another client can make it invalid, and too many
 * requests for one can lock out the other apps. So a new one is taken only after a rejection, and at most
 * three in ten minutes, also when each of them worked for a while: another app then takes them in turn. */

#define IPC_PORT 1516
#ifndef TOKEN_GAP_MS
#define TOKEN_GAP_MS 5000    /* between two requests for a token */
#endif
#ifndef TOKEN_REST_MS
#define TOKEN_REST_MS 600000 /* three requests in this time at most */
#endif

static struct {
    char method[48], params[400];
    int token, again; /* it is the request for a token; the second try with a new token */
    int same;         /* the second try with the same token */
    uint64_t at;
} s_ask;

static void ipc_file(const bar_t *b, const char *name, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s-%s", s_data, name, b->host);
}

/* Another request for a token is allowed now. It counts. */
static int token_may(bar_t *b, uint64_t now) {
    if (now < b->token_rest || now < b->token_at || !b->no_tv) return 0;
    if (b->tokens[0] && now < b->tokens[0] + TOKEN_REST_MS) {
        b->token_rest = b->tokens[0] + TOKEN_REST_MS;
        printf("[-] " ID ": %s took three tokens back: IP Control rests for %d minutes\n", bar_name(b), (int)((b->token_rest - now) / 60000) + 1);
        return 0;
    }
    memmove(&b->tokens[0], &b->tokens[1], 2 * sizeof(b->tokens[0]));
    b->tokens[2] = now;
    b->token_at = now + TOKEN_GAP_MS;
    return 1;
}

/* Sends s_ask, or the request for a token before it. 0: it runs, else how it ended. */
static int ipc_send(bar_t *b) {
    char token[200] = "", path[200], pin[200];
    uint64_t now = plg_mono_ms();
    int trust = b->detect && b->user_check && !s_probe;
    ipc_file(b, "ipc-pin", pin, sizeof(pin));
    if (s_probe && access(pin, F_OK) != 0) pin[0] = '\0'; /* --probe writes no file */
    ipc_file(b, "ipc-token", path, sizeof(path));
    s_ipc.x.got[0] = '\0';
    if (b->token[0]) snprintf(token, sizeof(token), "%s", b->token);
    else if (plg_read_file(path, token, sizeof(token)) < 0) token[0] = '\0';
    s_ask.token = b->bad_token || !token[0];
    if (s_ask.token) {
        if (s_probe && access(path, F_OK) == 0) return A_TOKEN; /* a new one could end the one of the running plugin */
        if (!token_may(b, now)) return A_TOKEN;
        return ipc_start(&s_ipc, b->ip, IPC_PORT, pin, trust, "createAccessToken", "", NULL, IPC_ANSWER_MS) == 0 ? 0 : A_GONE;
    }
    s_ask.at = now;
    return ipc_start(&s_ipc, b->ip, IPC_PORT, pin, trust, s_ask.method, s_ask.params, token, IPC_ANSWER_MS) == 0 ? 0 : A_GONE;
}

static void ipc_begin(bar_t *b, const char *method, const char *params) {
    snprintf(s_ask.method, sizeof(s_ask.method), "%s", method);
    snprintf(s_ask.params, sizeof(s_ask.params), "%s", params);
    s_ask.again = s_ask.same = 0;
    b->closed = 0;
    s_ipc_bar = b;
    int r = ipc_send(b);
    if (!r) return;
    s_ipc_bar = NULL;
    answered(b, r);
}

/* ask() for this way: values are the same as over WAM, except for inputs and sound modes */
static void ask_ipc(bar_t *b, int f, const char *value) {
    char params[260] = "", v[200];
    if (b->asking == FOR_JOB && b->upnp.port && (f == F_VOLUME || f == F_MUTE) && ipc_resting(&s_ipc, b->ip)) {
        b->rested = 1; /* it just did not answer: the other way at once */
        answered(b, A_GONE);
        return;
    }
    if (value && f == F_POWER) snprintf(params, sizeof(params), "\"power\":\"%s\"", strcmp(value, "1") == 0 ? "powerOn" : "powerOff");
    else if (value && f == F_VOLUME) snprintf(params, sizeof(params), "\"volume\":%d", atoi(value));
    else if (value && f == F_MUTE) snprintf(params, sizeof(params), "\"mute\":%s", strcmp(value, "on") == 0 ? "true" : "false");
    else if (value) {
        plg_json_escape(value, v, sizeof(v));
        snprintf(params, sizeof(params), "\"%s\":\"%s\"", s_ipm[f].field, v);
    }
    ipc_begin(b, value ? s_ipm[f].set : s_ipm[f].get, params);
}

/* A request of the first job that is no function. 1, or 0: the connection is busy. */
static int ask_method(bar_t *b, const char *method, const char *params) {
    if (ipc_busy(&s_ipc) || bar_ip(b) == 1) return 0;
    b->asking = FOR_JOB;
    b->way = W_IPC;
    b->fn = -1;
    b->set = 1;
    if (bar_ip(b) != 0) answered(b, A_GONE);
    else ipc_begin(b, method, params);
    return 1;
}

static int ask_key(bar_t *b, const char *key) {
    char params[60];
    snprintf(params, sizeof(params), "\"remoteKey\":\"%s\"", key);
    return ask_method(b, "remoteKeyControl", params);
}

/* The value of the answer, as WAM writes it. 0: it has none */
static int ipc_value(int f, char *v, size_t sz) {
    ipc_str(&s_ipc, s_ipm[f].field, v, sz);
    if (f == F_POWER) {
        int on = plg_streq(v, "powerOn");
        if (!on && !plg_streq(v, "powerOff")) return 0;
        snprintf(v, sz, "%d", on);
    } else if (f == F_MUTE) {
        int on = plg_streq(v, "true") || plg_streq(v, "muteOn");
        if (!on && !plg_streq(v, "false") && !plg_streq(v, "muteOff")) return 0;
        snprintf(v, sz, "%s", on ? "on" : "off");
    } else if (f == F_VOLUME) {
        if (!isdigit((unsigned char)v[0])) return 0;
    } else if (f == F_MODEL) {
        const char *hw = strstr(v, "HW-"); /* "22_AV_HW-Q990F" */
        if (hw) memmove(v, hw, strlen(hw) + 1);
    }
    return v[0] != '\0';
}

/* how: from ipc_step() */
static void ipc_done(int how) {
    bar_t *b = s_ipc_bar;
    char v[200], path[200];
    int r = A_GONE;
    s_ipc_bar = NULL;
    if (!b) return;
    b->other_key = how == IPC_GONE && s_ipc.x.got[0] && s_ipc.x.expect[0] && strcmp(s_ipc.x.got, s_ipc.x.expect) != 0;
    if (how != IPC_GONE) bar_there(b);
    if (s_ask.token) {
        ipc_str(&s_ipc, "AccessToken", v, sizeof(v));
        if (how == IPC_OK && v[0]) {
            ipc_file(b, "ipc-token", path, sizeof(path));
            snprintf(b->token, sizeof(b->token), "%s", s_probe || plg_write_file(path, v, 0600) != 0 ? v : "");
            b->bad_token = b->ipc_off = 0;
            s_ask.again = 1;
            r = ipc_send(b);
        } else if (how != IPC_GONE || s_ipc.sent) {
            /* HTTP 400: IP control is switched off. No answer: requests too close together */
            b->ipc_off = how == IPC_ERROR && s_ipc.http == 400;
            r = A_TOKEN;
        }
    } else if (how == IPC_TOKEN && s_ipc.http == 400 && !s_ask.same) {
        s_ask.same = 1; /* HTTP 400 also comes while another client asks */
        r = ipc_send(b);
    } else if (how == IPC_TOKEN) {
        b->bad_token = 1;
        b->token[0] = '\0';
        r = s_ask.again ? A_TOKEN : ipc_send(b);
    } else if (how == IPC_ERROR) {
        r = s_ipc.code == IPC_E_NO_METHOD ? A_NONE : A_REFUSED;
    } else if (how == IPC_OK) {
        int ms = (int)(plg_mono_ms() - s_ask.at);
        b->ipc_ms = b->ipc_ms ? (3 * b->ipc_ms + ms) / 4 : ms;
        ipc_str(&s_ipc, "success", v, sizeof(v));
        if (plg_streq(v, "false")) r = A_REFUSED;
        else if (b->fn < 0) r = A_OK;
        else if (b->set) r = A_UNSURE; /* "success" does not say that it did it */
        else if (ipc_value(b->fn, v, sizeof(v))) {
            learn(b, b->fn, v);
            r = A_OK;
        } else {
            r = A_REFUSED;
        }
    }
    b->sure = r == A_REFUSED || r == A_NONE;
    if (r) answered(b, r);
    else s_ipc_bar = b; /* another request went out */
}
