/* Samsung soundbar over ocf_dtls.h: one kept session (reconnect and one retry when it fails),
 * the remote's commands, and each write's resource and CBOR body as LocalThings writes them
 * (registry/capabilities/soundbar.py _media_player_write). Never prints credential material. */
#ifndef SOUNDBAR_H
#define SOUNDBAR_H

#include <stdio.h>
#include <stdlib.h>
#include "ocf_dtls.h"

#define SB_SWITCH "/sec/networkaudio/switch/binary"
#define SB_AUDIO "/sec/networkaudio/audio"
#define SB_MODE "/sec/networkaudio/mode"
#define SB_SOUNDMODE "/sec/networkaudio/soundmode"
#define SB_SOUNDMODE_KEY "x.com.samsung.networkaudio.soundmode"
/* one step up or down (body volumeUp / volumeDown, found on the HW-Q900T); unmutes, as an
 * absolute volume write does */
#define SB_VOLSTEP "/sec/networkaudio/volumeUpDown"
#define SB_VOLSTEP_KEY "x.com.samsung.networkaudio.volumeUpDown"
#define SB_RTO_MS 600          /* the bar answers in 150-400 ms */
#define SB_OPEN_MIN_MS 300     /* no handshake is started with less time left */
#define SB_OPEN_TRIES 4        /* see sb_open */
#ifndef SB_RES_PORT
#define SB_RES_PORT 5683       /* plain CoAP, only to ask for the secure port */
#endif
#define SB_VOL_CACHE_MS 2000   /* a held volume key steps from the volume it last wrote */

/* shortcut: the HW-Q900T's advertised lists; read supportedModes and
 * x.com.samsung.networkaudio.supportedSoundmode at connect if another model is added */
static const char *const sb_inputs[] = {"optical", "hdmi1", "hdmi2", "bt", "wifiidle", NULL};
static const char *const sb_soundmodes[] = {"standard", "surround", "game", "adaptive sound", NULL};

/* Remote commands that write one fixed value: name, sb_write command, value */
static const char *const sb_fixed[][3] = {
    {"PowerOn", "power", "on"}, {"PowerOff", "power", "off"},
    {"MuteOn", "mute", "on"}, {"MuteOff", "mute", "off"},
    {"InputHDMI1", "input", "hdmi1"}, {"InputHDMI2", "input", "hdmi2"},
    {"InputOptical", "input", "optical"}, {"InputBluetooth", "input", "bt"},
    {"InputWiFi", "input", "wifiidle"},
    {"SoundStandard", "soundmode", "standard"}, {"SoundSurround", "soundmode", "surround"},
    {"SoundGame", "soundmode", "game"}, {"SoundAdaptive", "soundmode", "adaptive sound"},
    {NULL, NULL, NULL}};

typedef struct {
    const char *path;
    unsigned char body[64];
    size_t len;
} sb_write_t;

typedef struct {
    ocf_t c;
    char ip[16];
    int port, src;           /* src: fixed UDP source port, 0 for any */
    unsigned char id[64], psk[32];
    size_t idlen, psklen;
    int timeout_ms;          /* per request; the handshake gets one more second */
    uint64_t until;          /* no wait goes past this time (ocf_ms), 0 for no limit */
    int vol;                 /* volume cache, -1 unknown */
    uint64_t vol_at;         /* when vol was read or written */
} sb_t;

PLG_FN void sb_init(sb_t *s) {
    memset(s, 0, sizeof *s);
    s->c.fd = -1;
    s->vol = -1;
    s->timeout_ms = 3000;
}

/* Bytes of the hex digits in s into out; dashes, colons and spaces are skipped (a UUID).
 * Returns their count, 0 for anything else. shortcut: hex only, as the PSK files come. */
PLG_FN size_t sb_hex(const char *s, unsigned char *out, size_t cap) {
    size_t n = 0;
    int hi = -1;
    for (; *s; s++) {
        int v = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10
              : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
        if (v < 0) {
            if (*s == '-' || *s == ':' || *s == ' ') continue;
            return 0;
        }
        if (hi < 0) { hi = v; continue; }
        if (n == cap) return 0;
        out[n++] = (unsigned char)(hi << 4 | v);
        hi = -1;
    }
    return hi < 0 ? n : 0;
}

