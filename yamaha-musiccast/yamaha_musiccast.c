/* Yamaha MusicCast plugin (RX-V, RX-A Aventage, TSR, WXA/WXC, soundbars):
 * Two-way local network control over the Yamaha Extended Control (YXC) JSON
 * REST API (default HTTP port 80) with native UDP push events, Wake-on-LAN,
 * and SSDP discovery.
 *
 * - Single poll() loop watching the Hub AF_UNIX datagram socket, the streaming
 *   non-blocking /api/inventory socket, and an ephemeral UDP event socket
 *   advertised via X-AppName / X-AppPort headers.
 * - Reports only devices with stateSource == "plugin" (never command-only ones)
 *   and strictly obeys the Hub's 1/s rate limit.
 * - Backs off on offline receivers so commands never stall behind timeouts.
 */
#include "wol.h"
#include <ctype.h>

#define ID "yamaha-musiccast"
#define DEFAULT_PORT 80
#define MAX_DEVS 8
#define MAX_INPUTS 32
#define DEFAULT_MAX_VOL 161

#ifndef HTTP_TIMEOUT_MS
#define HTTP_TIMEOUT_MS 1500
#endif
#ifndef SUBSCRIBE_MS
#define SUBSCRIBE_MS 300000
#endif
#ifndef POLL_ACTIVE_MS
#define POLL_ACTIVE_MS 30000
#endif
#ifndef POLL_IDLE_MS
#define POLL_IDLE_MS 60000
#endif
#ifndef OFFLINE_RETRY_MS
#define OFFLINE_RETRY_MS 15000
#endif
#ifndef REPORT_MIN_GAP_MS
#define REPORT_MIN_GAP_MS 1100
#endif
#ifndef REPORT_HEARTBEAT_MS
#define REPORT_HEARTBEAT_MS 25000
#endif
#ifndef INVENTORY_MS
#define INVENTORY_MS 60000
#endif
#ifndef HUB_API_PORT
#define HUB_API_PORT 8089
#endif

typedef struct {
    const char *cmd;
    const char *val;
} map_entry_t;

static const map_entry_t s_inputs[] = {
    {"InputHDMI1",     "hdmi1"},
    {"InputHDMI2",     "hdmi2"},
    {"InputHDMI3",     "hdmi3"},
    {"InputHDMI4",     "hdmi4"},
    {"InputHDMI5",     "hdmi5"},
    {"InputHDMI6",     "hdmi6"},
    {"InputHDMI7",     "hdmi7"},
    {"InputAV1",       "av1"},
    {"InputAV2",       "av2"},
    {"InputAV3",       "av3"},
    {"InputAV4",       "av4"},
    {"InputAV5",       "av5"},
    {"InputAV6",       "av6"},
    {"InputAudio1",    "audio1"},
    {"InputAudio2",    "audio2"},
    {"InputAudio3",    "audio3"},
    {"InputAudio4",    "audio4"},
    {"InputTV",        "tv"},
    {"InputOptical1",  "optical1"},
    {"InputOptical2",  "optical2"},
    {"InputCoaxial1",  "coaxial1"},
    {"InputCoaxial2",  "coaxial2"},
    {"InputTuner",     "tuner"},
    {"InputPhono",     "phono"},
    {"InputBluetooth", "bluetooth"},
    {"InputAirPlay",   "airplay"},
    {"InputSpotify",   "spotify"},
    {"InputNetRadio",  "net_radio"},
    {"InputUSB",       "usb"},
    {"InputServer",    "server"},
    {"InputAux",       "aux"},
    {"InputMainSync",  "main_sync"},
    {NULL, NULL}
};

static const map_entry_t s_programs[] = {
    {"SoundStraight",    "straight"},
    {"SoundSurrDecoder", "surr_decoder"},
    {"Sound2chStereo",   "2ch_stereo"},
    {"Sound7chStereo",   "7ch_stereo"},
    {"SoundMovie",       "standard"},
    {"SoundSciFi",       "sci-fi"},
    {"SoundActionGame",  "action_game"},
    {"SoundMusic",       "music_video"},
    {"SoundSports",      "sports"},
    {NULL, NULL}
};

static const map_entry_t s_playback[] = {
    {"Play",          "play"},
    {"Pause",         "pause"},
    {"PlayPause",     "play_pause"},
    {"Stop",          "stop"},
    {"NextTrack",     "next"},
    {"PreviousTrack", "previous"},
    {NULL, NULL}
};

static const char *const s_netusb_inputs[] = {
    "spotify", "airplay", "net_radio", "server", "usb",
    "tidal", "deezer", "qobuz", "pandora", "bluetooth", "napster", "siriusxm", NULL
};

typedef struct {
    char name[64];
    char command[64];
} dev_input_t;

typedef struct {
    char device_id[64];
    char host[128];
    char ip_text[16];
    int port;
    char zone[16];
    char mac[24];
    int mac_learned;
    int report_state;      /* 1 ONLY when inventory reports stateSource == "plugin" */
    int seen_in_inv;
    int n_inputs;
    dev_input_t inputs[MAX_INPUTS];

    /* Live state */
    int has_state;
    int available;
    int power;             /* -1 unknown, 0 off, 1 on */
    int muted;             /* -1 unknown, 0 off, 1 on */
    int volume;            /* -1 unknown, 0..max_volume */
    int max_volume;        /* default 161 */
    char input_id[64];
    char input_name[64];
    char playing[16];      /* "", "playing", "paused", "idle" */
    int poll_fails;
    uint64_t next_poll_ms;
    uint64_t next_sub_ms;
} yxc_dev_t;

