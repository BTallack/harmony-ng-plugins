/* Starting and stopping apps. Part of samsung_tv.c, after state.h.
 *
 * An app has other IDs on other models and in other years. So a name is looked up in the TV's own list,
 * which comes over the remote connection, then in the plugin's table, which may have several IDs for it.
 * The app is started over http://<tv>:8001, which says whether it worked and needs no pairing, else over
 * the remote connection, else over IP Control. */

#ifndef LIST_WAIT_MS
#define LIST_WAIT_MS 1200 /* some newer TVs do not send their list */
#endif
#ifndef LIST_OLD_MS
#define LIST_OLD_MS 30000 /* a name that is not in a list this old: it is asked for again */
#endif

static struct {
    char host[64];        /* empty: none */
    int n;                /* 0: this TV does not send one */
    uint64_t at;
    struct { char name[48], id[48]; } app[80];
} s_list;

typedef struct {
    char id[32], host[64], name[64];
    int port, stop;
    int stage;            /* 0 new, 1 waiting for the list, 2 trying the IDs */
    uint64_t until;
    char ids[4][48];
    int n, i, missing;    /* missing: so many of them are not installed */
} ajob_t;
static ajob_t s_ajobs[4];
static int s_najobs;
static upnp_t s_http;

/* The same name for "Prime Video" and "primevideo" */
static int same_name(const char *a, const char *b) {
    for (;; a++, b++) {
        while (*a && *a != '+' && !((unsigned char)*a & 0x80) && !isalnum((unsigned char)*a)) a++;
        while (*b && *b != '+' && !((unsigned char)*b & 0x80) && !isalnum((unsigned char)*b)) b++;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        if (!*a) return 1;
    }
}

/* 1: only digits, 2: with a dot ("org.tizen.browser"), which a name may have too, 0: no ID. Only an ID
 * goes into the path of a request. */
static int is_app_id(const char *s) {
    int digits = 1, dot = 0;
    for (const char *p = s; *p; p++) {
        if (!isalnum((unsigned char)*p) && !strchr("._-", *p)) return 0;
        digits &= isdigit((unsigned char)*p) != 0;
        dot |= *p == '.';
    }
    return digits ? 1 : dot ? 2 : 0;
}

/* The answer to ed.installedApp.get */
static void apps_list(const char *msg) {
    s_list.n = 0;
    s_list.at = plg_mono_ms();
    snprintf(s_list.host, sizeof(s_list.host), "%s", s_tv.host);
    for (const char *p = strchr(msg, '['); p && (p = strchr(p, '{')); p++) {
        char one[600], name[48], id[48];
        snprintf(one, sizeof(one), "%.*s", (int)strcspn(p + 1, "{}") + 1, p);
        plg_json_str(one, "appId", id, sizeof(id));
        plg_json_str(one, "name", name, sizeof(name));
        if (!id[0] || !is_app_id(id)) continue;
        snprintf(s_list.app[s_list.n].id, sizeof(s_list.app[0].id), "%s", id);
        snprintf(s_list.app[s_list.n++].name, sizeof(s_list.app[0].name), "%s", name);
        if (s_list.n == (int)(sizeof(s_list.app) / sizeof(s_list.app[0]))) break;
    }
    printf("[*] " ID ": %s lists %d apps\n", tv_name(s_list.host), s_list.n);
}

static int in_list(const char *id) {
    for (int i = 0; i < s_list.n; i++) if (strcmp(s_list.app[i].id, id) == 0) return 1;
    return 0;
}

static void app_id_add(ajob_t *j, const char *id) {
    for (int i = 0; i < j->n; i++) if (strcmp(j->ids[i], id) == 0) return;
    if (j->n < (int)(sizeof(j->ids) / sizeof(j->ids[0]))) snprintf(j->ids[j->n++], sizeof(j->ids[0]), "%s", id);
}

static int have_list(const ajob_t *j) {
    return s_list.n && plg_streq(s_list.host, j->host);
}

/* The IDs to try, those that the TV lists first */
static void app_ids(ajob_t *j) {
    int list = have_list(j);
    j->n = j->i = j->missing = 0;
    int id = is_app_id(j->name);
    if (id == 1) {
        app_id_add(j, j->name);
        return;
    }
    for (int i = 0; list && i < s_list.n; i++) if (same_name(s_list.app[i].name, j->name)) app_id_add(j, s_list.app[i].id);
    for (int listed = list; listed >= 0; listed--) {
        for (const map_t *m = s_apps; m->name; m++) if (same_name(m->name, j->name) && (!listed || in_list(m->key))) app_id_add(j, m->key);
    }
    if (id && !j->n) app_id_add(j, j->name);
}

static void ajob_end(int ok, const char *why) {
    ajob_t *j = &s_ajobs[0];
    if (!ok) printf("[-] " ID ": app '%s': %s\n", j->name, why);
    else state_changed(j->host, 1);
    reply(j->id, ok, why);
    s_najobs--;
    memmove(&s_ajobs[0], &s_ajobs[1], (size_t)s_najobs * sizeof(s_ajobs[0]));
}

/* Port 8001 did not start it. A TV may not offer that at all, so "not installed" counts only when its list
 * says so too. */
