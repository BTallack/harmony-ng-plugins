/* Eversolo streamers (DMP-A6, DMP-A8 Gen 2, DMP-A10, ...) over their local HTTP API (port 9529): power on by
 * Wake-on-LAN, power off, play, pause, skip, volume keys, mute, inputs, screen, navigation keys, and
 * the device's state for the Hub.
 *
 * Transport: the device answers with a status line, no headers and no length, and closes the
 * connection, so every request is a connection of its own and an answer cut short shows only in its
 * JSON. HTTP 200 also comes with an error in the JSON "status".
 *
 * Volume: only the device's own volume keys are sent, never a volume value. A device with a locked
 * (fixed) volume gets none. With max_volume set the volume is read before every step up, and an
 * unknown volume stops the step.
 *
 * State (docs/API.md 13.4): getState every STATE_POLL_MS. A track change passes through "idle" for a
 * second or two, so idle is reported once it lasted IDLE_MS. An Eversolo that is off does not answer
 * at all, like one without a network: it is reported unavailable. */
#include "plugin.h"
#include "hub_devices.h"
#include "wol.h"

#define ID "eversolo"
#define EV_PORT 9529
#ifndef EV_WOL_PORT
#define EV_WOL_PORT WOL_PORT
#endif
#ifndef EV_BCAST
#define EV_BCAST "255.255.255.255"
#endif
#ifndef CONNECT_MS
#define CONNECT_MS 500 /* off is a normal state here: a device that is off must not hold up the keys */
#endif
#ifndef ANSWER_MS
#define ANSWER_MS 1500
#endif
#ifndef STATE_POLL_MS
#define STATE_POLL_MS 4000
#endif
#ifndef INPUT_POLL_MS
#define INPUT_POLL_MS 30000 /* the input is also read when getState names another one, and after a switch */
#endif
#ifndef OFFLINE_POLL_MS
#define OFFLINE_POLL_MS 30000
#endif
#ifndef OFFLINE_FAST_MS
#define OFFLINE_FAST_MS 5000 /* for OFFLINE_FAST_FOR_MS after it went away or was woken */
#endif
#define OFFLINE_FAST_FOR_MS 60000
#ifndef RETRY_MS
#define RETRY_MS 1000
#endif
#ifndef IDLE_MS
#define IDLE_MS 3000
#endif
#ifndef WAKE_MS
#define WAKE_MS 60000 /* an input chosen this soon after PowerOn waits for the device (it starts in 15 to 40 s) */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef FAIL_FAST_MS
#define FAIL_FAST_MS 3000
#endif
#define REPORT_GAP_MS 2000
#ifndef AFTER_CMD_MS
#define AFTER_CMD_MS 800
#endif
#define VOLUME_FRESH_MS 3000
#ifndef VOLUME_GAP_MS
#define VOLUME_GAP_MS 100 /* at most one volume key in this time while the key is held */
#endif
#define LOOKUP_MS 500
#define LOOKUP_RETRY_MS 5000
#define DNS_MAX_AGE_MS 300000
#define MAX_DEVS 6
#define RESP_SZ 16384

#define MUSIC "/ZidooMusicControl/v2/"
#define KEY "/ZidooControlCenter/RemoteControl/sendkey?key="
#define VOLUME_KEY "/ControlCenter/RemoteControl/sendkey?key="
#define INTERNAL "XMOS" /* the tag of the internal player on every model */

/* EV_TEXT: HTTP 200 without whole JSON (enough for a command); EV_SILENT: sent, no answer;
 * EV_STARTING: the web server answers, the player behind it does not yet */
enum { EV_OK = 0, EV_OFFLINE = -1, EV_SILENT = -2, EV_REFUSED = -3, EV_TEXT = -4, EV_STARTING = -5 };
#define NOT_READY 803 /* the JSON "status" while the device starts */
enum { RAW_UNKNOWN = -1, RAW_IDLE = 0, RAW_PLAYING = 3, RAW_PAUSED = 4 };

typedef struct {
    char id[64], host[64], mac[24];
    int port;
    int report; /* in the Hub's list with state source "plugin" */
    char ip[16];
    uint64_t dns_until, conn_fail_at;
    int dns_failed;
    /* state */
    int known, available, missed;
    int raw, volume, muted, locked; /* -1: not known; volume 0 to 100 */
    const char *playing;
    uint64_t idle_since, offline_at, status_at, next_poll, input_at, volume_at;
    char state_tag[40], input_tag[32], input_name[33], app[33];
    int mac_learned;
    /* what a command still waits for */
    int want_mute, tries;
    int want_play;
    uint64_t play_until, wake_until;
    char want_input[64], held_input[64];
    int input_tries;
} edev_t;

