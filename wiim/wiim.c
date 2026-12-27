/* WiiM and other LinkPlay streamers and speakers over their local HTTP API
 * (https://<host>/httpapi.asp?command=...): play, pause, skip, volume that steps while a key is
 * held, mute, presets, inputs, and the device's state for the Hub.
 *
 * Transport: WiiM firmware answers only HTTPS on port 443, with a certificate every LinkPlay device
 * shares (CN www.linkplay.com, its key is public). So the certificate is taken as it is and not
 * pinned: a pin would protect nothing, and would break when a firmware update changes it. Older
 * LinkPlay devices (Arylic, Audio Pro, ...) answer plain HTTP on port 80: config "https" off.
 * The connection is kept open between requests (lighttpd keeps it 5 s; the state read every 4 s
 * keeps it open), and the TLS session is resumed on a new connection, so a key press costs no full
 * handshake on the Hub's CPU: about 40 ms on the open connection, 200 ms on a new one.
 *
 * Volume: WiiM has no relative volume step, so the plugin keeps the volume it read last and sends
 * the new value (vol:N). Before the first step of a press it reads the volume again when what it
 * has is older than VOLUME_FRESH_MS (the app or another remote may have changed it).
 *
 * State (docs/API.md 13.4): the devices of this plugin whose state source is the plugin (the Hub's
 * device list, common/hub_devices.h) are read every STATE_POLL_MS: power "on" while the device
 * answers (a WiiM has no standby over its API), playing / paused / idle, volume, mute, and as
 * "app" what is playing (Spotify, AirPlay, Chromecast, Bluetooth, Line In, ...).
 *
 * Media fields (a Hub with the capability device_state_media, firmware 4.1.0 and later; asked at
 * start with GET /api/status): title, artist and album from the same read (hex of their UTF-8
 * bytes), and for a track with a length its position and length in seconds. The Hub counts the
 * position on by itself while it plays, so a change of position alone is reported only when it
 * jumps (a seek). An older Hub gets the report as before. */
#include "plugin.h"
#include "hub_devices.h"
#include "tls.h"

#define ID "wiim"
#ifndef WIIM_TIMEOUT_MS
#define WIIM_TIMEOUT_MS 1500
#endif
#ifndef STATE_POLL_MS
#define STATE_POLL_MS 4000 /* under the device's 5 s keep-alive: the connection stays open */
#endif
#ifndef OFFLINE_POLL_MS
#define OFFLINE_POLL_MS 30000 /* an offline device is read this often, once OFFLINE_FAST_FOR_MS passed */
#endif
#ifndef OFFLINE_FAST_MS
#define OFFLINE_FAST_MS 5000 /* ... and this often before that, so a short outage ends soon */
#endif
#define OFFLINE_FAST_FOR_MS 60000
#ifndef RETRY_MS
#define RETRY_MS 1000 /* a missed status read is tried again after this, before the device counts as offline */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#define REPORT_GAP_MS 2000 /* changes coalesced over 2 s (the Hub takes one report a second at most) */
#define AFTER_CMD_MS 800     /* the state is read again this long after a command */
#define KEEPALIVE_MS 4500    /* an idle connection is closed after this (the device closes it at 5 s) */
#define VOLUME_FRESH_MS 3000
#ifndef SOURCE_GAP_MS
#define SOURCE_GAP_MS 3000 /* at most one source switch (preset, input) in this time */
#endif
#ifndef FAIL_FAST_MS
#define FAIL_FAST_MS 3000 /* a device that could not be reached this recently is answered "offline" at once */
#endif
#define LOOKUP_MS 500          /* a host name's lookup: keys wait meanwhile */
#define LOOKUP_RETRY_MS 5000   /* a name that found no address is looked up again after this */
#define DNS_MAX_AGE_MS 300000  /* a name's address is looked up again after this */
#define MAX_DEVS 6
#define RESP_SZ 8192

typedef struct {
    char id[64];
    char host[64];
    int port, https;
    int report;              /* in the Hub's list with state source "plugin" */
    /* connection */
    char ip[16];             /* the host's address ("" none yet), looked up again at dns_until */
    uint64_t dns_until;
    int dns_failed;          /* the last lookup found nothing (logged once) */
    uint64_t conn_fail_at;   /* when a connection last failed, 0 after one that worked */
    int fd;                  /* -1: closed */
    tls_conn_t *tc;          /* allocated on the first HTTPS request */
    br_ssl_session_parameters sess; /* resumed on a new connection (session_id_len 0: none) */
    uint64_t last_use;
    /* state */
    int known, available, volume, muted;
    int missed;              /* status reads missed in a row */
    uint64_t offline_at;     /* when the device was found offline */
    const char *playing;
    char app[32];
    char title[HUB_MEDIA_TEXT + 1], artist[HUB_MEDIA_TEXT + 1], album[HUB_MEDIA_TEXT + 1];
    long elapsed_ms;         /* the position in ms, -1 not known: in seconds only in the report */
    long duration;           /* seconds, -1 not known */
    uint64_t elapsed_at;     /* when elapsed_ms was read */
    uint64_t status_at, next_poll;
    /* source switches: quick ones in a row wedge the device's player, so they are spaced out */
    char src_last[128], src_held[128]; /* the last one sent; the one waiting ("" none) */
    uint64_t src_at;                   /* when the last one was sent */
} wdev_t;

static wdev_t s_devs[MAX_DEVS];
static int s_ndevs;
static int s_inv_ok, s_dirty, s_reported;
static uint64_t s_last_report_ms;
static int s_media = -1;       /* the Hub takes the media fields: 1, 0, -1 not known yet */
static uint64_t s_media_next;  /* when to ask the Hub again */