static void app_other_way(void) {
    ajob_t j = s_ajobs[0];
    tv_t *tv = tv_of(j.host);
    if (j.stop || (j.missing == j.n && have_list(&j) && !in_list(j.ids[0]))) {
        ajob_end(0, j.missing == j.n ? "This app is not installed on the TV" : "The TV did not do it");
        return;
    }
    if (launch_app(j.host, j.port, j.ids[0]) == 0) {
        ajob_end(1, "");
        return;
    }
    if (ipc_missing(tv) || tv->can[M_APP] == CAN_NOT) {
        ajob_end(0, remote_missing());
        return;
    }
    job_t c;
    memset(&c, 0, sizeof(c));
    snprintf(c.id, sizeof(c.id), "%s", j.id);
    snprintf(c.host, sizeof(c.host), "%s", j.host);
    snprintf(c.name, sizeof(c.name), "%s", s_method[M_APP]);
    snprintf(c.what, sizeof(c.what), "%s", j.name);
    ipc_param(c.params, sizeof(c.params), "applicationName", j.name);
    c.method = M_APP;
    c.port = j.port;
    s_ajobs[0].id[0] = '\0'; /* the reply comes with the job */
    ajob_end(1, "");
    job_add(&c);
}

/* Asks for the list, when that shows no question on the TV. 1: it was asked. */
static int list_ask(const ajob_t *j) {
    char token[200];
    int open = s_tv.ready && s_ws.fd >= 0 && strcmp(s_tv.host, j->host) == 0;
    path_for("token", j->host, token, sizeof(token));
    if (plg_streq(s_list.host, j->host) && plg_mono_ms() - s_list.at < LIST_OLD_MS) return 0;
    if (!open && access(token, F_OK) != 0) return 0;
    return send_json(j->host, j->port, "{\"method\":\"ms.channel.emit\",\"params\":{\"event\":\"ed.installedApp.get\",\"to\":\"host\"}}") == 0;
}

/* The first app command goes on */
static void apps_step(void) {
    while (s_najobs && !upnp_busy(&s_http)) {
        ajob_t *j = &s_ajobs[0];
        tv_t *tv = tv_of(j->host);
        uint64_t now = plg_mono_ms();
        if (j->stage == 0) {
            int named = is_app_id(j->name) == 1 || (have_list(j) && in_list(j->name));
            for (int i = 0; have_list(j) && i < s_list.n; i++) named |= same_name(s_list.app[i].name, j->name);
            j->stage = 2;
            if (!named && list_ask(j)) {
                j->stage = 1;
                j->until = now + LIST_WAIT_MS;
                s_list.host[0] = '\0';
                return;
            }
            app_ids(j);
        }
        if (j->stage == 1) {
            if (!s_list.host[0] && now < j->until) return;
            if (!s_list.host[0]) { /* it sends none: not asked for again and again */
                snprintf(s_list.host, sizeof(s_list.host), "%s", j->host);
                s_list.n = 0;
                s_list.at = now;
            }
            j->stage = 2;
            app_ids(j);
        }
        if (!j->n) {
            ajob_end(0, have_list(j) ? "The TV does not list this app" : "The plugin does not know this app: use its ID, app:<ID>");
        } else if (j->i >= j->n || tv_address(tv) != 0) {
            app_other_way();
        } else {
            char path[100];
            snprintf(path, sizeof(path), "/api/v2/applications/%s", j->ids[j->i]);
            upnp_http(&s_http, tv->ip, 8001, j->stop ? "DELETE" : "POST", path);
        }
    }
}

static void apps_answer(int how) {
    if (!s_najobs) return;
    ajob_t *j = &s_ajobs[0];
    if (how == UPNP_OK) {
        ajob_end(1, "");
    } else if (how == UPNP_GONE) {
        j->i = j->n; /* nobody there: the other IDs do not help */
    } else {
        j->missing += s_http.code == 404;
        j->i++;
    }
}

static uint64_t apps_due(void) {
    return s_najobs && s_ajobs[0].stage == 1 ? s_ajobs[0].until : UINT64_MAX;
}

/* app:<name or ID>, launch:<...> and stop:<...>. 1 when m is one of them. */
static int app_command(const plg_msg_t *m, int port) {
    int stop = plg_prefix(m->command, "stop:");
    if (!stop && !plg_prefix(m->command, "app:") && !plg_prefix(m->command, "launch:")) return 0;
    if (!plg_once(m)) return 1;
    release_held();
    const char *name = strchr(m->command, ':') + 1;
    while (*name == ' ') name++;
    if (!name[0] || strlen(name) >= sizeof(s_ajobs[0].name)) {
        reply(m->id, 0, "This command has a wrong value");
    } else if (s_najobs == (int)(sizeof(s_ajobs) / sizeof(s_ajobs[0]))) {
        reply(m->id, 0, "Too many commands at once");
    } else {
        ajob_t *j = &s_ajobs[s_najobs++];
        memset(j, 0, sizeof(*j));
        snprintf(j->id, sizeof(j->id), "%s", m->id);
        snprintf(j->host, sizeof(j->host), "%s", m->host);
        snprintf(j->name, sizeof(j->name), "%s", name);
        j->port = port;
        j->stop = stop;
    }
    return 1;
}