static edev_t s_devs[MAX_DEVS];
static int s_ndevs;
static int s_inv_ok, s_dirty, s_reported;
static uint64_t s_last_report_ms;
static const char *s_why = "";

/* ---- HTTP ---- */

static int dev_ip(edev_t *d) {
    uint64_t now = plg_mono_ms();
    if (now < d->dns_until) return d->ip[0] ? 0 : -1;
    char ip[16];
    if (plg_lookup(d->host, ip, LOOKUP_MS) == 0) {
        snprintf(d->ip, sizeof(d->ip), "%s", ip);
        d->dns_until = now + DNS_MAX_AGE_MS;
        d->dns_failed = 0;
    } else {
        if (!d->dns_failed) printf("[-] " ID ": %s: no address found%s\n", d->host, d->ip[0] ? ", keeping the last one" : "");
        d->dns_failed = 1;
        d->dns_until = now + LOOKUP_RETRY_MS;
    }
    return d->ip[0] ? 0 : -1;
}

/* GET path, the body into resp. EV_OK only for a whole JSON answer to HTTP 200. Never sent twice:
 * the device may have acted on a request it did not answer. */
static int ev_get(edev_t *d, const char *path, char *resp, size_t resp_sz) {
    char req[400];
    resp[0] = '\0';
    int fd = dev_ip(d) == 0 ? plg_tcp_connect(d->ip, d->port, CONNECT_MS) : -1;
    d->conn_fail_at = fd < 0 ? plg_mono_ms() : 0;
    if (fd < 0) return EV_OFFLINE;
    struct timeval tv = {.tv_sec = ANSWER_MS / 1000, .tv_usec = (ANSWER_MS % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\nConnection: close\r\n\r\n",
                     path, d->host, d->port);
    if (n <= 0 || (size_t)n >= sizeof(req) || plg_send_all(fd, req, (size_t)n) != 0) {
        close(fd);
        return EV_SILENT;
    }
    size_t got = 0;
    uint64_t end = plg_mono_ms() + ANSWER_MS;
    while (got + 1 < resp_sz && plg_mono_ms() < end) {
        ssize_t r = recv(fd, resp + got, resp_sz - 1 - got, 0);
        if (r < 0 && errno == EINTR && plg_running) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    resp[got] = '\0';
    char *body = strstr(resp, "\r\n\r\n");
    if (strncmp(resp, "HTTP/1.", 7) != 0 || !body) {
        resp[0] = '\0';
        return EV_SILENT;
    }
    int code = atoi(resp + 9);
    body += 4;
    size_t len = strlen(body);
    memmove(resp, body, len + 1);
    while (len && isspace((unsigned char)resp[len - 1])) resp[--len] = '\0';
    if (code != 200) return EV_REFUSED;
    return len && resp[0] == '{' && resp[len - 1] == '}' ? EV_OK : EV_TEXT;
}

/* An answer with a "status" of its own as the first key: anything but 200 is an error */
static int answer_rc(const char *resp) {
    long status = plg_prefix(resp, "{\"status\":") ? plg_json_int(resp, "status", 0) : 200;
    return status == 200 ? EV_OK : status == NOT_READY ? EV_STARTING : EV_REFUSED;
}

static const char *why(int rc) {
    return rc == EV_OK ? "" : rc == EV_OFFLINE ? "offline" : rc == EV_SILENT ? "the device did not answer"
           : rc == EV_TEXT ? "the answer was cut short" : rc == EV_STARTING ? "the device is still starting"
           : "the device refused";
}

static int ev_cmd(edev_t *d, const char *path) {
    char resp[1024];
    int rc = ev_get(d, path, resp, sizeof(resp));
    if (rc == EV_TEXT) rc = EV_OK;
    if (rc == EV_OK) rc = answer_rc(resp);
    printf("[%c] " ID ": %s %s%s%s\n", rc == EV_OK ? '+' : '-', d->host, path, rc == EV_OK ? "" : ": ", why(rc));
    s_why = why(rc);
    return rc;
}

/* ---- Inputs ---- */

typedef struct {
    char tag[32], name[64];
    int index;
} input_t;

/* The next {...} of an array into out; quotes may hold any bracket. 0 at the end of the array. */
static int next_item(const char **p, char *out, size_t out_sz) {
    const char *s = *p;
    while (*s && *s != '{' && *s != ']') s++;
    if (*s != '{') return 0;
    size_t o = 0;
    int in_str = 0;
    for (; *s; s++) {
        if (o + 1 < out_sz) out[o++] = *s;
        if (in_str && *s == '\\' && s[1]) {
            s++;
            if (o + 1 < out_sz) out[o++] = *s;
        } else if (*s == '"') {
            in_str = !in_str;
        } else if (*s == '}' && !in_str) {
            out[o] = '\0';
            *p = s + 1;
            return 1;
        }
    }
    return 0;
}

static const char *input_items(const char *list) {
    const char *p = strstr(list, "\"inputData\":[");
    return p ? p + 13 : "";
}

static int next_input(const char **p, input_t *in, int pos) {
    char item[768];
    if (!next_item(p, item, sizeof(item))) return 0;
    plg_json_str(item, "tag", in->tag, sizeof(in->tag));
    plg_json_str(item, "name", in->name, sizeof(in->name));
    in->index = (int)plg_json_num(item, "index", pos, 0, 99);
    return 1;
}

/* s as the Hub takes it: whole UTF-8 characters, no control characters */
static void set_text(char *out, size_t out_sz, const char *s) {
    size_t o = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s, c1 = (unsigned char)s[1];
        size_t n = c < 0x80 ? 1 : c < 0xC2 || c > 0xF4 ? 0 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        for (size_t i = 1; i < n; i++)
            if (((unsigned char)s[i] & 0xC0) != 0x80) n = 0;
        /* an overlong form, a surrogate, a code past U+10FFFF */
        if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0) || (c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) n = 0;
        if (!n || c < 0x20 || c == 0x7F || (c == 0xC2 && c1 < 0xA0)) {
            s += n ? n : 1;
            continue;
        }
        if (o + n >= out_sz) break;
        memcpy(out + o, s, n);
        o += n;
        s += n;
    }
    out[o] = '\0';
}

