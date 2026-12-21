/* The Hub's device list and the plugin's state reports (docs/API.md 13.4), for a plugin that has
 * to know its devices before a key is pressed. Header only, needs plugin.h. */
#ifndef HNG_HUB_DEVICES_H
#define HNG_HUB_DEVICES_H

#include <ctype.h>
#include "plugin.h"

#ifndef HUB_API_PORT
#define HUB_API_PORT 8089
#endif
#ifndef INVENTORY_MS
#define INVENTORY_MS 60000 /* the Hub's device list is read again this often */
#endif

/* ---- Settings ---- */

PLG_FN int plg_json_true(const char *buf, const char *key) {
    char v[8];
    plg_json_str(buf, key, v, sizeof(v));
    return strcmp(v, "true") == 0 || strcmp(v, "1") == 0;
}

/* A number from lo to hi, dflt when it is missing or outside them */
PLG_FN long plg_json_num(const char *buf, const char *key, long dflt, long lo, long hi) {
    long v = plg_json_int(buf, key, dflt);
    return v < lo || v > hi ? dflt : v;
}

/* ---- Device list ---- */

/* GET /api/inventory from the Hub itself (no token needed on loopback), read as it comes: it can
 * be far larger than any buffer here. Of each device only its own fields (dev) and its config
 * (cfg) are kept, not its commands.
 * shortcut: read every minute, so a changed setting takes up to that long; the Hub's
 * config_changed event needs a WebSocket client to the Hub */
typedef struct {
    int fd; /* -1 when no read is in progress: start with {.fd = -1} */
    int sent, nl, depth, skip, in_str, esc, ok; /* nl: line ends in a row, 2 once the headers are over */
    size_t hdr, len, clen;
    uint64_t deadline, next; /* next: when to call inv_start again */
    char head[13], dev[4096], cfg[4096];
#ifdef INV_INPUTS /* a plugin that names inputs: the device's "inputs" list, "" for none */
    int in_inputs;
    size_t ilen;
    char inputs[2048];
#endif
} inv_t;

