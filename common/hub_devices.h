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
 * shortcut: read every minute, so a changed setting takes up to that long; a plugin with the event
 * config_changed (events.h) can read at once, when plg_json_has(buf, "files", "devices")
 *
 * With #define HUB_INPUTS <function> before this file also the device's list of inputs (docs/API.md
 * 3.2), for a plugin that reports the input: inv_input() in the callback. The function says whether a
 * command of the plugin ("PLUGIN:<id>:<command>") selects an input: 1 or 0.
 *
 * With #define HUB_LINKS before this file also the devices that the user linked to it (3.12): v->links in
 * the callback holds their ids, each in quotes. And v->state = 1 after inv_start() reads the state of every
 * device instead (GET /api/device-state, 13.5): dev is then an entry of that list, without its "commands". */
#ifdef HUB_INPUTS
static int HUB_INPUTS(const char *cmd);
#endif
typedef struct {
    int fd; /* -1 when no read is in progress: start with {.fd = -1} */
    int sent, nl, depth, skip, in_str, esc, ok; /* nl: line ends in a row, 2 once the headers are over */
    size_t hdr, len, clen;
    uint64_t deadline, next; /* next: when to call inv_start again */
    char head[13], dev[4096], cfg[4096];
#ifdef HUB_INPUTS
    int list, n_in, n_cmd; /* list: 1 inside "inputs", 2 inside "commands" */
    size_t ilen;
    char item[400];
    struct { char name[64], cmd[64]; } in[16], cmd[24]; /* cmd: a command of the device that selects an input */
#endif
#ifdef HUB_LINKS
    int state, in_links;
    size_t llen;
    char links[400]; /* a longer list is cut: the last id then has no closing quote */
#endif
} inv_t;

#ifdef HUB_INPUTS
/* An entry of "inputs" or "commands" is complete */
PLG_FN void inv_item(inv_t *v) {
    char name[64], key[96];
    v->item[v->ilen < sizeof(v->item) ? v->ilen : sizeof(v->item) - 1] = '\0';
    plg_json_str(v->item, "name", name, sizeof(name));
    if (v->list == 1 && name[0] && v->n_in < (int)(sizeof(v->in) / sizeof(v->in[0]))) {
        snprintf(v->in[v->n_in].name, sizeof(v->in[0].name), "%s", name);
        plg_json_str(v->item, "command", v->in[v->n_in++].cmd, sizeof(v->in[0].cmd));
    }
    plg_json_str(v->item, "keyCode", key, sizeof(key));
    const char *c = v->list == 2 && plg_prefix(key, "PLUGIN:") ? strchr(key + 7, ':') : NULL;
    if (!c || !HUB_INPUTS(c + 1) || v->n_cmd == (int)(sizeof(v->cmd) / sizeof(v->cmd[0]))) return;
    snprintf(v->cmd[v->n_cmd].name, sizeof(v->cmd[0].name), "%s", name);
    snprintf(v->cmd[v->n_cmd++].cmd, sizeof(v->cmd[0].cmd), "%s", c + 1);
}

/* Input i of the device in the callback: its name, and the plugin's command behind it (else the name
 * of the command, e.g. of an infrared one). NULL after the last. */
PLG_FN const char *inv_input(const inv_t *v, int i, const char **cmd) {
    if (i >= v->n_in) return NULL;
    *cmd = v->in[i].cmd[0] ? v->in[i].cmd : v->in[i].name; /* without a command: reached through a menu */
    for (int k = 0; k < v->n_cmd; k++) {
        if (!plg_streq(v->cmd[k].name, *cmd)) continue;
        *cmd = v->cmd[k].cmd;
        break;
    }
    return v->in[i].name;
}
#endif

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
#ifdef HUB_INPUTS
    if (v->list && v->depth == 5 && v->ilen < sizeof(v->item) - 1) v->item[v->ilen++] = c;
#endif
#ifdef HUB_LINKS
    if (v->in_links && v->depth == 4 && c != ']' && v->llen < sizeof(v->links) - 1) {
        v->links[v->llen++] = c;
        v->links[v->llen] = '\0';
    }