static char s_list[RESP_SZ];

static int read_list(edev_t *d) {
    int rc = ev_get(d, MUSIC "getInputAndOutputList", s_list, sizeof(s_list));
    return rc == EV_OK ? answer_rc(s_list) : rc;
}

/* The input in use, from s_list */
static void set_input(edev_t *d) {
    long cur = plg_json_num(s_list, "inputIndex", -1, 0, 99);
    const char *p = input_items(s_list);
    input_t in;
    d->input_tag[0] = d->input_name[0] = '\0';
    for (int pos = 0; next_input(&p, &in, pos); pos++) {
        if (in.index != cur) continue;
        snprintf(d->input_tag, sizeof(d->input_tag), "%s", in.tag);
        set_text(d->input_name, sizeof(d->input_name), in.name);
        break;
    }
    d->input_at = plg_mono_ms();
}

/* The input with this tag, or with this name, from s_list */
static int find_input(input_t *in, const char *wanted, int by_name) {
    const char *p = input_items(s_list);
    for (int pos = 0; next_input(&p, in, pos); pos++)
        if (in->tag[0] && plg_streq(by_name ? in->name : in->tag, wanted)) return 1;
    return 0;
}

/* Switches to the input with this tag or name, unless it is the one in use: switching to the
 * internal player again would pause it */
static int input(edev_t *d, const char *wanted, int again) {
    int rc = read_list(d);
    if (rc != EV_OK) {
        s_why = why(rc);
        return rc;
    }
    set_input(d);
    input_t in;
    /* tags first: a name is the user's choice and can be the tag of another input */
    if (find_input(&in, wanted, 0) || find_input(&in, wanted, 1)) {
        d->want_input[0] = '\0';
        if (strcmp(in.tag, d->input_tag) == 0) return EV_OK;
        char path[200], tag[100];
        size_t o = 0;
        for (const unsigned char *s = (const unsigned char *)in.tag; *s && o + 4 < sizeof(tag); s++)
            o += (size_t)snprintf(tag + o, sizeof(tag) - o, isalnum(*s) || strchr("_-.", *s) ? "%c" : "%%%02X", *s);
        snprintf(path, sizeof(path), MUSIC "setInputList?tag=%s&index=%d", tag, in.index);
        rc = ev_cmd(d, path);
        if (rc == EV_OK && !again) {
            snprintf(d->want_input, sizeof(d->want_input), "%s", in.tag);
            d->input_tries = 1;
        }
        return rc;
    }
    s_why = "this device has no such input";
    printf("[-] " ID ": %s has no input %s\n", d->host, wanted);
    return EV_REFUSED;
}

/* ---- State ---- */

static int external(const char *tag) {
    return tag[0] && strcmp(tag, INTERNAL) != 0;
}