/* ---- HTTP over TLS (or plain), kept alive ---- */

static void conn_close(wdev_t *d) {
    if (d->fd < 0) return;
    if (d->https && d->tc) {
        tls_close(d->tc); /* closes the socket */
    } else {
        close(d->fd);
    }
    d->fd = -1;
}

/* The address to connect to: the host when it is one, else the name looked up in a child process
 * that is given up after LOOKUP_MS (a DNS server that does not answer would hold keys and the other
 * devices for seconds). A name is looked up again after DNS_MAX_AGE_MS, one that found nothing after
 * LOOKUP_RETRY_MS; meanwhile the last address found stays. 0 when there is one. */
static int dev_ip(wdev_t *d) {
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

static int conn_open(wdev_t *d) {
    int fd = dev_ip(d) == 0 ? plg_tcp_connect(d->ip, d->port, WIIM_TIMEOUT_MS) : -1;
    if (fd >= 0 && d->https) {
        if (!d->tc && !(d->tc = calloc(1, sizeof(*d->tc)))) {
            close(fd);
            fd = -1;
        } else if (tls_open_session(d->tc, fd, NULL, &d->sess) != 0) { /* no pin: see the top of this file */
            printf("[-] " ID ": %s: no TLS connection\n", d->host);
            fd = -1; /* tls_open_session closed it */
        }
    }
    /* stamped when the attempt has failed, so the FAIL_FAST_MS window starts there */
    d->conn_fail_at = fd < 0 ? plg_mono_ms() : 0;
    if (fd < 0) return -1;
    d->fd = fd;
    return 0;
}

static int conn_write(wdev_t *d, const char *buf, size_t len) {
    if (d->https) return tls_write(d->tc, buf, len);
    return plg_send_all(d->fd, buf, len);
}

/* Some bytes into buf: their count, -1 at the end of the connection or on an error. A receive
 * timeout leaves errno EAGAIN / EWOULDBLOCK (SO_RCVTIMEO, set by plg_tcp_connect) */
static int conn_read(wdev_t *d, char *buf, size_t len) {
    if (d->https) return br_sslio_read(&d->tc->ioc, buf, len);
    for (;;) {
        ssize_t n = recv(d->fd, buf, len, 0);
        if (n < 0 && errno == EINTR) continue;
        return n <= 0 ? -1 : (int)n;
    }
}

/* The command as the query of the URL: letters, digits and :/,._-~ as they are, the rest %XX */
static void url_command(const char *cmd, char *out, size_t out_sz) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)cmd; *p && o + 4 < out_sz; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr(":/,._-~", *p))
            out[o++] = (char)*p;
        else
            o += (size_t)snprintf(out + o, out_sz - o, "%%%02X", *p);
    }
    out[o] = '\0';
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* A chunked body, raw[0..n), into out (cut at out_sz, always ended): 1 complete, 0 more to read,
 * -1 malformed. Chunk extensions and trailers are skipped. */
static int unchunk(const char *raw, size_t n, char *out, size_t out_sz) {
    size_t i = 0, o = 0;
    out[0] = '\0';
    for (;;) {
        const char *nl = memmem(raw + i, n - i, "\r\n", 2);
        if (!nl) return 0;
        /* The size: hex digits only, read up to nl (raw is not a C string, so no strtoul) */
        size_t j = i;
        unsigned long sz = 0;
        for (int v; raw + j < nl && (v = hex_val(raw[j])) >= 0; j++) {
            if (sz > 0xFFFFFFF) return -1;
            sz = sz * 16 + (unsigned long)v;
        }
        if (j == i) return -1;
        while (raw + j < nl && (raw[j] == ' ' || raw[j] == '\t')) j++;
        if (raw + j < nl && raw[j] != ';') return -1;
        i = (size_t)(nl - raw) + 2;
        if (sz == 0) {
            for (;;) { /* trailers, up to an empty line */
                const char *t = memmem(raw + i, n - i, "\r\n", 2);
                if (!t) return 0;
                if (t == raw + i) return 1;
                i = (size_t)(t - raw) + 2;
            }
        }
        if (sz > n || n - i < sz + 2) return sz > RESP_SZ ? -1 : 0;
        for (size_t k = 0; k < sz; k++)
            if (o + 1 < out_sz) out[o++] = raw[i + k];
        out[o] = '\0';
        i += sz;
        if (raw[i] != '\r' || raw[i + 1] != '\n') return -1;
        i += 2;
    }
}

/* One answer: headers, then the body by its Content-Length, chunked, or up to the end of the connection.
 * The body goes to resp, cut at resp_sz (the rest is read and dropped). Status code or -1;
 * *keep: the connection can take the next request; *answered: some of the answer arrived. */