#endif
    if (v->in_str) {
        if (v->esc) v->esc = 0;
        else if (c == '\\') v->esc = 1;
        else if (c == '"') v->in_str = 0;
    } else if (c == '"') {
        v->in_str = 1;
    } else if (c == '{' || c == '[') {
        v->depth++;
        if (v->depth == 3) v->len = v->clen = 0;
#ifdef HUB_INPUTS
        if (v->depth == 3) v->n_in = v->n_cmd = v->list = 0;
        if (v->depth == 4 && c == '[' && v->len < sizeof(v->dev) - 1) {
            v->list = v->len >= 9 && memcmp(v->dev + v->len - 9, "\"inputs\":", 9) == 0 ? 1 :
                      v->len >= 11 && memcmp(v->dev + v->len - 11, "\"commands\":", 11) == 0 ? 2 : 0;
        }
        if (v->depth == 5) v->ilen = 0;
#endif
#ifdef HUB_LINKS
        if (v->depth == 3) v->llen = 0, v->links[0] = '\0';
        if (v->depth == 4) v->in_links = c == '[' && v->len >= 16 && v->len < sizeof(v->dev) - 1 && memcmp(v->dev + v->len - 16, "\"linkedDevices\":", 16) == 0;
#endif
        if (v->depth == 4) {
            size_t n = v->len;
            /* full: the device is dropped at its end anyway, and dev no longer ends in the key */
            v->skip = n >= sizeof(v->dev) - 1 || !(c == '{' && n >= 9 && memcmp(v->dev + n - 9, "\"config\":", 9) == 0);
            keep = 1; /* the bracket itself, so that the next key follows a closed value */
        }
    } else if ((c == '}' || c == ']') && v->depth > 0) {
        v->depth--;
#ifdef HUB_INPUTS
        if (v->depth == 4 && v->list) inv_item(v);
        if (v->depth == 3) v->list = 0;
#endif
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
}

/* Goes on after poll() (POLLOUT until sent, then POLLIN), calling device for each device. 1 when
 * the whole list was read. After a failure next is soon: the Hub is starting or busy. */