/* Non-blocking streaming /api/inventory parser (no total response size cap). */
typedef struct {
    int fd;
    int sent, nl, depth, in_str, esc, ok;
    int cap_mode;          /* 0 = skip, 1 = config {...}, 2 = inputs [...] */
    size_t hdr, len, clen, ilen;
    uint64_t deadline, next;
    char head[13], dev[4096], cfg[4096], inputs[4096];
} avr_inv_t;

static yxc_dev_t s_devs[MAX_DEVS];
static int s_ndevs = 0;
static avr_inv_t s_inv __attribute__((unused)) = { .fd = -1 };
static int s_udp_port = 0;
static uint64_t s_session __attribute__((unused)) = 1;
static uint64_t s_seq __attribute__((unused)) = 0;
static int s_report_dirty = 0;
static uint64_t s_last_report_ms __attribute__((unused)) = 0;

static void normalize_zone(const char *in, char out[16]) {
    if (!in || !in[0] || plg_streq(in, "main") || strcmp(in, "1") == 0) {
        snprintf(out, 16, "main");
    } else if (plg_streq(in, "zone2") || strcmp(in, "2") == 0) {
        snprintf(out, 16, "zone2");
    } else if (plg_streq(in, "zone3") || strcmp(in, "3") == 0) {
        snprintf(out, 16, "zone3");
    } else if (plg_streq(in, "zone4") || strcmp(in, "4") == 0) {
        snprintf(out, 16, "zone4");
    } else {
        snprintf(out, 16, "main");
    }
}

static const char *lookup_val(const map_entry_t *tbl, const char *cmd) {
    for (const map_entry_t *m = tbl; m->cmd; m++) {
        if (plg_streq(cmd, m->cmd)) return m->val;
    }
    return NULL;
}

static const char *lookup_cmd_for_input(const char *id) {
    for (const map_entry_t *m = s_inputs; m->cmd; m++) {
        if (plg_streq(id, m->val)) return m->cmd;
    }
    return NULL;
}

static int is_netusb_input(const char *input_id) {
    if (!input_id || !input_id[0]) return 0;
    for (int i = 0; s_netusb_inputs[i]; i++) {
        if (plg_streq(input_id, s_netusb_inputs[i])) return 1;
    }
    return 0;
}

static void map_input_name(const yxc_dev_t *d, const char *input_id, char *out, size_t sz) {
    out[0] = '\0';
    if (!input_id || !input_id[0]) return;
    const char *cmd_name = lookup_cmd_for_input(input_id);
    if (d->n_inputs > 0) {
        for (int i = 0; i < d->n_inputs; i++) {
            if (cmd_name && d->inputs[i].command[0] && plg_streq(d->inputs[i].command, cmd_name)) {
                snprintf(out, sz, "%s", d->inputs[i].name);
                return;
            }
            if (d->inputs[i].command[0]) {
                const char *v2 = lookup_val(s_inputs, d->inputs[i].command);
                if (v2 && plg_streq(v2, input_id)) {
                    snprintf(out, sz, "%s", d->inputs[i].name);
                    return;
                }
                if (plg_streq(d->inputs[i].command, input_id)) {
                    snprintf(out, sz, "%s", d->inputs[i].name);
                    return;
                }
            }
            if (plg_streq(d->inputs[i].name, input_id)) {
                snprintf(out, sz, "%s", d->inputs[i].name);
                return;
            }
        }
        return;
    }
    if (cmd_name) snprintf(out, sz, "%s", cmd_name);
    else snprintf(out, sz, "%s", input_id);
}

static const char *find_obj_end(const char *start) {
    int depth = 0, in_str = 0;
    for (const char *p = start; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) { p++; continue; }
            if (*p == '"') in_str = 0;
            continue;
        }
        if (*p == '"') in_str = 1;
        else if (*p == '{') depth++;
        else if (*p == '}' && --depth == 0) return p;
    }
    return NULL;
}

static void parse_inputs_list(const char *inputs_json, dev_input_t *out, int *n_out, int max_in) {
    *n_out = 0;
    if (!inputs_json || inputs_json[0] != '[') return;
    const char *p = inputs_json + 1;
    while (*p && *n_out < max_in) {
        while (*p && *p != '{' && *p != ']') {
            if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) p++;
                    p++;
                }
                if (*p == '"') p++;
                continue;
            }
            p++;
        }
        if (*p != '{') break;
        const char *oe = find_obj_end(p);
        if (!oe) break;
        size_t olen = (size_t)(oe - p + 1);
        char ibuf[512];
        if (olen >= sizeof(ibuf)) olen = sizeof(ibuf) - 1;
        memcpy(ibuf, p, olen);
        ibuf[olen] = '\0';
        char iname[64], icmd[64];
        plg_json_str(ibuf, "name", iname, sizeof(iname));
        plg_json_str(ibuf, "command", icmd, sizeof(icmd));
        if (iname[0]) {
            snprintf(out[*n_out].name, sizeof(out[0].name), "%s", iname);
            snprintf(out[*n_out].command, sizeof(out[0].command), "%s", icmd);
            (*n_out)++;
        }
        p = oe + 1;
    }
}