static int read_answer(wdev_t *d, char *resp, size_t resp_sz, int *keep, int *answered) {
    char hdr[2048];
    size_t h = 0;
    char *end = NULL;
    *keep = 0;
    *answered = 0;
    resp[0] = '\0';
    while (!end) {
        if (h + 1 >= sizeof(hdr)) return -1;
        int n = conn_read(d, hdr + h, sizeof(hdr) - 1 - h);
        if (n <= 0) return -1;
        *answered = 1;
        h += (size_t)n;
        hdr[h] = '\0';
        end = strstr(hdr, "\r\n\r\n");
    }
    if (strncmp(hdr, "HTTP/1.", 7) != 0) return -1;
    int code = atoi(hdr + 9);
    long clen = -1;
    int close_after = strncmp(hdr, "HTTP/1.0", 8) == 0, chunked = 0;
    for (char *line = strstr(hdr, "\r\n"); line && line < end; line = strstr(line + 2, "\r\n")) {
        const char *l = line + 2;
        if (plg_prefix(l, "Content-Length:")) clen = strtol(l + 15, NULL, 10);
        else if (plg_prefix(l, "Connection:")) close_after = strstr(l, "close") && strstr(l, "close") < strstr(l, "\r\n");
        else if (plg_prefix(l, "Transfer-Encoding:")) {
            const char *c = strstr(l, "chunked"), *eol = strstr(l, "\r\n");
            if (c && c < eol) chunked = 1; /* not met on LinkPlay so far */
            else close_after = 1;
            clen = -1;
        }
    }
    if (chunked) {
        static char raw[RESP_SZ + 1024];
        size_t rn = h - (size_t)(end + 4 - hdr);
        memcpy(raw, end + 4, rn); /* rn < sizeof(hdr) <= sizeof(raw) */
        int st;
        while ((st = unchunk(raw, rn, resp, resp_sz)) == 0) {
            if (rn == sizeof(raw)) return -1;
            int n = conn_read(d, raw + rn, sizeof(raw) - rn);
            if (n <= 0) return -1;
            rn += (size_t)n;
        }
        if (st < 0) return -1;
        *keep = !close_after;
        return code;
    }
    /* the part of the body read with the headers */
    size_t got = h - (size_t)(end + 4 - hdr), r = 0;
    for (size_t i = 0; i < got; i++)
        if (r + 1 < resp_sz) resp[r++] = end[4 + i];
    char buf[1024];
    while (clen < 0 || (long)got < clen) {
        size_t want = clen < 0 ? sizeof(buf) : (size_t)(clen - (long)got) < sizeof(buf) ? (size_t)(clen - (long)got) : sizeof(buf);
        int n = conn_read(d, buf, want);
        if (n <= 0) {
            if (clen >= 0) return -1;
            break; /* no length: the end of the connection ends the body */
        }
        for (int i = 0; i < n; i++)
            if (r + 1 < resp_sz) resp[r++] = buf[i];
        got += (size_t)n;
    }
    resp[r] = '\0';
    *keep = clen >= 0 && !close_after;
    return code;
}

/* GET httpapi.asp?command=<cmd>. A kept connection the device closed meanwhile is opened again
 * once: the request then went nowhere. Not after a timeout or a partial answer: the device may have
 * acted on it, and Next, Previous, PlayPause (a toggle), a preset or an input must not go twice.
 * HTTP status, -1 when the device did not answer. */
static int wiim_get(wdev_t *d, const char *cmd, char *resp, size_t resp_sz) {
    char q[600], req[900];
    url_command(cmd, q, sizeof(q));
    int n = snprintf(req, sizeof(req),
                     "GET /httpapi.asp?command=%s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Harmony-NG\r\nConnection: keep-alive\r\n\r\n",
                     q, d->host);
    if (n <= 0 || (size_t)n >= sizeof(req)) return -1;
    if (d->fd >= 0 && plg_mono_ms() - d->last_use > KEEPALIVE_MS) conn_close(d);
    for (int attempt = 0; attempt < 2; attempt++) {
        int reused = d->fd >= 0;
        if (!reused && conn_open(d) != 0) return -1;
        int keep = 0, code = -1, got = 0, timed_out = 0;
        int wrote = conn_write(d, req, (size_t)n) == 0;
        if (wrote) {
            errno = 0;
            code = read_answer(d, resp, resp_sz, &keep, &got);
            timed_out = code < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        }
        d->last_use = plg_mono_ms();
        if (code < 0 || !keep) conn_close(d);
        if (code >= 0) return code;
        if (!reused || (wrote && (got || timed_out))) {
            if (timed_out) printf("[-] " ID ": %s: no answer within %d ms\n", d->host, WIIM_TIMEOUT_MS);
            return -1;
        }
    }
    return -1;
}

/* A set command: the device answers "OK" (some firmware answers an empty 200) */
static int wiim_cmd(wdev_t *d, const char *cmd) {
    char resp[256];
    int code = wiim_get(d, cmd, resp, sizeof(resp));
    int ok = code == 200 && !plg_prefix(resp, "fail") && !plg_prefix(resp, "unknown");
    printf("[%c] " ID ": %s %s%s%s\n", ok ? '+' : '-', d->host, cmd, ok ? "" : " failed: ",
           ok ? "" : code < 0 ? "no answer" : resp[0] ? resp : "error");
    return ok ? 0 : -1;
}

/* ---- State ---- */

/* What is playing: the service the device names (vendor), else its mode (consts of the LinkPlay
 * API, as python-linkplay has them; 60 as Linkplay's own SDK names it). Another stream (modes 1 to
 * 39: QPlay, the device's radio and song lists, ...) is "Network". */
static const char *mode_name(int mode) {
    switch (mode) {
    case 1: return "AirPlay";
    case 2: return "DLNA";
    case 10: case 20: return "Network";
    case 11: case 21: return "USB";
    case 16: case 52: return "SD Card";
    case 31: return "Spotify";
    case 32: return "TIDAL";
    case 36: return "Qobuz";
    case 40: return "Line In";
    case 41: case 53: return "Bluetooth";
    case 43: case 56: return "Optical";
    case 44: return "RCA";
    case 45: case 57: return "Coaxial";
    case 46: return "FM";
    case 47: return "Line In 2";
    case 48: return "XLR";
    case 49: return "HDMI";
    case 50: return "CD";
    case 51: return "USB DAC";
    case 54: return "Phono";
    case 58: return "HDMI ARC";
    case 60: return "Aux In";
    case 99: return "Multiroom";
    default: return mode >= 1 && mode < 40 ? "Network" : NULL;
    }
}