PLG_FN int inv_step(inv_t *v, short revents, void (*device)(const char *dev, const char *cfg)) {
    /* HTTP/1.0: the answer is then never chunked */
    static const char get[] = "GET /api/inventory HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    int over = plg_mono_ms() >= v->deadline;
    if (!over && !revents) return 0;
    if (!over && !v->sent) { /* the request fits the empty send buffer */
#ifdef HUB_LINKS
        static const char st[] = "GET /api/device-state HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        if (v->state) v->sent = send(v->fd, st, sizeof(st) - 1, MSG_NOSIGNAL) == (ssize_t)sizeof(st) - 1;
        else
#endif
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
#ifdef HUB_INPUTS
    const char *input;         /* a name of the device's own list, when it has one. NULL or empty: not known */
#endif
} hub_state_t;

static char s_states[3900] __attribute__((unused));
static size_t s_states_len __attribute__((unused));

#ifdef HUB_INPUTS
#define HUB_STATE_SZ 560
#else
#define HUB_STATE_SZ 420
#endif

/* s as a JSON string, null when it is not known */
PLG_FN void hub_state_str(const char *s, char *out, size_t out_sz) {
    char esc[40];
    plg_json_escape(s ? s : "", esc, sizeof(esc));
    snprintf(out, out_sz, esc[0] ? "\"%s\"" : "null", esc);
}

/* Adds a device to the next report. Every device goes into each one: the Hub takes one left out
 * as unknown. */
PLG_FN void hub_state_add(const hub_state_t *d) {
    char id[140], one[HUB_STATE_SZ], vol[16] = "null", power[44], playing[44], app[44];
    plg_json_escape(d->id, id, sizeof(id));
    hub_state_str(d->available ? d->power : "unknown", power, sizeof(power));
    hub_state_str(d->available ? d->playing : NULL, playing, sizeof(playing));
    hub_state_str(d->available ? d->app : NULL, app, sizeof(app));
    if (d->available && d->volume >= 0) snprintf(vol, sizeof(vol), "%d.%02d", d->volume / 100, d->volume % 100);
#ifdef HUB_INPUTS
    char input[140] = "null", esc[136];
    plg_json_escape(d->available && d->input ? d->input : "", esc, sizeof(esc));
    if (esc[0]) snprintf(input, sizeof(input), "\"%s\"", esc);
#define HUB_INPUT_F "%s"
#define HUB_INPUT_V , input
#else
#define HUB_INPUT_F "null"
#define HUB_INPUT_V
#endif
    int n = snprintf(one, sizeof(one), "%s{\"device\":\"%s\",\"available\":%s,\"power\":%s,\"input\":" HUB_INPUT_F ","
                     "\"volume\":%s,\"muted\":%s,\"playing\":%s,\"app\":%s}", s_states_len ? "," : "", id,
                     d->available ? "true" : "false", power HUB_INPUT_V, vol,
                     !d->available || d->muted < 0 ? "null" : d->muted ? "true" : "false", playing, app);
    if (n < 0 || (size_t)n >= sizeof(one) || s_states_len + (size_t)n + 1 > sizeof(s_states)) return;
    memcpy(s_states + s_states_len, one, (size_t)n + 1);
    s_states_len += (size_t)n;
}

/* ---- Media fields (capability device_state_media, docs/API.md 13.4) ---- */

#define HUB_MEDIA_TEXT 127 /* the most bytes of title, artist and album */

typedef struct {
    const char *title, *artist, *album; /* as hub_media_text() leaves them; NULL or empty: not known */
    long elapsed, duration;             /* seconds; -1: not known */
} hub_media_t;

/* Whether the Hub's firmware has a capability (GET /api/status, its "capabilities" list): 1 yes,
 * 0 no, -1 no answer (the Hub is starting: ask again later). From loopback, so no token. Waits at
 * most HUB_CAP_WAIT_MS in all, also for a Hub that answers slowly a byte at a time. */
#ifndef HUB_CAP_WAIT_MS
#define HUB_CAP_WAIT_MS 3000
#endif
PLG_FN int hub_capability(const char *cap) {
    static const char get[] = "GET /api/status HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    static const char key[] = "\"capabilities\"";
    char want[72], buf[1024 + 72];
    int n = snprintf(want, sizeof(want), "\"%s\"", cap);
    if (n <= 2 || (size_t)n >= sizeof(want)) return 0;
    uint64_t until = plg_mono_ms() + HUB_CAP_WAIT_MS;
    int fd = plg_tcp_connect("127.0.0.1", HUB_API_PORT, 1000);
    if (fd < 0) return -1;
    struct timeval tv = {.tv_sec = 1}; /* each read, besides the time in all */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (plg_send_all(fd, get, sizeof(get) - 1) != 0) {
        close(fd);
        return -1;
    }
    size_t have = 0;
    int status = -1, in_list = 0, found = -1; /* found: 1 in the list, 0 the list ended without it */
    while (found < 0 && plg_mono_ms() < until) {
        ssize_t r = recv(fd, buf + have, sizeof(buf) - 1 - have, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            if (r == 0 && status == 1) found = 0; /* the whole answer, and no such name in it */
            break;
        }
        have += (size_t)r;
        buf[have] = '\0';
        if (status < 0) {
            if (have < 12) continue;
            status = strncmp(buf, "HTTP/1.", 7) == 0 && strncmp(buf + 8, " 200", 4) == 0;
            if (!status) break;
        }
        if (!in_list) {
            char *k = strstr(buf, key);
            if (k) {
                in_list = 1;
                have -= (size_t)(k - buf) + sizeof(key) - 1;
                memmove(buf, k + sizeof(key) - 1, have + 1);
            }
        }
        if (in_list) {
            /* only up to the list's end: a name contains no ']' */
            char *w = strstr(buf, want), *e = strchr(buf, ']');
            if (w && (!e || w < e)) found = 1;
            else if (e) found = 0;
        }
        /* the end only: a name (or the key) may be cut between two reads */
        size_t keep = (size_t)(in_list ? n : (int)sizeof(key)) - 1;
        if (found < 0 && have > keep) {
            memmove(buf, buf + have - keep, keep + 1);
            have = keep;
        }
    }
    close(fd);
    return status == 1 && found >= 0 ? found : -1;
}

/* The length of the UTF-8 character at s (1 to 4), 0 when it is not one: a broken or overlong
 * sequence, a surrogate, past U+10FFFF, or cut by the end of the string */
PLG_FN int hub_utf8_len(const unsigned char *s) {
    unsigned c = s[0];
    if (c < 0x80) return 1;
    int len = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    for (int i = 1; i < len; i++)
        if ((s[i] & 0xC0) != 0x80) return 0;
    if ((c == 0xE0 && s[1] < 0xA0) || (c == 0xED && s[1] >= 0xA0) || (c == 0xF0 && s[1] < 0x90) || (c == 0xF4 && s[1] >= 0x90))
        return 0;
    return len;
}

/* s as the Hub takes media text: UTF-8 without control characters (U+0000 to U+001F, U+007F to
 * U+009F), at most HUB_MEDIA_TEXT bytes, cut before a whole character. A broken sequence and a
 * control character become a space, spaces in a row one, and none are left at the ends. */
PLG_FN void hub_media_text(const char *s, char *out, size_t out_sz) {
    if (!out_sz) return;
    size_t o = 0, max = out_sz - 1 < HUB_MEDIA_TEXT ? out_sz - 1 : HUB_MEDIA_TEXT;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int len = hub_utf8_len(p);
        int ctl = len == 0 || p[0] < 0x20 || p[0] == 0x7F || (p[0] == 0xC2 && p[1] < 0xA0);
        if (ctl || p[0] == ' ') {
            if (o && out[o - 1] != ' ' && o < max) out[o++] = ' ';
            p += len ? len : 1;
            continue;
        }
        if (o + (size_t)len > max) break;
        memcpy(out + o, p, (size_t)len);
        o += (size_t)len;
        p += len;
    }
    while (o && out[o - 1] == ' ') o--;
    out[o] = '\0';
}