static void learn_mac(edev_t *d, const char *resp) {
    char v[32], path[200], text[18];
    unsigned char mac[6];
    if (d->mac_learned) return;
    plg_json_str(resp, "net_mac", v, sizeof(v));
    if (wol_parse_mac(v, mac) != 0) return;
    wol_format_mac(mac, text);
    wol_mac_path(plg_data_dir(ID), d->host, path, sizeof(path));
    d->mac_learned = plg_write_file(path, text, 0600) == 0;
}

static void forget_state(edev_t *d) {
    d->raw = d->volume = d->muted = d->locked = -1;
    d->playing = NULL;
    d->idle_since = d->input_at = 0;
    d->state_tag[0] = d->input_tag[0] = d->input_name[0] = d->app[0] = '\0';
}

static int json_bool(const char *buf, const char *key) {
    char v[8];
    plg_json_str(buf, key, v, sizeof(v));
    return strcmp(v, "true") == 0 ? 1 : strcmp(v, "false") == 0 ? 0 : -1;
}

/* A short idle after playing is a track change: the last state stays until it lasted IDLE_MS */
static void set_playing(edev_t *d, uint64_t now) {
    if (external(d->input_tag)) {
        d->playing = NULL; /* the player's state says nothing about an external input */
        d->idle_since = 0;
        return;
    }
    if (d->raw != RAW_IDLE) {
        d->idle_since = 0;
        d->playing = d->raw == RAW_PLAYING ? "playing" : d->raw == RAW_PAUSED ? "paused" : NULL;
        return;
    }
    if (d->playing && strcmp(d->playing, "idle") != 0) {
        if (!d->idle_since) d->idle_since = now;
        if (now - d->idle_since < IDLE_MS) return;
    }
    d->idle_since = 0;
    d->playing = "idle";
}

static int read_status(edev_t *d) {
    static char resp[RESP_SZ];
    edev_t old = *d;
    int rc = ev_get(d, MUSIC "getState", resp, sizeof(resp));
    const char *vol = strstr(resp, "\"volumeData\":{");
    if (rc == EV_OK && (!vol || plg_json_int(resp, "state", -1) < 0)) rc = answer_rc(resp) == EV_STARTING ? EV_STARTING : EV_REFUSED;
    if (rc != EV_OK && d->available && ++d->missed < 2) {
        printf("[-] " ID ": %s missed a status read, trying again\n", d->host);
        return rc;
    }
    uint64_t now = plg_mono_ms();
    d->known = 1;
    d->status_at = now;
    if (rc != EV_OK) {
        if (old.available || !old.known) {
            d->offline_at = now;
            printf("[-] " ID ": %s: %s\n", d->host, why(rc));
        }
        d->available = 0;
        forget_state(d);
    } else {
        d->available = 1;
        d->missed = 0;
        d->raw = (int)plg_json_int(resp, "state", RAW_UNKNOWN);
        long max = plg_json_int(vol, "maxVolume", 0), cur = plg_json_int(vol, "currenttVolume", -1); /* sic */
        d->volume = max > 0 && cur >= 0 && cur <= max ? (int)((cur * 100 + max / 2) / max) : -1;
        d->muted = json_bool(vol, "isMute");
        d->locked = json_bool(vol, "isLock");
        char tag[40], type[64];
        plg_json_str(vol, "intputTag", tag, sizeof(tag)); /* sic */
        if (strcmp(tag, d->state_tag) != 0 || !d->input_at || now - d->input_at >= INPUT_POLL_MS || d->want_input[0]) {
            snprintf(d->state_tag, sizeof(d->state_tag), "%s", tag);
            if (read_list(d) == EV_OK) set_input(d);
        }
        plg_json_str(resp, "playTypeSubtitle", type, sizeof(type));
        if (!d->input_tag[0] || external(d->input_tag))
            snprintf(d->app, sizeof(d->app), "%s", d->input_name);
        else
            set_text(d->app, sizeof(d->app), strcmp(type, "LOCAL") == 0 ? "Local" : type);
        set_playing(d, now);
        learn_mac(d, resp);
        if (!old.available) printf("[*] " ID ": %s answers\n", d->host);
    }
    if (!old.known || old.available != d->available || old.volume != d->volume || old.muted != d->muted ||
        old.playing != d->playing || strcmp(old.app, d->app) != 0)
        s_dirty |= d->report;
    return rc;
}

static void report_states(int fd) {
    for (int i = 0; i < s_ndevs; i++) {
        const edev_t *d = &s_devs[i];
        if (d->report && d->known)
            hub_state_add(&(hub_state_t){d->id, d->available, "on", d->volume, d->muted, d->playing, d->app});
    }
    hub_state_send(fd, ID);
    s_last_report_ms = plg_mono_ms();
    s_dirty = 0;
    s_reported = 1;
}