static void set_app(wdev_t *d, const char *vendor, int mode) {
    const char *app = mode_name(mode);
    /* a stream (mode 1 to 39) is named better by its service; an input by its mode */
    if (vendor[0] && (mode < 40 || !app)) app = plg_streq(vendor, "CAST") ? "Chromecast" : vendor;
    snprintf(d->app, sizeof(d->app), "%s", app ? app : "");
}

/* A text field of getPlayerStatusEx into the Hub's form ("" when there is none): the hex of its
 * UTF-8 bytes, or plain text in firmware that sends it so (taken as such when the hex does not
 * give UTF-8 text). LinkPlay's placeholders for no title ("unknown", "un_known") are none. */
static void meta_text(const char *resp, const char *key, char *out, size_t out_sz) {
    char raw[4 * HUB_MEDIA_TEXT + 2], bytes[2 * HUB_MEDIA_TEXT + 2];
    plg_json_str(resp, key, raw, sizeof(raw));
    size_t n = strlen(raw), i = 0;
    while (i < n && hex_val(raw[i]) >= 0) i++;
    const char *txt = raw;
    int cut = n == sizeof(raw) - 1; /* longer than the buffer: the hex of a long text, cut */
    if (n >= 2 && i == n && (n % 2 == 0 || cut)) {
        size_t b = 0;
        for (i = 0; i + 1 < n && b + 1 < sizeof(bytes); i += 2) bytes[b++] = (char)(hex_val(raw[i]) * 16 + hex_val(raw[i + 1]));
        bytes[b] = '\0';
        /* a 00 byte or broken UTF-8: not text. Not checked when cut: its last character may be cut too */
        int ok = cut || strlen(bytes) == b;
        for (const unsigned char *q = (const unsigned char *)bytes; ok && !cut && *q;) {
            int len = hub_utf8_len(q);
            ok = len > 0;
            q += len;
        }
        if (ok) txt = bytes;
    }
    hub_media_text(txt, out, out_sz);
    if (plg_streq(out, "unknown") || plg_streq(out, "un_known") || plg_streq(out, "unknow")) out[0] = '\0';
}

static void media_clear(wdev_t *d) {
    d->title[0] = d->artist[0] = d->album[0] = '\0';
    d->elapsed_ms = d->duration = -1;
}

/* The media fields of a status answer, d->playing already read from it (was: before). 1 when they
 * changed in a way the Hub should hear soon: a new text or length, or a position that is not where
 * the last one would have run to (a seek, a new track of the same length). A position that only
 * ran on waits for the next report. */
static int read_media(wdev_t *d, const char *resp, const char *was) {
    const char *playing = d->playing;
    char title[sizeof(d->title)], artist[sizeof(d->artist)], album[sizeof(d->album)];
    meta_text(resp, "Title", title, sizeof(title));
    meta_text(resp, "Artist", artist, sizeof(artist));
    meta_text(resp, "Album", album, sizeof(album));
    long total = plg_json_int(resp, "totlen", 0), pos = plg_json_int(resp, "curpos", -1);
    /* a position only for a track with a length: radio and inputs have none, or a running count */
    int timed = playing && strcmp(playing, "idle") != 0 && total > 0 && pos >= 0;
    long elapsed = timed ? pos : -1, duration = timed ? total / 1000 : -1;
    uint64_t now = plg_mono_ms();
    int changed = strcmp(title, d->title) || strcmp(artist, d->artist) || strcmp(album, d->album) || duration != d->duration ||
                  (elapsed < 0) != (d->elapsed_ms < 0);
    if (!changed && elapsed >= 0) {
        long expect = d->elapsed_ms + (was && strcmp(was, "playing") == 0 ? (long)(now - d->elapsed_at) : 0);
        changed = elapsed > expect + 2000 || elapsed < expect - 2000;
    }
    snprintf(d->title, sizeof(d->title), "%s", title);
    snprintf(d->artist, sizeof(d->artist), "%s", artist);
    snprintf(d->album, sizeof(d->album), "%s", album);
    d->elapsed_ms = elapsed;
    d->duration = duration;
    d->elapsed_at = now;
    return changed;
}

/* getPlayerStatusEx into the device's state. 0 when it answered. */
static int read_status(wdev_t *d) {
    char resp[RESP_SZ], v[48], vendor[32];
    int code = wiim_get(d, "getPlayerStatusEx", resp, sizeof(resp));
    int was = d->available, known = d->known;
    int vol = d->volume, muted = d->muted;
    const char *playing = d->playing;
    int media = 0;
    char app[sizeof(d->app)];
    snprintf(app, sizeof(app), "%s", d->app);
    int ok = code == 200 && strchr(resp, '{');
    if (!ok && was && ++d->missed < 2) {
        /* one miss (a busy device, a Wi-Fi roam): keep the state, read again after RETRY_MS */
        printf("[-] " ID ": %s missed a status read, trying again\n", d->host);
        return -1;
    }
    d->known = 1;
    d->status_at = plg_mono_ms();
    if (!ok) {
        if (was || !known) d->offline_at = plg_mono_ms();
        d->available = 0;
        d->volume = d->muted = -1;
        d->playing = NULL;
        d->app[0] = '\0';
        media_clear(d);
        if (was || !known) printf("[-] " ID ": %s does not answer\n", d->host);
    } else {
        d->available = 1;
        d->missed = 0;
        d->volume = (int)plg_json_num(resp, "vol", -1, 0, 100);
        d->muted = (int)plg_json_num(resp, "mute", -1, 0, 1);
        plg_json_str(resp, "status", v, sizeof(v));
        d->playing = plg_streq(v, "play") || plg_streq(v, "load") ? "playing" : plg_streq(v, "pause") ? "paused"
                     : v[0] ? "idle" : NULL;
        plg_json_str(resp, "vendor", vendor, sizeof(vendor));
        set_app(d, vendor, (int)plg_json_int(resp, "mode", 0));
        media = read_media(d, resp, playing) && s_media == 1;
        if (!was) printf("[*] " ID ": %s answers (%s, volume %d)\n", d->host, v, d->volume);
    }
    if (!known || was != d->available || vol != d->volume || muted != d->muted || playing != d->playing ||
        strcmp(app, d->app) != 0 || media)
        s_dirty |= d->report;
    return d->available ? 0 : -1;
}