static int apply_status_json(yxc_dev_t *d, const char *json) {
    int old_av = d->available, old_p = d->power, old_m = d->muted;
    int old_v = d->volume, old_mv = d->max_volume;
    char old_in[64];
    snprintf(old_in, sizeof(old_in), "%s", d->input_name);

    char pwr[16], mstr[16], in_id[64];
    plg_json_str(json, "power", pwr, sizeof(pwr));
    if (plg_streq(pwr, "on")) d->power = 1;
    else if (plg_streq(pwr, "standby")) d->power = 0;

    long mv = plg_json_int(json, "max_volume", -1);
    if (mv > 0) d->max_volume = (int)mv;
    long v = plg_json_int(json, "volume", -1);
    if (v >= 0) d->volume = (int)v;

    plg_json_str(json, "mute", mstr, sizeof(mstr));
    if (plg_streq(mstr, "true")) d->muted = 1;
    else if (plg_streq(mstr, "false")) d->muted = 0;

    plg_json_str(json, "input", in_id, sizeof(in_id));
    if (in_id[0]) {
        snprintf(d->input_id, sizeof(d->input_id), "%s", in_id);
        map_input_name(d, d->input_id, d->input_name, sizeof(d->input_name));
    }

    if (!is_netusb_input(d->input_id) || d->power != 1) {
        d->playing[0] = '\0';
    }

    d->available = 1;
    d->has_state = 1;
    int changed = (old_av != d->available || old_p != d->power || old_m != d->muted ||
                   old_v != d->volume || old_mv != d->max_volume || strcmp(old_in, d->input_name) != 0);
    if (changed && d->report_state) s_report_dirty = 1;
    return changed ? 1 : 0;
}

/* Hub device_state.c accepts only "playing", "paused", "idle", or null. */
static void apply_playinfo_json(yxc_dev_t *d, const char *json) {
    char pb[24], old_pb[16];
    snprintf(old_pb, sizeof(old_pb), "%s", d->playing);
    plg_json_str(json, "playback", pb, sizeof(pb));
    if (plg_streq(pb, "play") || plg_streq(pb, "fast_forward") || plg_streq(pb, "fast_reverse")) {
        snprintf(d->playing, sizeof(d->playing), "playing");
    } else if (plg_streq(pb, "pause")) {
        snprintf(d->playing, sizeof(d->playing), "paused");
    } else if (plg_streq(pb, "stop")) {
        snprintf(d->playing, sizeof(d->playing), "idle");
    }
    if (d->report_state && strcmp(old_pb, d->playing) != 0) s_report_dirty = 1;
}

static int apply_udp_event(yxc_dev_t *d, const char *pkt) {
    int flags = 0;
    char zkey[24];
    snprintf(zkey, sizeof(zkey), "\"%s\":", d->zone);
    const char *zp = strstr(pkt, zkey);
    if (zp) {
        const char *os = strchr(zp + strlen(zkey), '{');
        const char *oe = os ? find_obj_end(os) : NULL;
        if (os && oe) {
            size_t olen = (size_t)(oe - os + 1);
            char zbuf[1024];
            if (olen >= sizeof(zbuf)) olen = sizeof(zbuf) - 1;
            memcpy(zbuf, os, olen);
            zbuf[olen] = '\0';
            apply_status_json(d, zbuf);
            char upd[16];
            plg_json_str(zbuf, "status_updated", upd, sizeof(upd));
            if (plg_streq(upd, "true")) flags |= 1;
        }
    }
    const char *np = strstr(pkt, "\"netusb\":");
    if (np) {
        const char *os = strchr(np + 9, '{');
        const char *oe = os ? find_obj_end(os) : NULL;
        if (os && oe) {
            size_t olen = (size_t)(oe - os + 1);
            char nbuf[512];
            if (olen >= sizeof(nbuf)) olen = sizeof(nbuf) - 1;
            memcpy(nbuf, os, olen);
            nbuf[olen] = '\0';
            char upd[16];
            plg_json_str(nbuf, "play_info_updated", upd, sizeof(upd));
            if (plg_streq(upd, "true")) flags |= 2;
        }
    }
    return flags;
}

static int yxc_get(const char *host, int port, const char *path, int subscribe, char *resp, size_t resp_sz) {
    char hdrs[128] = "";
    if (subscribe && s_udp_port > 0) {
        snprintf(hdrs, sizeof(hdrs), "X-AppName: MusicCast/1.0\r\nX-AppPort: %d\r\n", s_udp_port);
    }
    int code = plg_http(host, port, "GET", path, hdrs, NULL, resp, resp_sz, HTTP_TIMEOUT_MS);
    if (code < 0) return -2;
    if (code != 200) return -1;
    long rcode = plg_json_int(resp, "response_code", 0);
    return rcode == 0 ? 0 : -1;
}

static int poll_netusb(yxc_dev_t *d) {
    char resp[2048];
    if (yxc_get(d->host, d->port, "/YamahaExtendedControl/v1/netusb/getPlayInfo", 0, resp, sizeof(resp)) != 0) {
        return -1;
    }
    apply_playinfo_json(d, resp);
    return 0;
}

static int poll_dev_status(yxc_dev_t *d, int subscribe) {
    char path[96], resp[2048];
    snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/getStatus", d->zone);
    int rc = yxc_get(d->host, d->port, path, subscribe, resp, sizeof(resp));
    uint64_t now = plg_mono_ms();
    if (rc != 0) {
        d->poll_fails++;
        int shift = d->poll_fails > 3 ? 2 : (d->poll_fails - 1);
        uint64_t backoff = (uint64_t)OFFLINE_RETRY_MS << shift;
        if (backoff > 60000) backoff = 60000;
        d->next_poll_ms = now + backoff;
        d->next_sub_ms = now + backoff;
        if (d->available) {
            d->available = 0;
            d->playing[0] = '\0';
            if (d->report_state) s_report_dirty = 1;
        }
        return rc;
    }
    d->poll_fails = 0;
    if (!d->mac_learned) {
        wol_learn(plg_data_dir(ID), d->host);
        d->mac_learned = 1;
    }
    apply_status_json(d, resp);
    if (d->power == 1 && is_netusb_input(d->input_id)) {
        poll_netusb(d);
    }
    d->next_poll_ms = now + (d->power == 1 ? POLL_ACTIVE_MS : POLL_IDLE_MS);
    if (subscribe || !d->next_sub_ms) d->next_sub_ms = now + SUBSCRIBE_MS;
    return 0;
}