static void flush_states(int fd) {
    uint64_t since = plg_mono_ms() - s_last_report_ms;
    int any = 0;
    for (int i = 0; i < s_ndevs; i++) any |= s_devs[i].report;
    if ((s_dirty && since >= REPORT_GAP_MS) || ((any || s_reported) && since >= HEARTBEAT_MS)) report_states(fd);
}

static int waiting(const edev_t *d) {
    return d->want_mute >= 0 || d->want_input[0] || d->held_input[0] || d->play_until;
}

/* What a command still waits for, after a state read. The device can answer 200 to a mute or an input
 * and not do it: each is sent once more, then given up. */
static void finish_commands(edev_t *d) {
    uint64_t now = plg_mono_ms();
    if (d->held_input[0]) {
        if (d->available && !d->missed) {
            int rc = input(d, d->held_input, 0);
            if (rc == EV_OK || rc == EV_REFUSED || now >= d->wake_until) d->held_input[0] = '\0';
            return;
        }
        if (now >= d->wake_until) {
            printf("[-] " ID ": %s did not start: input %s dropped\n", d->host, d->held_input);
            d->held_input[0] = '\0';
        }
    }
    if (!d->available) {
        if (d->known) {
            d->want_mute = -1;
            d->want_input[0] = '\0';
            d->play_until = 0;
        }
        return;
    }
    if (d->missed) return;
    /* the toggle would start the internal player behind an external input */
    if (external(d->input_tag) || external(d->want_input)) d->play_until = 0;
    if (d->play_until && (d->raw != RAW_IDLE || now >= d->play_until)) {
        d->play_until = 0;
        if (d->want_play ? d->raw == RAW_PAUSED || d->raw == RAW_IDLE : d->raw == RAW_PLAYING) ev_cmd(d, MUSIC "playOrPause");
    }
    if (d->want_mute >= 0) {
        if (d->muted == d->want_mute || d->muted < 0) {
            d->want_mute = -1;
        } else if (d->tries-- > 0) {
            ev_cmd(d, d->want_mute ? MUSIC "setMuteVolume?isMute=1" : MUSIC "setMuteVolume?isMute=0");
        } else {
            printf("[-] " ID ": %s stays %s\n", d->host, d->muted == 1 ? "muted" : "unmuted");
            d->want_mute = -1;
        }
    }
    if (d->want_input[0]) {
        if (strcmp(d->input_tag, d->want_input) == 0) {
            d->want_input[0] = '\0';
        } else if (d->input_tries-- > 0) {
            char wanted[64];
            snprintf(wanted, sizeof(wanted), "%s", d->want_input);
            input(d, wanted, 1);
            snprintf(d->want_input, sizeof(d->want_input), "%s", wanted);
        } else {
            printf("[-] " ID ": %s did not switch to %s\n", d->host, d->want_input);
            d->want_input[0] = '\0';
        }
    }
}

/* One device whose read is due, per call */
static void poll_states(void) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        edev_t *d = &s_devs[i];
        if ((!d->report && !waiting(d)) || now < d->next_poll) continue;
        read_status(d);
        finish_commands(d);
        uint64_t t = plg_mono_ms();
        d->next_poll = t + (!d->available ? t - d->offline_at < OFFLINE_FAST_FOR_MS ? OFFLINE_FAST_MS : OFFLINE_POLL_MS
                            : waiting(d) ? AFTER_CMD_MS
                            : d->missed || d->idle_since ? RETRY_MS : STATE_POLL_MS);
        return;
    }
}

/* ---- Devices ---- */

static edev_t *find_dev(const char *id) {
    for (int i = 0; i < s_ndevs; i++)
        if (strcmp(s_devs[i].id, id) == 0) return &s_devs[i];
    return NULL;
}

static void init_dev(edev_t *d, const char *id, const char *host, int port) {
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s", id);
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = port;
    d->want_mute = -1;
    forget_state(d);
}

/* The device with this id at this address; what is known of another address is dropped */
static edev_t *get_dev(const char *id, const char *host, int port, const char *mac) {
    edev_t *d = find_dev(id);
    if (!d && s_ndevs == MAX_DEVS) {
        for (int i = 0; i < s_ndevs && !d; i++)
            if (!s_devs[i].report) d = &s_devs[i];
        if (!d) return NULL;
        init_dev(d, id, host, port);
    } else if (!d) {
        d = &s_devs[s_ndevs++];
        init_dev(d, id, host, port);
    } else if (strcmp(d->host, host) != 0 || d->port != port) {
        int report = d->report;
        init_dev(d, id, host, port);
        d->report = report;
    }
    snprintf(d->mac, sizeof(d->mac), "%s", mac);
    return d;
}