/* hub_state_add() with the media fields, always all five (null when not known, and for a device
 * that is not available). The fields are left out when they would leave less than keep_free bytes
 * for the devices still to come: their entries then still fit. */
PLG_FN void hub_state_add_media(const hub_state_t *d, const hub_media_t *m, size_t keep_free) {
    size_t at = s_states_len;
    hub_state_add(d);
    if (s_states_len == at) return; /* did not fit */
    const char *txt[3] = {m->title, m->artist, m->album};
    char str[3][2 * HUB_MEDIA_TEXT + 10], el[24] = "null", du[24] = "null", extra[900];
    for (int i = 0; i < 3; i++) {
        char esc[2 * HUB_MEDIA_TEXT + 8];
        plg_json_escape(d->available && txt[i] ? txt[i] : "", esc, sizeof(esc));
        snprintf(str[i], sizeof(str[i]), esc[0] ? "\"%s\"" : "null", esc);
    }
    if (d->available && m->elapsed >= 0) snprintf(el, sizeof(el), "%ld", m->elapsed);
    if (d->available && m->duration >= 0) snprintf(du, sizeof(du), "%ld", m->duration);
    int n = snprintf(extra, sizeof(extra), ",\"title\":%s,\"artist\":%s,\"album\":%s,\"elapsed\":%s,\"duration\":%s}",
                     str[0], str[1], str[2], el, du);
    /* in place of the entry's closing brace */
    if (n < 0 || (size_t)n >= sizeof(extra) || s_states_len - 1 + (size_t)n + 1 + keep_free > sizeof(s_states)) return;
    memcpy(s_states + s_states_len - 1, extra, (size_t)n + 1);
    s_states_len += (size_t)n - 1;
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