static int execute_cmd(yxc_dev_t *d, const plg_msg_t *m, int *used_wol, char *err, size_t err_sz) {
    char path[192], resp[1024];
    err[0] = '\0';
    if (used_wol) *used_wol = 0;
    if (m->is_release) return 0;

    int repeatable = plg_streq(m->command, "VolumeUp") || plg_streq(m->command, "VolumeDown");
    if (m->is_repeat && !repeatable) return 0;

    if (plg_streq(m->command, "WakeOnLan")) {
        if (wol_wake(plg_data_dir(ID), d->host, d->mac, NULL, 0) == 0) {
            if (used_wol) *used_wol = 1;
            return 0;
        }
        snprintf(err, err_sz, "no MAC address for Wake-on-LAN");
        return -1;
    }

    if (plg_streq(m->command, "PowerOn")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setPower?power=on", d->zone);
        int rc = yxc_get(d->host, d->port, path, 0, resp, sizeof(resp));
        if (rc == 0) return 0;
        if (rc == -2 && wol_wake(plg_data_dir(ID), d->host, d->mac, NULL, 0) == 0) {
            printf("[*] " ID ": sent Wake-on-LAN to %s\n", d->host);
            if (used_wol) *used_wol = 1;
            return 0;
        }
        snprintf(err, err_sz, "PowerOn failed");
        return -1;
    }
    if (plg_streq(m->command, "PowerOff")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setPower?power=standby", d->zone);
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "PowerOff failed"), -1);
    }
    if (plg_streq(m->command, "PowerToggle") || plg_streq(m->command, "Power")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setPower?power=toggle", d->zone);
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "PowerToggle failed"), -1);
    }
    if (plg_streq(m->command, "VolumeUp") || plg_streq(m->command, "VolumeDown")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setVolume?volume=%s",
                 d->zone, plg_streq(m->command, "VolumeUp") ? "up" : "down");
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setVolume failed"), -1);
    }
    if (plg_streq(m->command, "Volume")) {
        /* Slider range is 0..100 (percent) mapped linearly onto 0..max_volume. */
        int cap = d->max_volume > 0 ? d->max_volume : DEFAULT_MAX_VOL;
        long val = m->value;
        if (val < 0) val = 0;
        if (val > 100) val = 100;
        int target = (int)((val * (long)cap + 50) / 100);
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setVolume?volume=%d", d->zone, target);
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setVolume failed"), -1);
    }
    if (plg_streq(m->command, "MuteOn") || plg_streq(m->command, "MuteOff")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setMute?enable=%s",
                 d->zone, plg_streq(m->command, "MuteOn") ? "true" : "false");
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setMute failed"), -1);
    }
    if (plg_streq(m->command, "MuteToggle") || plg_streq(m->command, "VolumeMute") || plg_streq(m->command, "Mute")) {
        if (d->muted < 0 && poll_dev_status(d, 0) != 0) {
            snprintf(err, err_sz, "cannot query mute state");
            return -1;
        }
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setMute?enable=%s",
                 d->zone, d->muted == 1 ? "false" : "true");
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setMute failed"), -1);
    }

    const char *in_id = lookup_val(s_inputs, m->command);
    if (!in_id && plg_prefix(m->command, "Input:")) in_id = m->command + 6;
    if (in_id && in_id[0]) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setInput?input=%s", d->zone, in_id);
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setInput failed"), -1);
    }

    const char *prog = lookup_val(s_programs, m->command);
    if (!prog && plg_prefix(m->command, "SoundProgram:")) prog = m->command + 13;
    if (prog && prog[0]) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setSoundProgram?program=%s", d->zone, prog);
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setSoundProgram failed"), -1);
    }

    if (plg_streq(m->command, "DirectOn") || plg_streq(m->command, "DirectOff")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setDirect?enable=%s",
                 d->zone, plg_streq(m->command, "DirectOn") ? "true" : "false");
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setDirect failed"), -1);
    }
    if (plg_streq(m->command, "PureDirectOn") || plg_streq(m->command, "PureDirectOff")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setPureDirect?enable=%s",
                 d->zone, plg_streq(m->command, "PureDirectOn") ? "true" : "false");
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setPureDirect failed"), -1);
    }
    if (plg_streq(m->command, "EnhancerOn") || plg_streq(m->command, "EnhancerOff")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setEnhancer?enable=%s",
                 d->zone, plg_streq(m->command, "EnhancerOn") ? "true" : "false");
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setEnhancer failed"), -1);
    }
    if (plg_streq(m->command, "ExtraBassOn") || plg_streq(m->command, "ExtraBassOff")) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/setExtraBass?enable=%s",
                 d->zone, plg_streq(m->command, "ExtraBassOn") ? "true" : "false");
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setExtraBass failed"), -1);
    }
    if (plg_prefix(m->command, "Scene") && m->command[5] >= '1' && m->command[5] <= '4' && !m->command[6]) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s/recallScene?num=%c", d->zone, m->command[5]);
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "recallScene failed"), -1);
    }

    const char *pb = lookup_val(s_playback, m->command);
    if (pb) {
        snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/netusb/setPlayback?playback=%s", pb);
        return yxc_get(d->host, d->port, path, 0, resp, sizeof(resp)) == 0 ? 0 :
               (snprintf(err, err_sz, "setPlayback failed"), -1);
    }

    snprintf(err, err_sz, "unknown command");
    return -1;
}