static inv_t s_inv = {.fd = -1};
static struct {
    char id[64], host[64], mac[24];
    int port;
} s_found[MAX_DEVS];
static int s_nfound, s_nover, s_nover_logged;

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    if (s_nfound == MAX_DEVS) {
        s_nover++;
        return;
    }
    plg_json_str(dev, "id", s_found[s_nfound].id, sizeof(s_found[0].id));
    plg_json_str(cfg, "host", s_found[s_nfound].host, sizeof(s_found[0].host));
    if (!s_found[s_nfound].id[0] || !plg_host_name_ok(s_found[s_nfound].host)) return;
    plg_json_str(cfg, "mac", s_found[s_nfound].mac, sizeof(s_found[0].mac));
    s_found[s_nfound].port = (int)plg_json_num(cfg, "port", EV_PORT, 1, 65535);
    s_nfound++;
}

static void inv_done(void) {
    int before = 0, after = 0;
    for (int i = 0; i < s_ndevs; i++) {
        before += s_devs[i].report;
        s_devs[i].report = 0;
    }
    /* the devices held already first, so that a new one never takes the place of one of them */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < s_nfound; i++) {
            if ((find_dev(s_found[i].id) != NULL) != (pass == 0)) continue;
            edev_t *d = get_dev(s_found[i].id, s_found[i].host, s_found[i].port, s_found[i].mac);
            if (!d) continue;
            d->report = 1;
            after++;
        }
    }
    if (!s_inv_ok || before != after) {
        printf("[*] " ID ": reporting the state of %d device(s)\n", after);
        s_dirty = 1;
    }
    if (s_nover && s_nover != s_nover_logged)
        printf("[-] " ID ": %d more device(s) have the plugin as state source: not reported (%d at most)\n", s_nover, MAX_DEVS);
    s_nover_logged = s_nover;
    s_inv_ok = 1;
}

/* ---- Commands ---- */

typedef struct {
    const char *name, *value;
} map_t;

static const map_t s_inputs[] = {
    {"InputInternal", INTERNAL}, {"InputBluetooth", "BT"},  {"InputUsb", "USB"},     {"InputOptical", "SPDIF"},
    {"InputCoax", "RCA"},        {"InputArc", "EARC"},      {"InputOptical2", "SPDIF1"}, {"InputCoax2", "RCA0"},
    {"InputRca", "RCA_A"},       {"InputRca2", "RCA_A2"},   {"InputXlr", "XLR_A"},
};

static const map_t s_paths[] = {
    {"Next", MUSIC "playNext"},            {"Previous", MUSIC "playLast"},
    {"SkipForward", MUSIC "playNext"},     {"SkipBackward", MUSIC "playLast"},
    {"ScreenOn", KEY "Key.Screen.ON"},     {"ScreenOff", KEY "Key.Screen.OFF"},
    {"Select", KEY "Key.Ok"},
    {"Back", KEY "Key.Back"},              {"Home", KEY "Key.Home"},
    {"Menu", KEY "Key.Menu"},              {"Info", KEY "Key.Info"},
    {"Reboot", MUSIC "setPowerOption?tag=reboot"},
};

static const map_t s_held[] = {
    {"DirectionUp", KEY "Key.Up"}, {"DirectionDown", KEY "Key.Down"},
    {"DirectionLeft", KEY "Key.Left"}, {"DirectionRight", KEY "Key.Right"},
};

static const char *lookup(const map_t *map, size_t n, const char *name) {
    for (size_t i = 0; i < n; i++)
        if (plg_streq(map[i].name, name)) return map[i].value;
    return NULL;
}
#define LOOKUP(map, name) lookup(map, sizeof(map) / sizeof(map[0]), name)

static int volume(edev_t *d, const plg_msg_t *m, const char *buf, int up) {
    uint64_t now = plg_mono_ms();
    if (m->is_repeat && now - d->volume_at < VOLUME_GAP_MS) return EV_OK;
    int max = (int)plg_json_num(buf, "max_volume", 100, 0, 100), capped = up && max < 100;
    if (capped || !d->available || now - d->status_at > VOLUME_FRESH_MS) {
        int rc = read_status(d);
        if (rc != EV_OK) {
            s_why = why(rc);
            return rc;
        }
    }
    if (d->locked == 1) {
        s_why = "the volume is locked on the device";
        return EV_REFUSED;
    }
    if (capped && d->volume < 0) {
        s_why = "the volume is not known, so max_volume cannot be kept";
        return EV_REFUSED;
    }
    if (capped && d->volume >= max) return EV_OK;
    d->volume_at = now;
    return ev_cmd(d, up ? VOLUME_KEY "Key.VolumeUp" : VOLUME_KEY "Key.VolumeDown");
}