static void report_states(int fd) {
    int left = 0;
    for (int i = 0; i < s_ndevs; i++) left += s_devs[i].report && s_devs[i].known;
    for (int i = 0; i < s_ndevs; i++) {
        const wdev_t *d = &s_devs[i];
        if (!d->report || !d->known) continue;
        hub_state_t st = {d->id, d->available, "on", d->volume, d->muted, d->playing, d->app};
        left--;
        if (s_media == 1) {
            /* the position as it is now, not as it was at the last read; cut to seconds once, here */
            long el = d->elapsed_ms;
            if (el >= 0 && d->playing && strcmp(d->playing, "playing") == 0) el += (long)(plg_mono_ms() - d->elapsed_at);
            if (el >= 0) el /= 1000;
            hub_state_add_media(&st, &(hub_media_t){d->title, d->artist, d->album, el, d->duration}, (size_t)left * 420);
        } else {
            hub_state_add(&st);
        }
    }
    hub_state_send(fd, ID);
    s_last_report_ms = plg_mono_ms();
    s_dirty = 0;
    s_reported = 1;
}

/* A change once REPORT_GAP_MS passed since the last report, else a heartbeat when due */
static void flush_states(int fd) {
    uint64_t since = plg_mono_ms() - s_last_report_ms;
    int any = 0;
    for (int i = 0; i < s_ndevs; i++) any |= s_devs[i].report;
    if ((s_dirty && since >= REPORT_GAP_MS) || ((any || s_reported) && since >= HEARTBEAT_MS)) report_states(fd);
}

/* One device whose read is due, per call: datagrams wait at most one read */
static void poll_states(void) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        wdev_t *d = &s_devs[i];
        if (!d->report || now < d->next_poll) continue;
        read_status(d);
        uint64_t t = plg_mono_ms();
        d->next_poll = t + (d->available ? (d->missed ? RETRY_MS : STATE_POLL_MS)
                            : t - d->offline_at < OFFLINE_FAST_FOR_MS ? OFFLINE_FAST_MS : OFFLINE_POLL_MS);
        return;
    }
}

/* ---- Devices ---- */

static wdev_t *find_dev(const char *id) {
    for (int i = 0; i < s_ndevs; i++)
        if (strcmp(s_devs[i].id, id) == 0) return &s_devs[i];
    return NULL;
}

/* A device's address and transport; a change drops its connection and what is known */
static void set_addr(wdev_t *d, const char *host, int port, int https) {
    if (strcmp(d->host, host) == 0 && d->port == port && d->https == https) return;
    conn_close(d);
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = port;
    d->https = https;
    memset(&d->sess, 0, sizeof(d->sess));
    d->ip[0] = '\0';
    d->dns_until = d->conn_fail_at = 0;
    d->dns_failed = 0;
    d->known = d->available = d->missed = 0;
    d->volume = d->muted = -1;
    media_clear(d);
    d->status_at = d->next_poll = d->offline_at = 0;
}

static wdev_t *add_dev(const char *id) {
    wdev_t *d = find_dev(id);
    if (d) return d;
    if (s_ndevs == MAX_DEVS) {
        /* full: take a device that is not reported (one known only from its commands) */
        for (int i = 0; i < s_ndevs && !d; i++)
            if (!s_devs[i].report) d = &s_devs[i];
        if (!d) return NULL;
        conn_close(d);
        free(d->tc);
    } else {
        d = &s_devs[s_ndevs++];
    }
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s", id);
    d->fd = -1;
    d->volume = d->muted = -1;
    media_clear(d);
    return d;
}

/* https: the config's boolean, on when it is missing (a WiiM needs it) */
static int cfg_https(const char *cfg) {
    char v[8];
    plg_json_str(cfg, "https", v, sizeof(v));
    return !(strcmp(v, "false") == 0 || strcmp(v, "0") == 0);
}

static int cfg_port(const char *cfg, int https) {
    return (int)plg_json_num(cfg, "port", https ? 443 : 80, 1, 65535);
}

/* The Hub's list: the devices of this plugin whose state source is the plugin are reported */
static inv_t s_inv = {.fd = -1};
static struct {
    char id[64], host[64];
    int port, https;
} s_found[MAX_DEVS];
static int s_nfound, s_nover, s_nover_logged; /* found; over MAX_DEVS (this list, as last logged) */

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
    if (!s_found[s_nfound].host[0]) plg_json_str(cfg, "ip_address", s_found[s_nfound].host, sizeof(s_found[0].host));
    if (!s_found[s_nfound].id[0] || !s_found[s_nfound].host[0]) return;
    s_found[s_nfound].https = cfg_https(cfg);
    s_found[s_nfound].port = cfg_port(cfg, s_found[s_nfound].https);
    s_nfound++;
}