static yxc_dev_t *upsert_dev(const char *dev_id, const char *host, int port,
                             const char *zone, const char *mac, int from_inventory) {
    if (!dev_id || !dev_id[0] || !host || !host[0]) return NULL;
    yxc_dev_t *d = NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].device_id, dev_id) == 0) { d = &s_devs[i]; break; }
    }
    if (!d) {
        if (s_ndevs >= MAX_DEVS) return NULL;
        d = &s_devs[s_ndevs++];
        memset(d, 0, sizeof(*d));
        snprintf(d->device_id, sizeof(d->device_id), "%s", dev_id);
        d->power = -1;
        d->muted = -1;
        d->volume = -1;
        d->max_volume = DEFAULT_MAX_VOL;
        d->report_state = from_inventory ? 1 : 0;
        d->seen_in_inv = from_inventory ? 1 : 0;
    } else if (from_inventory) {
        d->report_state = 1;
        d->seen_in_inv = 1;
    }
    int host_changed = (strcmp(d->host, host) != 0);
    if (host_changed) {
        d->mac_learned = 0;
        d->next_poll_ms = 0;
        d->next_sub_ms = 0;
        d->poll_fails = 0;
        snprintf(d->host, sizeof(d->host), "%s", host);
    }
    if (d->report_state && (host_changed || from_inventory || !d->ip_text[0])) {
        plg_resolve_ipv4_text(d->host, d->ip_text);
    }
    d->port = (port > 0 && port <= 65535) ? port : DEFAULT_PORT;
    normalize_zone(zone, d->zone);
    if (mac && mac[0]) snprintf(d->mac, sizeof(d->mac), "%s", mac);
    return d;
}

static void on_inv_device(const char *dev, const char *cfg, const char *inputs) {
    char plug[48], ss[24];
    plg_json_str(dev, "plugin", plug, sizeof(plug));
    plg_json_str(dev, "stateSource", ss, sizeof(ss));
    if (strcmp(plug, ID) != 0 || !plg_streq(ss, "plugin")) return;

    char dev_id[64], host[128], mac[24], zstr[16];
    plg_json_str(dev, "id", dev_id, sizeof(dev_id));
    const char *psrc = cfg[0] ? cfg : dev;
    plg_json_str(psrc, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(psrc, "ip_address", host, sizeof(host));
    plg_json_str(psrc, "mac", mac, sizeof(mac));
    plg_json_str(psrc, "zone", zstr, sizeof(zstr));
    long cp = plg_json_int(psrc, "port", DEFAULT_PORT);
    yxc_dev_t *d = upsert_dev(dev_id, host, (int)cp, zstr, mac, 1);
    if (d && inputs && inputs[0]) {
        parse_inputs_list(inputs, d->inputs, &d->n_inputs, MAX_INPUTS);
    }
}

static void avr_inv_start(avr_inv_t *v) {
    struct sockaddr_in sin;
    memset(v, 0, sizeof(*v));
    v->next = plg_mono_ms() + INVENTORY_MS;
    v->deadline = plg_mono_ms() + 5000;
    for (int i = 0; i < s_ndevs; i++) s_devs[i].seen_in_inv = 0;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(HUB_API_PORT);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    v->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (v->fd < 0) {
        v->next = plg_mono_ms() + 5000;
        return;
    }
    fcntl(v->fd, F_SETFL, fcntl(v->fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(v->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        close(v->fd);
        v->fd = -1;
        v->next = plg_mono_ms() + 5000;
    }
}

static void avr_inv_char(avr_inv_t *v, char c) {
    if (v->hdr < sizeof(v->head) - 1) v->head[v->hdr++] = c;
    if (v->nl < 2) {
        if (c != '\r') v->nl = (c == '\n') ? v->nl + 1 : 0;
        return;
    }
    if (!v->in_str && isspace((unsigned char)c)) return;
    int keep = (v->depth == 3);
    int in_cfg = (v->depth >= 4 && v->cap_mode == 1);
    int in_inp = (v->depth >= 4 && v->cap_mode == 2);

    if (v->in_str) {
        if (v->esc) v->esc = 0;
        else if (c == '\\') v->esc = 1;
        else if (c == '"') v->in_str = 0;
    } else if (c == '"') {
        v->in_str = 1;
    } else if (c == '{' || c == '[') {
        v->depth++;
        if (v->depth == 3) {
            v->len = v->clen = v->ilen = 0;
            v->cap_mode = 0;
        } else if (v->depth == 4) {
            if (c == '{' && v->len >= 9 && memcmp(v->dev + v->len - 9, "\"config\":", 9) == 0) {
                v->cap_mode = 1;
                in_cfg = 1;
            } else if (c == '[' && v->len >= 9 && memcmp(v->dev + v->len - 9, "\"inputs\":", 9) == 0) {
                v->cap_mode = 2;
                in_inp = 1;
            }
            keep = 1;
        }
    } else if ((c == '}' || c == ']') && v->depth > 0) {
        v->depth--;
        if (v->depth == 3) {
            keep = 1;
            v->cap_mode = 0;
        } else if (v->depth == 2) {
            if (v->len < sizeof(v->dev) - 1 && v->clen < sizeof(v->cfg) - 1) {
                v->dev[v->len] = '\0';
                v->cfg[v->clen] = '\0';
                v->inputs[v->ilen] = '\0';
                on_inv_device(v->dev, v->cfg,
                              v->ilen < sizeof(v->inputs) - 1 ? v->inputs : "");
            }
        } else if (v->depth == 0) {
            v->ok = 1;
        }
    }

    if (keep && v->len < sizeof(v->dev) - 1) v->dev[v->len++] = c;
    if (in_cfg && v->clen < sizeof(v->cfg) - 1) v->cfg[v->clen++] = c;
    if (in_inp && v->ilen < sizeof(v->inputs) - 1) v->inputs[v->ilen++] = c;
}

static void prune_unseen_report_devs(void) {
    int w = 0, removed = 0;
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].report_state && !s_devs[i].seen_in_inv) {
            removed = 1;
            continue;
        }
        if (w != i) s_devs[w] = s_devs[i];
        w++;
    }
    s_ndevs = w;
    if (removed) s_report_dirty = 1;
}