static int mute(edev_t *d, int on) {
    int rc = ev_cmd(d, on ? MUSIC "setMuteVolume?isMute=1" : MUSIC "setMuteVolume?isMute=0");
    d->want_mute = rc == EV_OK ? on : -1;
    d->tries = 1;
    return rc;
}

/* The API has only a play / pause toggle: the state read just before says whether it is due. Idle can be
 * the gap between two tracks, unless the device is known to be stopped: then the next track or IDLE_MS
 * decides. */
static int play(edev_t *d, int on) {
    int stopped = d->report && d->playing && strcmp(d->playing, "idle") == 0;
    int rc = read_status(d);
    d->play_until = 0;
    if (rc != EV_OK) {
        s_why = why(rc);
        return rc;
    }
    if (d->raw != RAW_IDLE && d->raw != RAW_PLAYING && d->raw != RAW_PAUSED) {
        s_why = "the device's state is not known";
        return EV_REFUSED;
    }
    if (d->raw == RAW_IDLE && !stopped && !external(d->input_tag)) {
        d->want_play = on;
        d->play_until = plg_mono_ms() + IDLE_MS;
        return EV_OK;
    }
    return (d->raw == RAW_PLAYING) == on || (!on && d->raw == RAW_IDLE) ? EV_OK : ev_cmd(d, MUSIC "playOrPause");
}

static int power_on(edev_t *d) {
    const char *dir = plg_data_dir(ID);
    int sent = wol_wake(dir, d->host, d->mac, EV_BCAST, EV_WOL_PORT) == 0;
    /* a broadcast stays in the Hub's own network; the device's address also reaches another VLAN */
    if (dev_ip(d) == 0) sent |= wol_wake(dir, d->host, d->mac, d->ip, EV_WOL_PORT) == 0;
    if (!sent) {
        s_why = "no MAC address: press Check while the device is on, or enter it";
        printf("[-] " ID ": %s: %s\n", d->host, s_why);
        return EV_REFUSED;
    }
    d->wake_until = d->offline_at = plg_mono_ms();
    d->wake_until += WAKE_MS;
    return EV_OK;
}

static void drop_waiting(edev_t *d) {
    d->want_mute = -1;
    d->want_input[0] = d->held_input[0] = '\0';
    d->play_until = d->wake_until = 0;
}

