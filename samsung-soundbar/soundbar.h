/* Samsung soundbar commands over ocf_dtls.h: which resource each one writes and its CBOR body,
 * as LocalThings writes them (registry/capabilities/soundbar.py _media_player_write). */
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

/* shortcut: the HW-Q900T's advertised lists; read supportedModes and
 * x.com.samsung.networkaudio.supportedSoundmode at connect if another model is added */
static const char *const sb_inputs[] = {"optical", "hdmi1", "hdmi2", "bt", "wifiidle", NULL};
static const char *const sb_soundmodes[] = {"standard", "surround", "game", "adaptive sound", NULL};

typedef struct {
    const char *path;
    unsigned char body[64];
    size_t len;
} sb_write_t;

PLG_FN int sb_listed(const char *const *list, const char *v) {
    for (; *list; list++)
        if (!strcmp(*list, v)) return 1;
    return 0;
}

/* The write for one command: power on|off, mute on|off, volume 0-100, input <mode>,
 * soundmode <mode>. Returns 0, or -1 for an unknown command or value. */
PLG_FN int sb_write(sb_write_t *w, const char *cmd, const char *arg) {
    int on = !strcmp(arg, "on") ? 1 : !strcmp(arg, "off") ? 0 : -1;
    if (!strcmp(cmd, "power") && on >= 0) {
        w->path = SB_SWITCH;
        w->len = ocf_cbor_map_bool(w->body, "value", on);
    } else if (!strcmp(cmd, "mute") && on >= 0) {
        w->path = SB_AUDIO;
        w->len = ocf_cbor_map_bool(w->body, "mute", on);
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

/* Sends a write; returns 0 on any 2.xx answer, else -1 (c->err says why) */
PLG_FN int sb_send(ocf_t *c, const sb_write_t *w, int timeout_ms) {
    unsigned char out[256];
    size_t olen;
    int code = ocf_request(c, w->path, w->body, w->len, out, sizeof out, &olen, timeout_ms);
    if (code >= 0 && code >> 5 != 2) c->err = "device refused the write";
    return code >= 0 && code >> 5 == 2 ? 0 : -1;
}

/* Reads volume and mute; returns 0, or -1 */
PLG_FN int sb_read_audio(ocf_t *c, int *volume, int *mute, int timeout_ms) {
    unsigned char b[512];
    size_t n;
    long v;
    if (ocf_request(c, SB_AUDIO, NULL, 0, b, sizeof b, &n, timeout_ms) != 0x45) return -1;
    v = ocf_cbor_uint(ocf_cbor_get(b, n, "volume"), b + n);
    *mute = ocf_cbor_bool(ocf_cbor_get(b, n, "mute"));
    if (v < 0 || *mute < 0) { c->err = "audio resource has no volume or mute"; return -1; }
    *volume = (int)v;
    return 0;
}

/* Volume up or down by delta from *cache (read from the device when *cache < 0, so a repeating
 * button doesn't read every step); *cache holds the volume written. Returns 0, or -1. */
PLG_FN int sb_volume_step(ocf_t *c, int delta, int *cache, int timeout_ms) {
    sb_write_t w;
    char v[8];
    int vol = *cache, mute, next;
    if (vol < 0 && sb_read_audio(c, &vol, &mute, timeout_ms)) return -1;
    next = vol + delta < 0 ? 0 : vol + delta > 100 ? 100 : vol + delta;
    snprintf(v, sizeof v, "%d", next);
    if (sb_write(&w, "volume", v) || sb_send(c, &w, timeout_ms)) { *cache = -1; return -1; }
    *cache = next;
    return 0;
}

#endif