static int avr_inv_step(avr_inv_t *v, short revents) {
    static const char get[] = "GET /api/inventory HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    int over = plg_mono_ms() >= v->deadline;
    if (!over && !revents) return 0;
    if (!over && !v->sent) {
        v->sent = (send(v->fd, get, sizeof(get) - 1, MSG_NOSIGNAL) == (ssize_t)sizeof(get) - 1);
        if (v->sent) return 0;
        over = 1;
    }
    if (!over) {
        char buf[4096];
        ssize_t n = recv(v->fd, buf, sizeof(buf), 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
        for (ssize_t i = 0; i < n && !v->ok; i++) avr_inv_char(v, buf[i]);
        if (n > 0 && !v->ok) return 0;
    }
    close(v->fd);
    v->fd = -1;
    if (v->ok && v->hdr == sizeof(v->head) - 1 && strncmp(v->head + 8, " 200", 4) == 0) {
        prune_unseen_report_devs();
        return 1;
    }
    v->next = plg_mono_ms() + 5000;
    return 0;
}

static void maybe_report(void) {
    const char *hub_sock = getenv("HARMONY_HUB_SOCKET");
    if (s_ndevs == 0 || !hub_sock || !hub_sock[0]) return;
    uint64_t now = plg_mono_ms();
    int due_hb = (s_last_report_ms && now - s_last_report_ms >= REPORT_HEARTBEAT_MS);
    if (!s_report_dirty && !due_hb) return;
    if (s_last_report_ms && now - s_last_report_ms < REPORT_MIN_GAP_MS) return;

    char states[3072];
    size_t pos = 0;
    states[pos++] = '[';
    int count = 0;
    for (int i = 0; i < s_ndevs && pos + 256 < sizeof(states); i++) {
        const yxc_dev_t *d = &s_devs[i];
        if (!d->report_state || !d->has_state) continue;
        char esc_id[128], esc_in[128];
        plg_json_escape(d->device_id, esc_id, sizeof(esc_id));
        plg_json_escape(d->input_name, esc_in, sizeof(esc_in));
        const char *pwr = !d->available ? "unknown" : d->power == 1 ? "on" : d->power == 0 ? "off" : "unknown";
        if (count > 0) states[pos++] = ',';
        count++;
        pos += (size_t)snprintf(states + pos, sizeof(states) - pos,
                                "{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\"",
                                esc_id, d->available ? "true" : "false", pwr);
        if (d->available && d->input_name[0]) {
            pos += (size_t)snprintf(states + pos, sizeof(states) - pos, ",\"input\":\"%s\"", esc_in);
        } else {
            pos += (size_t)snprintf(states + pos, sizeof(states) - pos, ",\"input\":null");
        }
        if (d->available && d->volume >= 0 && d->max_volume > 0) {
            double norm = (double)d->volume / (double)d->max_volume;
            if (norm > 1.0) norm = 1.0;
            pos += (size_t)snprintf(states + pos, sizeof(states) - pos,
                                    ",\"volume\":%.3f,\"muted\":%s",
                                    norm, d->muted == 1 ? "true" : "false");
        }
        if (d->available && d->playing[0]) {
            pos += (size_t)snprintf(states + pos, sizeof(states) - pos,
                                    ",\"playing\":\"%s\"", d->playing);
        }
        states[pos++] = '}';
    }
    if (count == 0) {
        s_report_dirty = 0;
        return;
    }
    if (pos + 2 < sizeof(states)) {
        states[pos++] = ']';
        states[pos] = '\0';
        s_seq++;
        plg_state_send(-1, ID, s_session, s_seq, states);
        s_last_report_ms = now;
        s_report_dirty = 0;
    }
}

static void xml_tag_ci(const char *xml, const char *tag, char *out, size_t sz) {
    out[0] = '\0';
    char open_t[64], close_t[64];
    snprintf(open_t, sizeof(open_t), "<%s>", tag);
    snprintf(close_t, sizeof(close_t), "</%s>", tag);
    const char *s = strcasestr(xml, open_t);
    if (!s) return;
    s += strlen(open_t);
    const char *e = strcasestr(s, close_t);
    if (!e || e <= s) return;
    size_t n = (size_t)(e - s);
    if (n >= sz) n = sz - 1;
    memcpy(out, s, n);
    out[n] = '\0';
}

static int parse_http_url(const char *url, char *host, size_t hsz, int *port, char *path, size_t psz) {
    if (!url || strncasecmp(url, "http://", 7) != 0) return -1;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : p + strlen(p);
    const char *colon = memchr(p, ':', (size_t)(host_end - p));
    size_t hlen = colon ? (size_t)(colon - p) : (size_t)(host_end - p);
    if (hlen == 0 || hlen >= hsz) return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    *port = colon ? atoi(colon + 1) : 80;
    if (*port <= 0 || *port > 65535) *port = 80;
    snprintf(path, psz, "%s", slash ? slash : "/");
    return 0;
}

typedef struct {
    char host[64];
    char name[96];
    char model[64];
} ssdp_dev_t;

static int discover_yamaha_devices(ssdp_dev_t *out, int max_out, int wait_ms) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in maddr;
    memset(&maddr, 0, sizeof(maddr));
    maddr.sin_family = AF_INET;
    maddr.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &maddr.sin_addr);

    static const char msearch[] =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 2\r\n"
        "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n"
        "\r\n";
    (void)sendto(fd, msearch, strlen(msearch), 0, (struct sockaddr *)&maddr, sizeof(maddr));

    int found = 0;
    uint64_t deadline = plg_mono_ms() + (uint64_t)(wait_ms > 0 ? wait_ms : 2500);
    while (found < max_out) {
        uint64_t now = plg_mono_ms();
        if (now >= deadline) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        if (poll(&pfd, 1, (int)(deadline - now)) <= 0) break;
        char pkt[2048];
        ssize_t n = recvfrom(fd, pkt, sizeof(pkt) - 1, 0, NULL, NULL);
        if (n <= 0) continue;
        pkt[n] = '\0';
        const char *lp = strcasestr(pkt, "\nLOCATION:");
        if (!lp) lp = strcasestr(pkt, "\rLOCATION:");
        if (!lp) continue;
        lp += 10;
        while (*lp == ' ' || *lp == '\t') lp++;
        char loc[256];
        size_t i = 0;
        while (*lp && *lp != '\r' && *lp != '\n' && i + 1 < sizeof(loc)) loc[i++] = *lp++;
        loc[i] = '\0';

        char xml_host[64], xml_path[192], xml[4096];
        int xml_port = 80;
        if (parse_http_url(loc, xml_host, sizeof(xml_host), &xml_port, xml_path, sizeof(xml_path)) != 0) continue;
        int dup = 0;
        for (int k = 0; k < found; k++) {
            if (strcmp(out[k].host, xml_host) == 0) { dup = 1; break; }
        }
        if (dup) continue;
        if (plg_http(xml_host, xml_port, "GET", xml_path, "", NULL, xml, sizeof(xml), 1200) != 200) continue;

        char mfg[64], name[96], model[64], info[1024];
        xml_tag_ci(xml, "manufacturer", mfg, sizeof(mfg));
        if (!strcasestr(mfg, "Yamaha") && !strcasestr(xml, "X_yxcControlURL")) continue;
        if (yxc_get(xml_host, DEFAULT_PORT, "/YamahaExtendedControl/v1/system/getDeviceInfo", 0, info, sizeof(info)) != 0) {
            continue;
        }
        xml_tag_ci(xml, "friendlyName", name, sizeof(name));
        plg_json_str(info, "model_name", model, sizeof(model));
        if (!model[0]) xml_tag_ci(xml, "modelName", model, sizeof(model));
        snprintf(out[found].host, sizeof(out[0].host), "%s", xml_host);
        snprintf(out[found].name, sizeof(out[0].name), "%s", name[0] ? name : xml_host);
        snprintf(out[found].model, sizeof(out[0].model), "%s", model[0] ? model : "Yamaha MusicCast");
        found++;
    }
    close(fd);
    return found;
}