static void check(const plg_msg_t *m, const char *buf) {
    char resp[4096], msg[420], name[64], model[32], fw[32], v[32], cfg[64] = "", macs[18];
    unsigned char mac[6];
    if (!plg_host_name_ok(m->host)) {
        plg_status(ID, 0, "start_pair", "error", "Enter the device's IP address or host name", "");
        return;
    }
    edev_t t;
    init_dev(&t, "check", m->host, (int)plg_json_num(buf, "port", EV_PORT, 1, 65535));
    int rc = ev_get(&t, "/ZidooControlCenter/getModel", resp, sizeof(resp));
    if (rc == EV_OK) rc = answer_rc(resp);
    plg_json_str(resp, "model", model, sizeof(model));
    if (rc != EV_OK || !model[0]) {
        if (!t.ip[0]) snprintf(msg, sizeof(msg), "No address found for %s", m->host);
        else if (rc == EV_OFFLINE)
            snprintf(msg, sizeof(msg), "Nothing answers on %s port %d. Is the device on?", m->host, t.port);
        else if (rc == EV_STARTING || rc == EV_SILENT)
            snprintf(msg, sizeof(msg), "%s port %d: %s", m->host, t.port, why(rc));
        else snprintf(msg, sizeof(msg), "%s port %d answers, but not as an Eversolo", m->host, t.port);
        plg_status(ID, 0, "start_pair", "error", msg, "");
        return;
    }
    plg_json_str(resp, "deviceName", name, sizeof(name));
    plg_json_str(resp, "firmware", fw, sizeof(fw));
    plg_json_str(resp, "net_mac", v, sizeof(v));
    int n = snprintf(msg, sizeof(msg), "Found %s (%s, firmware %s)", name[0] ? name : model, model, fw[0] ? fw : "?");
    if (wol_parse_mac(v, mac) == 0) {
        wol_format_mac(mac, macs);
        snprintf(cfg, sizeof(cfg), "\"mac\": \"%s\"", macs);
    }
    if (read_list(&t) == EV_OK) {
        const char *p = input_items(s_list);
        input_t in;
        for (int pos = 0; next_input(&p, &in, pos) && (size_t)n + sizeof(in.name) + 14 < sizeof(msg); pos++)
            n += snprintf(msg + n, sizeof(msg) - (size_t)n, "%s%s", pos ? ", " : ". Inputs: ", in.name);
    }
    plg_status(ID, 1, "start_pair", "done", msg, cfg);
}

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    char mac[24];
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        check(&m, buf);
        return;
    }
    if (m.stale || m.is_release || !m.command[0] || !m.host[0]) return;
    const char *c = m.command, *path, *tag = LOOKUP(s_inputs, c);
    int up = plg_streq(c, "VolumeUp"), vol = up || plg_streq(c, "VolumeDown");
    if (m.is_repeat && !vol && !LOOKUP(s_held, c)) return;
    if (!plg_host_name_ok(m.host)) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "bad host");
        return;
    }
    plg_json_str(buf, "mac", mac, sizeof(mac));
    edev_t *d = get_dev(m.device_id[0] ? m.device_id : m.host, m.host, (int)plg_json_num(buf, "port", EV_PORT, 1, 65535), mac);
    if (!d) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "too many devices");
        return;
    }
    if (!tag && plg_prefix(c, "Input:") && c[6]) tag = c + 6;
    uint64_t now = plg_mono_ms();
    int waking = now < d->wake_until, rc;
    s_why = "";
    if (plg_streq(c, "PowerOn")) {
        rc = power_on(d);
    } else if (tag && waking) {
        rc = d->available ? input(d, tag, 0) : EV_OFFLINE;
        d->held_input[0] = '\0';
        if (rc != EV_OK && rc != EV_REFUSED) {
            snprintf(d->held_input, sizeof(d->held_input), "%.63s", tag);
            printf("[*] " ID ": %s: input %s waits for the device to start\n", d->host, tag);
            rc = EV_OK;
        }
    } else if (d->conn_fail_at && now - d->conn_fail_at < FAIL_FAST_MS) {
        s_why = why(rc = EV_OFFLINE);
    } else if (vol) {
        rc = volume(d, &m, buf, up);
    } else if (plg_streq(c, "PowerOff")) {
        drop_waiting(d);
        rc = ev_cmd(d, MUSIC "setPowerOption?tag=poweroff");
        if (rc == EV_SILENT) rc = EV_OK; /* it may go before it answers */
    } else if (plg_streq(c, "MuteOn") || plg_streq(c, "MuteOff")) {
        rc = mute(d, plg_streq(c, "MuteOn"));
    } else if (plg_streq(c, "MuteToggle")) {
        if ((rc = read_status(d)) != EV_OK) {
            s_why = why(rc);
        } else if (d->muted < 0) {
            s_why = "the mute state is not known";
            rc = EV_REFUSED;
        } else {
            rc = mute(d, !d->muted);
        }
    } else if (plg_streq(c, "Play") || plg_streq(c, "Pause")) {
        rc = play(d, plg_streq(c, "Play"));
    } else if (tag) {
        rc = input(d, tag, 0);
    } else if (plg_streq(c, "PlayPause")) {
        d->play_until = 0;
        rc = ev_cmd(d, MUSIC "playOrPause");
    } else if ((path = LOOKUP(s_paths, c)) || (path = LOOKUP(s_held, c))) {
        rc = ev_cmd(d, path);
    } else {
        printf("[-] " ID ": unknown command %s\n", c);
        s_why = "unknown command";
        rc = EV_REFUSED;
    }
    if (rc == EV_OK) d->next_poll = plg_mono_ms() + AFTER_CMD_MS;
    if (!m.is_repeat) plg_reply(fd, &m, rc == EV_OK, rc == EV_OK ? "" : s_why);
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    /* no SA_RESTART: SIGTERM ends a network wait at once */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = plg_on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    char buf[4096];
    while (plg_running) {
        if (s_inv.fd < 0 && plg_mono_ms() >= s_inv.next) {
            s_nfound = s_nover = 0;
            inv_start(&s_inv);
        }
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}};
        int r = poll(p, 2, 250);
        if (r < 0 && errno != EINTR) break;
        if (r > 0 && (p[0].revents & POLLIN)) {
            ssize_t n;
            while (plg_running && (n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(fd, buf);
            }
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, r > 0 ? p[1].revents : 0, inv_device)) inv_done();
        if (plg_running) poll_states();
        if (plg_running) flush_states(fd);
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