static void inv_done(void) {
    int before = 0, after = 0;
    for (int i = 0; i < s_ndevs; i++) {
        before += s_devs[i].report;
        s_devs[i].report = 0;
    }
    /* the devices held already first: with all places taken, a new device listed before them would
     * take the place of one of them, that one the next, and so on, each losing its connection */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < s_nfound; i++) {
            wdev_t *d = find_dev(s_found[i].id);
            if (pass == 0 ? !d : d != NULL) continue;
            if (!d && !(d = add_dev(s_found[i].id))) continue;
            set_addr(d, s_found[i].host, s_found[i].port, s_found[i].https);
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
    const char *name, *cmd;
} map_t;

static const map_t s_simple[] = {
    {"Play", "setPlayerCmd:resume"},     {"Pause", "setPlayerCmd:pause"},
    {"PlayPause", "setPlayerCmd:onepause"}, {"Stop", "setPlayerCmd:stop"},
    {"Next", "setPlayerCmd:next"},       {"Previous", "setPlayerCmd:prev"},
    {"SkipForward", "setPlayerCmd:next"}, {"SkipBackward", "setPlayerCmd:prev"},
    {"MuteOn", "setPlayerCmd:mute:1"},   {"MuteOff", "setPlayerCmd:mute:0"},
    {"InputNetwork", "setPlayerCmd:switchmode:wifi"}, {"InputBluetooth", "setPlayerCmd:switchmode:bluetooth"},
    {"InputLineIn", "setPlayerCmd:switchmode:line-in"}, {"InputLineIn2", "setPlayerCmd:switchmode:line-in2"},
    {"InputAux", "setPlayerCmd:switchmode:auxIn"}, /* WiiM Sound; "aux" leaves it without a source */
    {"InputOptical", "setPlayerCmd:switchmode:optical"}, {"InputCoaxial", "setPlayerCmd:switchmode:co-axial"},
    {"InputHdmi", "setPlayerCmd:switchmode:HDMI"}, {"InputPhono", "setPlayerCmd:switchmode:phono"},
    {"InputUsb", "setPlayerCmd:switchmode:udisk"}, {"InputUsbDac", "setPlayerCmd:switchmode:PCUSB"},
    {"Reboot", "StartRebootTime:0"}, /* "reboot" answers "unknown command" */
};

static int volume(wdev_t *d, const plg_msg_t *m, const char *buf, int dir) {
    int max = (int)plg_json_num(buf, "max_volume", 100, 0, 100);
    int step = (int)plg_json_num(buf, m->is_repeat ? "hold_step" : "volume_step", 2, 1, 20);
    if (d->volume < 0 || (!m->is_repeat && plg_mono_ms() - d->status_at > VOLUME_FRESH_MS)) read_status(d);
    if (d->volume < 0) return -1;
    int v = d->volume + dir * step;
    if (dir > 0 && v > max) v = d->volume > max ? d->volume : max;
    if (v < 0) v = 0;
    if (v == d->volume) return 0;
    char cmd[40];
    snprintf(cmd, sizeof(cmd), "setPlayerCmd:vol:%d", v);
    if (wiim_cmd(d, cmd) != 0) return -1;
    d->volume = v;
    s_dirty |= d->report;
    return 0;
}

/* The inputs a device lists (getAudioInputCapbility, WiiM firmware), as the plugin's Input commands
 * name them, comma-separated into out; "" when the device doesn't know the query. */
static void input_list(wdev_t *d, char *out, size_t out_sz) {
    static const map_t names[] = {
        {"wifi", "Network"}, {"line-in", "Line In"}, {"line-in2", "Line In 2"}, {"auxIn", "Aux In"},
        {"bluetooth", "Bluetooth"}, {"optical", "Optical"}, {"co-axial", "Coaxial"}, {"HDMI", "HDMI"},
        {"phono", "Phono"}, {"udisk", "USB"}, {"PCUSB", "USB DAC"},
    };
    char resp[1024];
    size_t o = 0;
    out[0] = '\0';
    if (wiim_get(d, "getAudioInputCapbility", resp, sizeof(resp)) != 200) return;
    /* Only the "mode" strings inside the audioInput array (its objects hold no arrays) */
    const char *p = strstr(resp, "\"audioInput\"");
    if (p) p = strchr(p, '[');
    const char *end = p ? strchr(p, ']') : NULL;
    if (!end) return;
    while ((p = strstr(p, "\"mode\"")) && p < end) {
        p += 6;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':') p++;
        if (*p != '"') continue; /* not a string: skipped */
        const char *e = strchr(++p, '"');
        if (!e || e > end) break;
        char mode[24];
        snprintf(mode, sizeof(mode), "%.*s", (int)(e - p < 23 ? e - p : 23), p);
        const char *nm = mode;
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
            if (plg_streq(mode, names[i].name)) nm = names[i].cmd;
        if (o + strlen(nm) + 3 >= out_sz) break;
        o += (size_t)snprintf(out + o, out_sz - o, "%s%s", o ? ", " : "", nm);
        p = e + 1;
    }
}

/* Check (pairing): which transport the device answers, its name, and its inputs. HTTPS first (every
 * WiiM), then plain HTTP (older LinkPlay devices: Arylic, Audio Pro, ...), on the port the request
 * names, else 443; plain HTTP on 80 where that is 443. The request carries no HTTPS setting, so what
 * answered is returned as the device's "https" field, and "port" with it unless the request named
 * no port and the usual one answered: an empty Port field follows HTTPS (443 with, 80 without). */