static int open_udp_event_socket(int *port_out) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        close(fd);
        return -1;
    }
    socklen_t sl = sizeof(sin);
    if (getsockname(fd, (struct sockaddr *)&sin, &sl) != 0) {
        close(fd);
        return -1;
    }
    *port_out = ntohs(sin.sin_port);
    return fd;
}

static void handle_dgram(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (strcmp(m.action, "start_pair") == 0) {
        ssdp_dev_t devs[8];
        int n = discover_yamaha_devices(devs, 8, 2500);
        if (n <= 0) {
            plg_status(ID, 0, "start_pair", "error",
                       "No Yamaha MusicCast device answered on the LAN. "
                       "Enter its IP address manually.", "");
            return;
        }
        char esc_host[96], cfg[256], msg[384];
        plg_json_escape(devs[0].host, esc_host, sizeof(esc_host));
        snprintf(cfg, sizeof(cfg), "\"host\":\"%s\",\"port\":80,\"zone\":\"main\"", esc_host);
        snprintf(msg, sizeof(msg), "Found %s (%s) at %s%s",
                 devs[0].name, devs[0].model, devs[0].host,
                 n > 1 ? " (more found via --discover)" : "");
        plg_status(ID, 1, "start_pair", "done", msg, cfg);
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    char mac[24], zstr[16], err[128];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    plg_json_str(buf, "zone", zstr, sizeof(zstr));
    long cp = plg_json_int(buf, "port", DEFAULT_PORT);
    yxc_dev_t *d = upsert_dev(m.device_id[0] ? m.device_id : "0", m.host, (int)cp, zstr, mac, 0);
    if (!d) { plg_reply(-1, &m, 0, "device limit reached"); return; }

    int used_wol = 0;
    int rc = execute_cmd(d, &m, &used_wol, err, sizeof(err));
    plg_reply(-1, &m, rc == 0, rc == 0 ? "" : err);
    if (rc == 0 && !used_wol && !m.is_repeat && !m.is_release && d->report_state) {
        /* Poll next tick and send once REPORT_MIN_GAP_MS permits. */
        d->next_poll_ms = 0;
    }
}

static void handle_udp_packet(int udp_fd) {
    char pkt[2048];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ssize_t n = recvfrom(udp_fd, pkt, sizeof(pkt) - 1, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0) return;
    pkt[n] = '\0';
    char ip[16];
    if (!inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip))) return;
    int matched = 0;
    for (int i = 0; i < s_ndevs; i++) {
        if (!s_devs[i].report_state) continue;
        if (s_devs[i].ip_text[0] && strcmp(s_devs[i].ip_text, ip) == 0) {
            matched = 1;
            int flags = apply_udp_event(&s_devs[i], pkt);
            if (flags & 1) poll_dev_status(&s_devs[i], 0);
            if ((flags & 2) && s_devs[i].power == 1) poll_netusb(&s_devs[i]);
        }
    }
    if (!matched) {
        static uint64_t s_last_udp_resolve_ms = 0;
        uint64_t now = plg_mono_ms();
        if (!s_last_udp_resolve_ms || now - s_last_udp_resolve_ms >= 30000) {
            s_last_udp_resolve_ms = now;
            for (int i = 0; i < s_ndevs; i++) {
                if (!s_devs[i].report_state) continue;
                plg_resolve_ipv4_text(s_devs[i].host, s_devs[i].ip_text);
                if (s_devs[i].ip_text[0] && strcmp(s_devs[i].ip_text, ip) == 0) {
                    int flags = apply_udp_event(&s_devs[i], pkt);
                    if (flags & 1) poll_dev_status(&s_devs[i], 0);
                    if ((flags & 2) && s_devs[i].power == 1) poll_netusb(&s_devs[i]);
                }
            }
        }
    }
    maybe_report();
}