PLG_FN int sb_listed(const char *const *list, const char *v) {
    for (; *list; list++)
        if (!strcmp(*list, v)) return 1;
    return 0;
}

/* The write for one command: power on|off, mute on|off, volume 0-100|up|down, input <mode>,
 * soundmode <mode>. Returns 0, or -1 for an unknown command or value. */
PLG_FN int sb_write(sb_write_t *w, const char *cmd, const char *arg) {
    int on = !strcmp(arg, "on") ? 1 : !strcmp(arg, "off") ? 0 : -1;
    if (!strcmp(cmd, "power") && on >= 0) {
        w->path = SB_SWITCH;
        w->len = ocf_cbor_map_bool(w->body, "value", on);
    } else if (!strcmp(cmd, "mute") && on >= 0) {
        w->path = SB_AUDIO;
        w->len = ocf_cbor_map_bool(w->body, "mute", on);
    } else if (!strcmp(cmd, "volume") && (!strcmp(arg, "up") || !strcmp(arg, "down"))) {
        w->path = SB_VOLSTEP;
        w->len = ocf_cbor_map_text(w->body, SB_VOLSTEP_KEY, *arg == 'u' ? "volumeUp" : "volumeDown");
    } else if (!strcmp(cmd, "volume")) {
        char *end;
        long v = strtol(arg, &end, 10);
        if (!*arg || *end || v < 0 || v > 100) return -1;
        w->path = SB_AUDIO;
        w->len = ocf_cbor_map_uint(w->body, "volume", (unsigned)v);
    } else if (!strcmp(cmd, "input") && sb_listed(sb_inputs, arg)) {
        w->path = SB_MODE;
        w->len = ocf_cbor_map_text(w->body, "mode", arg);
    } else if (!strcmp(cmd, "soundmode") && sb_listed(sb_soundmodes, arg)) {
        w->path = SB_SOUNDMODE;
        w->len = ocf_cbor_map_text(w->body, SB_SOUNDMODE_KEY, arg);
    } else {
        return -1;
    }
    return 0;
}

PLG_FN void sb_close(sb_t *s) {
    if (s->c.up) ocf_close(&s->c);
    s->vol = -1;
}

/* ms, or less when s->until comes sooner; 0 when it has passed */
PLG_FN int sb_wait(const sb_t *s, int ms) {
    uint64_t now = ocf_ms();
    if (!s->until) return ms;
    return now >= s->until ? 0 : s->until - now < (uint64_t)ms ? (int)(s->until - now) : ms;
}

/* Opens the session unless it is up; 0, or -1 with s->c.err set. The HW-Q900T refuses the first packet
 * (decode_error, within 40 ms) a second after a session was closed with a request unanswered, and may
 * do so again a second later; sent again at once, it was taken after two refusals at most. */
PLG_FN int sb_open(sb_t *s) {
    int tries, wait;
    if (s->c.up) return 0;
    for (tries = 0; tries < SB_OPEN_TRIES; tries++) {
        if ((wait = sb_wait(s, s->timeout_ms + 1000)) < SB_OPEN_MIN_MS) {
            s->c.err = "the bar did not answer in time";
            return -1;
        }
        if (!ocf_connect(&s->c, s->ip, s->port, s->src, s->id, s->idlen, s->psk, s->psklen, wait)) return 0;
        if (!s->c.refused) break;
    }
    return -1;
}

/* The secure port the bar lists in /oic/res now (it changes when the bar restarts), or 0. The HW-Q900T
 * answers in 50-200 ms and from another port than the one asked, so only the address is checked. It
 * sends the list in blocks; the first one has the port. */