static void check(const plg_msg_t *m, const char *buf) {
    char resp[RESP_SZ], msg[400], name[64], project[48], fw[48], cfg[48], inputs[160];
    if (!plg_host_name_ok(m->host)) {
        plg_status(ID, 0, "start_pair", "error", "Enter the device's IP address or host name", "");
        return;
    }
    int given = (int)plg_json_num(buf, "port", 0, 1, 65535);
    int ports[2] = {given ? given : 443, given && given != 443 ? given : 80};
    wdev_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.fd = -1;
    snprintf(tmp.host, sizeof(tmp.host), "%s", m->host);
    int found = -1;
    for (int i = 0; i < 2; i++) {
        tmp.https = i == 0;
        tmp.port = ports[i];
        int code = wiim_get(&tmp, "getStatusEx", resp, sizeof(resp));
        if (code == 200 && strchr(resp, '{')) {
            found = i;
            break;
        }
        conn_close(&tmp);
        if (tmp.conn_fail_at && !tmp.ip[0]) break; /* no address for the name: the second try would fail too */
    }
    inputs[0] = '\0';
    if (found >= 0) input_list(&tmp, inputs, sizeof(inputs)); /* on the same connection */
    conn_close(&tmp);
    free(tmp.tc);
    if (found < 0) {
        if (!tmp.ip[0])
            snprintf(msg, sizeof(msg), "No address found for %s", m->host);
        else
            snprintf(msg, sizeof(msg), "No LinkPlay API on %s (HTTPS port %d, HTTP port %d)", m->host, ports[0], ports[1]);
        plg_status(ID, 0, "start_pair", "error", msg, "");
        return;
    }
    plg_json_str(resp, "DeviceName", name, sizeof(name));
    plg_json_str(resp, "project", project, sizeof(project));
    plg_json_str(resp, "firmware", fw, sizeof(fw));
    snprintf(msg, sizeof(msg), "Found %s (%s, firmware %s) over %s on port %d%s%s", name[0] ? name : "a LinkPlay device",
             project[0] ? project : "?", fw[0] ? fw : "?", found == 0 ? "HTTPS" : "plain HTTP", ports[found],
             inputs[0] ? ". Inputs: " : "", inputs);
    int usual = ports[found] == (found == 0 ? 443 : 80);
    if (!given && usual)
        snprintf(cfg, sizeof(cfg), "\"https\": %s", found == 0 ? "true" : "false");
    else
        snprintf(cfg, sizeof(cfg), "\"https\": %s, \"port\": %d", found == 0 ? "true" : "false", ports[found]);
    plg_status(ID, 1, "start_pair", "done", msg, cfg);
}

/* A preset or input switch. One within SOURCE_GAP_MS of the last waits until then, and a newer one
 * replaces a waiting one: Preset1, Preset2, Preset3 pressed quickly send Preset1, then Preset3.
 * Several switches in a row (presets, then Bluetooth) left the WiiM's player unable to start
 * anything until it was restarted. The same switch again within the time is dropped, unless the
 * first one failed: then it is a retry, and waits like any other. */
static int source(wdev_t *d, const char *cmd, int *held) {
    uint64_t now = plg_mono_ms();
    *held = 0;
    if (d->src_at && now - d->src_at < SOURCE_GAP_MS) {
        if (strcmp(cmd, d->src_last) == 0) {
            d->src_held[0] = '\0';
        } else {
            snprintf(d->src_held, sizeof(d->src_held), "%s", cmd);
            *held = 1;
        }
        return 0;
    }
    d->src_held[0] = '\0';
    snprintf(d->src_last, sizeof(d->src_last), "%s", cmd);
    d->src_at = now;
    int rc = wiim_cmd(d, cmd);
    if (rc != 0) d->src_last[0] = '\0'; /* the same switch again is a retry: it waits, it is not dropped */
    return rc;
}