PLG_FN void inv_start(inv_t *v) {
    struct sockaddr_in sin;
    memset(v, 0, sizeof(*v));
    v->next = plg_mono_ms() + INVENTORY_MS;
    v->deadline = plg_mono_ms() + 5000;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(HUB_API_PORT);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    v->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (v->fd < 0) return;
    fcntl(v->fd, F_SETFL, fcntl(v->fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(v->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        close(v->fd);
        v->fd = -1;
        v->next = plg_mono_ms() + 5000;
    }
}

/* {"devices": [{device}, ...]}: a device is an object at depth 3. Kept without the spaces and
 * line breaks between its parts, as plg_json_str() wants it. */
PLG_FN void inv_char(inv_t *v, char c, void (*device)(const char *dev, const char *cfg)) {
    if (v->hdr < sizeof(v->head) - 1) v->head[v->hdr++] = c;
    if (v->nl < 2) {
        if (c != '\r') v->nl = c == '\n' ? v->nl + 1 : 0;
        return;
    }
    if (!v->in_str && isspace((unsigned char)c)) return;
    int cfg = v->depth >= 4 && !v->skip, keep = v->depth == 3;
    if (v->in_str) {
        if (v->esc) v->esc = 0;
        else if (c == '\\') v->esc = 1;
        else if (c == '"') v->in_str = 0;
    } else if (c == '"') {
        v->in_str = 1;
    } else if (c == '{' || c == '[') {
        v->depth++;
        if (v->depth == 3) v->len = v->clen = 0;
#ifdef INV_INPUTS
        if (v->depth == 3) v->ilen = v->in_inputs = 0, v->inputs[0] = '\0';
#endif
        if (v->depth == 4) {
            size_t n = v->len;
            /* full: the device is dropped at its end anyway, and dev no longer ends in the key */
#ifdef INV_INPUTS
            v->in_inputs = c == '[' && n >= 9 && n < sizeof(v->dev) - 1 && memcmp(v->dev + n - 9, "\"inputs\":", 9) == 0;
#endif
            v->skip = n >= sizeof(v->dev) - 1 || !(c == '{' && n >= 9 && memcmp(v->dev + n - 9, "\"config\":", 9) == 0);
            keep = 1; /* the bracket itself, so that the next key follows a closed value */
        }
    } else if ((c == '}' || c == ']') && v->depth > 0) {
        v->depth--;
        if (v->depth == 3) v->skip = cfg = 0, keep = 1;
        if (v->depth == 2 && v->len < sizeof(v->dev) - 1 && v->clen < sizeof(v->cfg) - 1) {
            v->dev[v->len] = v->cfg[v->clen] = '\0';
            device(v->dev, v->cfg);
        } else if (v->depth == 2) {
            static int said; /* once: the list is read again every minute */
            if (!said) printf("[-] a device in the Hub's list is too large to read, skipped\n");
            said = 1;
        }
        if (v->depth == 0) v->ok = 1;
    }
    if (keep && v->len < sizeof(v->dev) - 1) v->dev[v->len++] = c;
    if (cfg && v->clen < sizeof(v->cfg) - 1) v->cfg[v->clen++] = c;
#ifdef INV_INPUTS /* a list too long is cut: the inputs past it have no name */
    if (v->in_inputs && v->depth >= 4 && v->ilen < sizeof(v->inputs) - 1) {
        v->inputs[v->ilen++] = c;
        v->inputs[v->ilen] = '\0';
    }
#endif
}

/* Goes on after poll() (POLLOUT until sent, then POLLIN), calling device for each device. 1 when
 * the whole list was read. After a failure next is soon: the Hub is starting or busy. */
PLG_FN int inv_step(inv_t *v, short revents, void (*device)(const char *dev, const char *cfg)) {
    /* HTTP/1.0: the answer is then never chunked */
    static const char get[] = "GET /api/inventory HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    int over = plg_mono_ms() >= v->deadline;
    if (!over && !revents) return 0;
    if (!over && !v->sent) { /* the request fits the empty send buffer */
        v->sent = send(v->fd, get, sizeof(get) - 1, MSG_NOSIGNAL) == (ssize_t)sizeof(get) - 1;
        if (v->sent) return 0;
        over = 1;
    }
    if (!over) {
        char buf[4096];
        ssize_t n = recv(v->fd, buf, sizeof(buf), 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
        for (ssize_t i = 0; i < n && !v->ok; i++) inv_char(v, buf[i], device);
        if (n > 0 && !v->ok) return 0;
    }
    close(v->fd);
    v->fd = -1;
    if (v->ok && v->hdr == sizeof(v->head) - 1 && strncmp(v->head + 8, " 200", 4) == 0) return 1;
    v->next = plg_mono_ms() + 5000;
    return 0;
}

/* ---- State reports ---- */

typedef struct {
    const char *id;            /* the Hub's device id */
    int available;             /* 0: only id counts */
    const char *power;         /* on, off */
    int volume, muted;         /* volume 0 to 100; -1 not known */
    const char *playing, *app; /* playing: playing, paused, idle. NULL or empty: not known */
} hub_state_t;

static char s_states[3900] __attribute__((unused));
static size_t s_states_len __attribute__((unused));

/* s as a JSON string, null when it is not known */
PLG_FN void hub_state_str(const char *s, char *out, size_t out_sz) {
    char esc[40];
    plg_json_escape(s ? s : "", esc, sizeof(esc));
    snprintf(out, out_sz, esc[0] ? "\"%s\"" : "null", esc);
}

/* Adds a device to the next report. Every device goes into each one: the Hub takes one left out
 * as unknown. */
PLG_FN void hub_state_add(const hub_state_t *d) {
    char id[140], one[420], vol[16] = "null", power[44], playing[44], app[44];
    plg_json_escape(d->id, id, sizeof(id));
    hub_state_str(d->available ? d->power : "unknown", power, sizeof(power));
    hub_state_str(d->available ? d->playing : NULL, playing, sizeof(playing));
    hub_state_str(d->available ? d->app : NULL, app, sizeof(app));
    if (d->available && d->volume >= 0) snprintf(vol, sizeof(vol), "%d.%02d", d->volume / 100, d->volume % 100);
    int n = snprintf(one, sizeof(one), "%s{\"device\":\"%s\",\"available\":%s,\"power\":%s,\"input\":null,"
                     "\"volume\":%s,\"muted\":%s,\"playing\":%s,\"app\":%s}", s_states_len ? "," : "", id,
                     d->available ? "true" : "false", power, vol,
                     !d->available || d->muted < 0 ? "null" : d->muted ? "true" : "false", playing, app);
    if (n < 0 || (size_t)n >= sizeof(one) || s_states_len + (size_t)n + 1 > sizeof(s_states)) return;
    memcpy(s_states + s_states_len, one, (size_t)n + 1);
    s_states_len += (size_t)n;
}

/* Sends what was added, and starts the next report empty */
PLG_FN void hub_state_send(int fd, const char *plugin_id) {
    static uint64_t session, seq;
    char all[sizeof(s_states) + 2];
    if (!session) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        session = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    snprintf(all, sizeof(all), "[%s]", s_states_len ? s_states : "");
    s_states_len = 0;
    plg_state_send(fd, plugin_id, session, ++seq, all);
}

#endif