PLG_FN int sb_find_port(const char *ip, int wait_ms) {
    static const char key[] = "\x63sec\xF5\x64port";   /* CBOR: "sec": true, "port": */
    const size_t kl = sizeof key - 1;
    unsigned char q[] = {0x42, 1, 0, 0, 0, 0, 0xB3, 'o', 'i', 'c', 3, 'r', 'e', 's'}, d[OCF_DGRAM];
    uint64_t now = ocf_ms(), end = now + (uint64_t)wait_ms;
    struct sockaddr_in to, from;
    int fd;
    long port = 0;
    uint16_t id = (uint16_t)now;
    memcpy(q + 2, &id, 2);   /* message ID and token: a late answer to an earlier question is not taken */
    memcpy(q + 4, &id, 2);
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(SB_RES_PORT);
    if (inet_pton(AF_INET, ip, &to.sin_addr) != 1 || (fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) return 0;
    if (sendto(fd, q, sizeof q, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)sizeof q) {
        while (port < 1 && (now = ocf_ms()) < end) {
            struct pollfd pf = {fd, POLLIN, 0};
            socklen_t fl = sizeof from;
            ssize_t n;
            size_t i;
            if (poll(&pf, 1, (int)(end - now)) <= 0) continue;
            n = recvfrom(fd, d, sizeof d, 0, (struct sockaddr *)&from, &fl);
            if (n < 6 || from.sin_addr.s_addr != to.sin_addr.s_addr || (d[0] & 0xCF) != 0x42 || d[1] != 0x45
                || memcmp(d + 4, q + 4, 2)) continue;
            for (i = 6; i + kl < (size_t)n && port < 1; i++)
                if (!memcmp(d + i, key, kl)) port = ocf_cbor_uint(d + i + kl, d + n);
            break;
        }
    }
    close(fd);
    return port >= 1 && port <= 65535 ? (int)port : 0;
}

/* One request on the kept session. When it gets no answer the session is reopened and the
 * request sent once more, which does no harm: the writes are absolute. With no time left for that
 * the session stays: the bar may only be slow. The relative volume step
 * goes out once: its answer alone may have been lost, and the HW-Q900T steps again even for a
 * retransmit with the same message ID. Returns the response code, or -1 with s->c.err set. */
PLG_FN int sb_req(sb_t *s, const char *path, const unsigned char *body, size_t blen,
                  unsigned char *out, size_t cap, size_t *olen) {
    int tries, code = -1, was_up = s->c.up, max = strcmp(path, SB_VOLSTEP) ? 2 : 1;
    int wait;
    for (tries = 0; tries < max && code < 0; tries++) {
        if (tries) {
            if (!was_up) break;   /* a fresh session that failed: retrying adds nothing */
            if (sb_wait(s, SB_OPEN_MIN_MS) < SB_OPEN_MIN_MS) break;
            const char *why = s->c.err;
            sb_close(s);
            s->c.err = why;
        }
        if (sb_open(s)) return -1;
        if (!(wait = sb_wait(s, s->timeout_ms))) { s->c.err = "the bar did not answer in time"; break; }
        code = ocf_request(&s->c, path, body, blen, out, cap, olen, wait, max == 1 ? wait : SB_RTO_MS);
    }
    if (code < 0 && max == 1) {   /* the next request opens a new session */
        const char *why = s->c.err;
        sb_close(s);
        s->c.err = why;
    }
    return code;
}

/* Sends a write; 0 on any 2.xx answer */
PLG_FN int sb_put(sb_t *s, const sb_write_t *w) {
    unsigned char out[256];
    size_t olen;
    int code = sb_req(s, w->path, w->body, w->len, out, sizeof out, &olen);
    if (code >= 0 && code >> 5 != 2) s->c.err = "device refused the write";
    return code >= 0 && code >> 5 == 2 ? 0 : -1;
}

/* A true/false field of a resource: 1, 0, or -1 */
PLG_FN int sb_get_bool(sb_t *s, const char *path, const char *key) {
    unsigned char b[512];
    size_t n;
    int v;
    if (sb_req(s, path, NULL, 0, b, sizeof b, &n) != 0x45) return -1;
    v = ocf_cbor_bool(ocf_cbor_get(b, n, key));
    if (v < 0) s->c.err = "resource has no such field";
    return v;
}

/* A short text field of a resource into out; 0, or -1 */
PLG_FN int sb_get_text(sb_t *s, const char *path, const char *key, char *out, size_t cap) {
    unsigned char b[512];
    const unsigned char *p;
    uint64_t v;
    size_t n;
    if (sb_req(s, path, NULL, 0, b, sizeof b, &n) != 0x45) return -1;
    p = ocf_cbor_get(b, n, key);
    if (!p || ocf_cbor_head(&p, b + n, &v) != 3 || v >= cap || v > (uint64_t)(b + n - p)) {
        s->c.err = "resource has no such field";
        return -1;
    }
    memcpy(out, p, (size_t)v);
    out[v] = 0;
    return 0;
}

/* Reads volume and mute (and refreshes the volume cache); 0, or -1 with both left as they were */
PLG_FN int sb_read_audio(sb_t *s, int *volume, int *mute) {
    unsigned char b[512];
    size_t n;
    long v;
    int m;
    if (sb_req(s, SB_AUDIO, NULL, 0, b, sizeof b, &n) != 0x45) return -1;
    v = ocf_cbor_uint(ocf_cbor_get(b, n, "volume"), b + n);
    m = ocf_cbor_bool(ocf_cbor_get(b, n, "mute"));
    if (v < 0 || v > 100 || m < 0) { s->c.err = "audio resource has no volume or mute"; return -1; }
    *volume = s->vol = (int)v;
    *mute = m;
    s->vol_at = ocf_ms();
    return 0;
}

PLG_FN int sb_set(sb_t *s, const char *cmd, const char *arg) {
    sb_write_t w;
    if (sb_write(&w, cmd, arg)) { s->c.err = "unknown command or value"; return -1; }
    return sb_put(s, &w);
}

PLG_FN int sb_set_volume(sb_t *s, long v) {
    char t[24];   /* room for any long: gcc checks snprintf sizes */
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    snprintf(t, sizeof t, "%ld", v);
    if (sb_set(s, "volume", t)) { s->vol = -1; return -1; }
    s->vol = (int)v;
    s->vol_at = ocf_ms();
    return 0;
}

/* Volume up or down by delta in one request where it can: from the cached volume while a key
 * repeats, else one relative step; only several steps with no cache read first */
PLG_FN int sb_volume_step(sb_t *s, int delta) {
    int vol = s->vol, mute;
    if (vol >= 0 && ocf_ms() - s->vol_at <= SB_VOL_CACHE_MS) return sb_set_volume(s, vol + delta);
    if (delta == 1 || delta == -1) {
        s->vol = -1;   /* the bar knows the new volume; we do not */
        return sb_set(s, "volume", delta > 0 ? "up" : "down");
    }
    if (sb_read_audio(s, &vol, &mute)) return -1;
    return sb_set_volume(s, vol + delta);
}

/* Runs one remote command (value: for Volume). 0 done, -1 failed (s->c.err), -2 unknown. */
PLG_FN int sb_command(sb_t *s, const char *cmd, long value) {
    int i, v, mute;
    for (i = 0; sb_fixed[i][0]; i++)
        if (!strcmp(cmd, sb_fixed[i][0])) return sb_set(s, sb_fixed[i][1], sb_fixed[i][2]);
    if (!strcmp(cmd, "VolumeUp")) return sb_volume_step(s, 1);
    if (!strcmp(cmd, "VolumeDown")) return sb_volume_step(s, -1);
    if (!strcmp(cmd, "Volume")) return sb_set_volume(s, value);
    /* toggles read first, then write the opposite as an absolute value: a retried write
     * cannot toggle twice */
    if (!strcmp(cmd, "PowerToggle")) {
        if ((v = sb_get_bool(s, SB_SWITCH, "value")) < 0) return -1;
        return sb_set(s, "power", v ? "off" : "on");
    }
    if (!strcmp(cmd, "Mute")) {
        if (sb_read_audio(s, &v, &mute)) return -1;
        return sb_set(s, "mute", mute ? "off" : "on");
    }
    return -2;
}

#endif