static int run_discover(int wait_ms) {
    ssdp_dev_t devs[16];
    int n = discover_yamaha_devices(devs, 16, wait_ms);
    if (n == 0) {
        printf("[-] No Yamaha MusicCast devices discovered.\n");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        printf("[+] %s | model=%s | %s:%d\n", devs[i].name, devs[i].model, devs[i].host, DEFAULT_PORT);
    }
    return 0;
}

static int run_probe(const char *host, int port, const char *zone) {
    yxc_dev_t d;
    memset(&d, 0, sizeof(d));
    snprintf(d.host, sizeof(d.host), "%s", host);
    d.port = port;
    normalize_zone(zone, d.zone);
    d.power = -1;
    d.muted = -1;
    d.volume = -1;
    d.max_volume = DEFAULT_MAX_VOL;
    if (poll_dev_status(&d, 0) != 0) {
        printf("[-] %s:%d unreachable\n", host, port);
        return 1;
    }
    printf("[+] %s:%d zone=%s power=%s volume=%d/%d muted=%s input=%s%s%s\n",
           host, port, d.zone,
           d.power == 1 ? "on" : d.power == 0 ? "off" : "unknown",
           d.volume, d.max_volume, d.muted == 1 ? "on" : "off",
           d.input_id[0] ? d.input_id : "(none)",
           d.playing[0] ? " playing=" : "", d.playing);
    return 0;
}

#ifndef YAMAHA_MUSICCAST_TEST
int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--discover") == 0) {
        int wait_ms = argc >= 3 ? atoi(argv[2]) : 2500;
        return run_discover(wait_ms > 0 ? wait_ms : 2500);
    }
    if (argc >= 3 && strcmp(argv[1], "--probe") == 0) {
        int port = argc >= 4 ? atoi(argv[3]) : DEFAULT_PORT;
        const char *zone = argc >= 5 ? argv[4] : "main";
        return run_probe(argv[2], port > 0 ? port : DEFAULT_PORT, zone);
    }

    char sock_path[108];
    int hub_fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (hub_fd < 0) return 1;

    int udp_fd = open_udp_event_socket(&s_udp_port);
    if (udp_fd >= 0) {
        printf("[*] " ID ": listening for YXC UDP events on port %d\n", s_udp_port);
    }

    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);
    if (s_session == 0) s_session = 1;

    avr_inv_start(&s_inv);

    while (plg_running) {
        struct pollfd pfds[3];
        int pmap[3];
        int nfds = 0;
        pfds[nfds].fd = hub_fd;
        pfds[nfds].events = POLLIN;
        pmap[nfds] = 0;
        nfds++;
        if (udp_fd >= 0) {
            pfds[nfds].fd = udp_fd;
            pfds[nfds].events = POLLIN;
            pmap[nfds] = 1;
            nfds++;
        }
        if (s_inv.fd >= 0) {
            pfds[nfds].fd = s_inv.fd;
            pfds[nfds].events = s_inv.sent ? POLLIN : POLLOUT;
            pmap[nfds] = 2;
            nfds++;
        }
        int pr = poll(pfds, (nfds_t)nfds, 100);
        if (pr > 0) {
            for (int k = 0; k < nfds; k++) {
                if (!pfds[k].revents) continue;
                if (pmap[k] == 0 && (pfds[k].revents & POLLIN)) {
                    char buf[4096];
                    ssize_t n = recv(hub_fd, buf, sizeof(buf) - 1, 0);
                    if (n > 0) { buf[n] = '\0'; handle_dgram(buf); }
                } else if (pmap[k] == 1 && (pfds[k].revents & POLLIN)) {
                    handle_udp_packet(udp_fd);
                } else if (pmap[k] == 2 && s_inv.fd >= 0) {
                    avr_inv_step(&s_inv, pfds[k].revents);
                }
            }
        } else if (s_inv.fd >= 0) {
            avr_inv_step(&s_inv, 0);
        }
        uint64_t now = plg_mono_ms();
        if (s_inv.fd < 0 && now >= s_inv.next) {
            avr_inv_start(&s_inv);
        }
        /* Poll at most one due report_state device per tick with offline backoff. */
        yxc_dev_t *best = NULL;
        uint64_t best_due = 0;
        int best_sub = 0;
        for (int i = 0; i < s_ndevs; i++) {
            yxc_dev_t *d = &s_devs[i];
            if (!d->report_state) continue;
            int need_sub = (now >= d->next_sub_ms);
            uint64_t due = (need_sub && d->next_sub_ms < d->next_poll_ms) ? d->next_sub_ms : d->next_poll_ms;
            if (now < due) continue;
            if (!best || due < best_due) {
                best = d;
                best_due = due;
                best_sub = need_sub;
            }
        }
        if (best) poll_dev_status(best, best_sub);
        maybe_report();
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    if (udp_fd >= 0) close(udp_fd);
    close(hub_fd);
    unlink(sock_path);
    return 0;
}
#endif