/* Sends a waiting switch once its time came */
static void send_held(void) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        wdev_t *d = &s_devs[i];
        if (!d->src_held[0] || now - d->src_at < SOURCE_GAP_MS) continue;
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "%s", d->src_held);
        int held;
        if (source(d, cmd, &held) == 0 && d->report) d->next_poll = plg_mono_ms() + AFTER_CMD_MS;
    }
}

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        check(&m, buf);
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    if (!plg_host_name_ok(m.host)) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "bad host");
        return;
    }
    wdev_t *d = add_dev(m.device_id[0] ? m.device_id : m.host);
    if (!d) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "too many devices");
        return;
    }
    int https = cfg_https(buf);
    set_addr(d, m.host, cfg_port(buf, https), https);

    const char *c = m.command;
    /* a device that could not be reached moments ago: "offline" at once, not after another connect
     * timeout per key (the plugin takes no datagram meanwhile, and the Hub drops them when its queue
     * is full). The state read still tries, and a working connection ends this. Not for PowerOn, and
     * PowerOff without pause: they send nothing. */
    char pp[8];
    plg_json_str(buf, "pause_on_power_off", pp, sizeof(pp));
    int sends_nothing = plg_streq(c, "PowerOn") || (plg_streq(c, "PowerOff") && (strcmp(pp, "false") == 0 || strcmp(pp, "0") == 0));
    if (d->conn_fail_at && plg_mono_ms() - d->conn_fail_at < FAIL_FAST_MS && !sends_nothing) {
        if (m.is_release || m.is_repeat) return;
        printf("[-] " ID ": %s %s not sent: no connection %d ms ago\n", d->host, c, (int)(plg_mono_ms() - d->conn_fail_at));
        plg_reply(fd, &m, 0, "offline");
        return;
    }
    int rc = -1, handled = 1, held = 0;
    char cmd[128];
    if (plg_streq(c, "VolumeUp") || plg_streq(c, "VolumeDown")) {
        if (m.is_release) return;
        rc = volume(d, &m, buf, plg_streq(c, "VolumeUp") ? 1 : -1);
        if (m.is_repeat) return;
    } else if (m.is_release || m.is_repeat) {
        return; /* everything else is one-shot */
    } else if (plg_streq(c, "SetVolume")) {
        int max = (int)plg_json_num(buf, "max_volume", 100, 0, 100);
        int v = m.value < 0 ? 0 : m.value > max ? max : (int)m.value;
        snprintf(cmd, sizeof(cmd), "setPlayerCmd:vol:%d", v);
        if ((rc = wiim_cmd(d, cmd)) == 0 && d->volume != v) {
            d->volume = v;
            s_dirty |= d->report;
        }
    } else if (plg_streq(c, "MuteToggle")) {
        if (d->muted < 0 || plg_mono_ms() - d->status_at > VOLUME_FRESH_MS) read_status(d);
        if (d->muted >= 0 && (rc = wiim_cmd(d, d->muted ? "setPlayerCmd:mute:0" : "setPlayerCmd:mute:1")) == 0) {
            d->muted = !d->muted;
            s_dirty |= d->report;
        }
    } else if (plg_streq(c, "PowerOn")) {
        rc = 0; /* always on: nothing to send */
    } else if (plg_streq(c, "PowerOff")) {
        /* the end of an activity: pause, unless the device's setting says to leave it playing */
        char v[8];
        plg_json_str(buf, "pause_on_power_off", v, sizeof(v));
        d->src_held[0] = '\0'; /* a waiting switch would start playing again */
        rc = strcmp(v, "false") == 0 || strcmp(v, "0") == 0 ? 0 : wiim_cmd(d, "setPlayerCmd:pause");
    } else if (plg_prefix(c, "Preset") && (plg_streq(c, "Preset") || atoi(c + 6) > 0)) {
        long n = plg_streq(c, "Preset") ? m.value : atol(c + 6);
        if (n < 1 || n > 12) {
            plg_reply(fd, &m, 0, "preset must be 1 to 12");
            return;
        }
        snprintf(cmd, sizeof(cmd), "MCUKeyShortClick:%ld", n);
        rc = source(d, cmd, &held);
    } else if (plg_prefix(c, "Input:") && c[6]) {
        snprintf(cmd, sizeof(cmd), "setPlayerCmd:switchmode:%.64s", c + 6);
        rc = source(d, cmd, &held);
    } else if (plg_prefix(c, "Raw:") && c[4]) {
        rc = wiim_cmd(d, c + 4); /* any API command, e.g. Raw:EQLoad:Rock or Raw:setPlayerCmd:loopmode:2 */
    } else {
        handled = 0;
        for (size_t i = 0; i < sizeof(s_simple) / sizeof(s_simple[0]); i++) {
            if (plg_streq(c, s_simple[i].name)) {
                handled = 1;
                const char *sc = s_simple[i].cmd;
                if (plg_prefix(sc, "setPlayerCmd:switchmode:")) {
                    rc = source(d, sc, &held);
                } else {
                    if (plg_streq(sc, "setPlayerCmd:pause") || plg_streq(sc, "setPlayerCmd:stop")) d->src_held[0] = '\0';
                    rc = wiim_cmd(d, sc);
                    if (rc == 0 && plg_prefix(sc, "setPlayerCmd:mute:") && d->muted != (sc[18] == '1')) {
                        d->muted = sc[18] == '1';
                        s_dirty |= d->report;
                    }
                }
                break;
            }
        }
    }
    if (!handled) {
        printf("[-] " ID ": unknown command %s\n", c);
        plg_reply(fd, &m, 0, "unknown command");
        return;
    }
    if (held) printf("[*] " ID ": %s %s waits (source switches are spaced %d ms)\n", d->host, c, SOURCE_GAP_MS);
    /* no report now: it would carry the old state and hold the real change back REPORT_GAP_MS.
     * The state is read again AFTER_CMD_MS later, and that read reports what changed. */
    if (rc == 0 && !held && d->report) d->next_poll = plg_mono_ms() + AFTER_CMD_MS;
    plg_reply(fd, &m, rc == 0, rc == 0 ? "" : d->available || !d->known ? "the device refused or did not answer" : "offline");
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
        if (s_media < 0 && plg_mono_ms() >= s_media_next) {
            s_media = hub_capability("device_state_media");
            if (s_media < 0) s_media_next = plg_mono_ms() + 10000; /* the Hub is starting */
            else printf("[*] " ID ": %s\n", s_media ? "the Hub takes title, artist, album and time: reported"
                                                     : "the Hub has no media fields (firmware before 4.1.0): not reported");
            if (s_media == 1) s_dirty = 1;
        }
        if (plg_running) send_held();
        if (plg_running) poll_states();
        if (plg_running) flush_states(fd);
        for (int i = 0; i < s_ndevs; i++)
            if (s_devs[i].fd >= 0 && plg_mono_ms() - s_devs[i].last_use > KEEPALIVE_MS) conn_close(&s_devs[i]);
    }
    for (int i = 0; i < s_ndevs; i++) conn_close(&s_devs[i]);
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
