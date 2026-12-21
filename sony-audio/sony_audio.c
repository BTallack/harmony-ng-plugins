/* Sony Audio Control API plugin (STR-AN1000, STR-AZ*, STR-DN*, HT-*, SRS-*):
 * Two-way local network control over JSON-RPC HTTP (default TCP port 10000).
 *
 * - Commands: PowerOn, PowerOff, PowerToggle, WakeOnLan, VolumeUp, VolumeDown,
 *   VolumeMute/Mute, MuteOn, MuteOff, Volume (range slider 0..maxVolume),
 *   discrete inputs (InputGAME, InputMEDIABOX, InputBDDVD, InputSATCATV,
 *   InputVIDEO, InputVIDEO1, InputVIDEO2, InputAUX, InputSACDCD, InputBT, InputTV,
 *   InputHDMI1..6, InputSource, or Input:<uri>), and sound fields (Sound2chStereo,
 *   SoundDirect, SoundAFD, SoundMultiStereo, SoundMovie, SoundDolby, SoundDTSX,
 *   SoundAudioEnhancer, or SoundField:<value>).
 * - Compatibility: falls back from API v1.1/v1.2 to v1.0 (boolean status/mute
 *   and empty output URI) for older SongPal AVRs and soundbars (STR-DN1080/1070/
 *   1060/1050/860, HT-*, SRS-*).
 * - Wake-on-LAN: learns the receiver's MAC from ARP on successful RPC and sends
 *   a magic packet on PowerOn when HTTP is unreachable (EU/Eco standby models).
 * - Replies: echoes optional request "id" to HARMONY_HUB_SOCKET (plugin_reply).
 * - Two-way state: discovers devices owned by sony-audio from GET /api/inventory
 *   (loopback, HTTP/1.0, no token needed) and reports device_state (available,
 *   power, input, volume 0.0..1.0, muted) to HARMONY_HUB_SOCKET.
 */
#include "wol.h"

#define ID "sony-audio"
#define HTTP_MS 1500
#define MAX_DEVS 4
#define MAX_INPUTS 16

#ifndef POLL_ACTIVE_MS
#define POLL_ACTIVE_MS 2000
#endif
#ifndef POLL_IDLE_MS
#define POLL_IDLE_MS 10000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef MIN_REPORT_GAP_MS
#define MIN_REPORT_GAP_MS 1050
#endif
#ifndef INV_REFRESH_MS
#define INV_REFRESH_MS 30000
#endif
#ifndef SONY_AUDIO_PORT
#define SONY_AUDIO_PORT 10000
#endif
#ifndef HUB_API_PORT
#define HUB_API_PORT 8089
#endif

typedef struct {
    const char *cmd;
    const char *uri;
} input_map_t;

static const input_map_t s_inputs[] = {
    /* AVRs (STR-AN1000, STR-AZ*, STR-DN*) */
    {"InputGAME",      "extInput:game"},
    {"InputMEDIABOX",  "extInput:mediaBox"},
    {"InputBDDVD",     "extInput:bd-dvd"},
    {"InputBd/Dvd",    "extInput:bd-dvd"},
    {"InputSATCATV",   "extInput:sat-catv"},
    {"InputSat/Catv",  "extInput:sat-catv"},
    {"InputVIDEO",     "extInput:video"},
    {"InputVIDEO1",    "extInput:video?port=1"},
    {"InputVIDEO2",    "extInput:video?port=2"},
    {"InputAUX",       "extInput:line"},
    {"InputLINE",      "extInput:line"},
    {"InputSACDCD",    "extInput:sacd-cd"},
    {"InputSa-Cd/Cd",  "extInput:sacd-cd"},
    {"InputBT",        "extInput:btAudio"},
    {"InputBluetooth", "extInput:btAudio"},
    {"InputTV",        "extInput:tv"},
    {"InputPHONO",     "extInput:phono"},
    {"InputFM",        "extInput:fm"},
    {"InputAM",        "extInput:am"},
    {"InputSource",    "extInput:source"},
    /* Soundbars, wireless speakers & HDMI inputs */
    {"InputHDMI1",     "extInput:hdmi?port=1"},
    {"InputHDMI2",     "extInput:hdmi?port=2"},
    {"InputHDMI3",     "extInput:hdmi?port=3"},
    {"InputHDMI4",     "extInput:hdmi?port=4"},
    {"InputHDMI5",     "extInput:hdmi?port=5"},
    {"InputHDMI6",     "extInput:hdmi?port=6"},
    {"InputOptical",   "extInput:optical"},
    {"InputCoax",      "extInput:coax"},
    {"InputAirPlay",   "extInput:airPlay"},
    {"InputCast",      "extInput:cast"},
    {"InputSpotify",   "extInput:spotify"},
    {"InputUSB",       "extInput:usb"},
    {NULL, NULL}
};

typedef struct {
    const char *cmd;
    const char *value;
} sf_map_t;

static const sf_map_t s_soundfields[] = {
    {"Sound2chStereo",     "2chStereo"},
    {"SoundDirect",        "direct"},
    {"SoundAFD",           "AFD"},
    {"SoundMultiStereo",   "multiStereo"},
    {"SoundMovie",         "sonyMode"},
    {"SoundDolby",         "dolbyMode"},
    {"SoundDTSX",          "dtsMode"},
    {"SoundAudioEnhancer", "audioEnhancer"},
    {"SoundMusic",         "music"},
    {"SoundSports",        "sports"},
    {"SoundGame",          "game"},
    {"SoundNight",         "night"},
    {"SoundClearAudio",    "clearAudio"},
    {NULL, NULL}
};

typedef struct {
    char name[64];
    char command[64];
} dev_input_t;

typedef struct {
    char id[64];
    char host[64];
    int port;
    int zone;
    char mac[24];
    int mac_learned;
    int n_inputs;
    dev_input_t inputs[MAX_INPUTS];
    /* last reported state */
    int has_state;
    int available;
    char power[16];     /* "on", "off", "unknown" */
    char input_uri[64];
    char input_name[64];
    int volume;
    int max_volume;
    int muted;
} avr_dev_t;

static avr_dev_t s_devs[MAX_DEVS];
static int s_n_devs = 0;
static uint64_t s_session = 1;
static uint64_t s_seq = 0;
static uint64_t s_last_report_ms = 0;
static uint64_t s_last_poll_ms = 0;
static uint64_t s_last_inv_ms = 0;

static int is_state_on(const char *s) {
    return plg_streq(s, "active") || plg_streq(s, "on") || plg_streq(s, "true");
}

static int is_state_off(const char *s) {
    return plg_streq(s, "standby") || plg_streq(s, "off") || plg_streq(s, "false");
}

/* JSON-RPC call over HTTP POST /sony/<service>.
 * Returns 0 on success, -1 on HTTP/JSON-RPC error (safe to try v1.0 fallback),
 * or -2 when the receiver did not answer (network unreachable). */
static int rpc(const char *host, int port, const char *service, const char *method,
               const char *version, const char *params, char *resp, size_t resp_sz) {
    char path[64], body[768];
    static char local[4096];
    if (!resp) {
        resp = local;
        resp_sz = sizeof(local);
    }
    snprintf(path, sizeof(path), "/sony/%s", service);
    snprintf(body, sizeof(body),
             "{\"method\":\"%s\",\"id\":1,\"params\":[%s],\"version\":\"%s\"}",
             method, params ? params : "", version);
    int code = plg_http(host, port, "POST", path,
                        "Content-Type: application/json\r\n",
                        body, resp, resp_sz, HTTP_MS);
    if (code < 0) {
        printf("[-] " ID ": %s:%d does not answer %s/%s\n", host, port, service, method);
        return -2;
    }
    if (code != 200) {
        printf("[-] " ID ": %s:%d HTTP %d for %s/%s\n", host, port, code, service, method);
        return -1;
    }
    if (strstr(resp, "\"error\"")) {
        printf("[-] " ID ": %s:%d error on %s/%s (v%s): %s\n", host, port, service, method, version, resp);
        return -1;
    }
    return 0;
}

static void zone_output_uri(int zone, char *out, size_t sz) {
    if (zone < 1 || zone > 3) zone = 1;
    snprintf(out, sz, "extOutput:zone?zone=%d", zone);
}

static int get_power_rpc(const char *host, int port, char *resp, size_t resp_sz) {
    int rc = rpc(host, port, "system", "getPowerStatus", "1.1", "", resp, resp_sz);
    if (rc == -1) {
        rc = rpc(host, port, "system", "getPowerStatus", "1.0", "", resp, resp_sz);
    }
    return rc;
}

static int set_power_rpc(const char *host, int port, int on, char *resp, size_t resp_sz) {
    const char *p11 = on ? "{\"status\":\"active\"}" : "{\"status\":\"standby\"}";
    const char *p10 = on ? "{\"status\":true}" : "{\"status\":false}";
    int rc = rpc(host, port, "system", "setPowerStatus", "1.1", p11, resp, resp_sz);
    if (rc == -1) {
        rc = rpc(host, port, "system", "setPowerStatus", "1.0", p10, resp, resp_sz);
    }
    return rc;
}

static int get_volume_rpc(const char *host, int port, int zone, char *resp, size_t resp_sz) {
    char out_uri[48], params[128];
    zone_output_uri(zone, out_uri, sizeof(out_uri));
    snprintf(params, sizeof(params), "{\"output\":\"%s\"}", out_uri);
    int rc = rpc(host, port, "audio", "getVolumeInformation", "1.1", params, resp, resp_sz);
    if (rc == -1) {
        rc = rpc(host, port, "audio", "getVolumeInformation", "1.0", params, resp, resp_sz);
    }
    if (rc == -1 && zone == 1) {
        rc = rpc(host, port, "audio", "getVolumeInformation", "1.0", "{\"output\":\"\"}", resp, resp_sz);
    }
    return rc;
}

static int set_volume_rpc(const char *host, int port, int zone, const char *vol_str, char *resp, size_t resp_sz) {
    char out_uri[48], params[160];
    zone_output_uri(zone, out_uri, sizeof(out_uri));
    snprintf(params, sizeof(params), "{\"output\":\"%s\",\"volume\":\"%s\"}", out_uri, vol_str);
    int rc = rpc(host, port, "audio", "setAudioVolume", "1.1", params, resp, resp_sz);
    if (rc == -1) {
        rc = rpc(host, port, "audio", "setAudioVolume", "1.0", params, resp, resp_sz);
    }
    if (rc == -1 && zone == 1) {
        snprintf(params, sizeof(params), "{\"output\":\"\",\"volume\":\"%s\"}", vol_str);
        rc = rpc(host, port, "audio", "setAudioVolume", "1.0", params, resp, resp_sz);
    }
    return rc;
}

static int set_mute_rpc(const char *host, int port, int zone, int mute_on, char *resp, size_t resp_sz) {
    char out_uri[48], params[160];
    zone_output_uri(zone, out_uri, sizeof(out_uri));
    snprintf(params, sizeof(params), "{\"output\":\"%s\",\"mute\":\"%s\"}", out_uri, mute_on ? "on" : "off");
    int rc = rpc(host, port, "audio", "setAudioMute", "1.1", params, resp, resp_sz);
    if (rc == -1) {
        snprintf(params, sizeof(params), "{\"output\":\"%s\",\"mute\":%s}", out_uri, mute_on ? "true" : "false");
        rc = rpc(host, port, "audio", "setAudioMute", "1.0", params, resp, resp_sz);
    }
    if (rc == -1 && zone == 1) {
        snprintf(params, sizeof(params), "{\"output\":\"\",\"mute\":%s}", mute_on ? "true" : "false");
        rc = rpc(host, port, "audio", "setAudioMute", "1.0", params, resp, resp_sz);
    }
    return rc;
}

static int set_input_rpc(const char *host, int port, int zone, const char *uri, char *resp, size_t resp_sz) {
    char out_uri[48], esc[128], params[256];
    zone_output_uri(zone, out_uri, sizeof(out_uri));
    plg_json_escape(uri, esc, sizeof(esc));
    snprintf(params, sizeof(params), "{\"output\":\"%s\",\"uri\":\"%s\"}", out_uri, esc);
    int rc = rpc(host, port, "avContent", "setPlayContent", "1.2", params, resp, resp_sz);
    if (rc == -1) {
        rc = rpc(host, port, "avContent", "setPlayContent", "1.0", params, resp, resp_sz);
    }
    if (rc == -1 && zone == 1) {
        snprintf(params, sizeof(params), "{\"uri\":\"%s\"}", esc);
        rc = rpc(host, port, "avContent", "setPlayContent", "1.0", params, resp, resp_sz);
    }
    return rc;
}

/* Query live power ("on"/"off"/"unknown"), volume (0..max_volume), mute (0/1), and input uri.
 * Falls back to API v1.0 and empty output string for older AVRs/soundbars.
 * Returns 0 if receiver answered power status, -1 if unreachable. */
static int query_avr_state(const char *host, int port, int zone,
                           char *power_out, size_t power_sz,
                           int *vol_out, int *max_vol_out, int *muted_out,
                           char *uri_out, size_t uri_sz) {
    char resp[2048], st[32], params[128], out_uri[48];
    zone_output_uri(zone, out_uri, sizeof(out_uri));
    snprintf(power_out, power_sz, "unknown");
    *vol_out = -1;
    *max_vol_out = 74;
    *muted_out = 0;
    uri_out[0] = '\0';

    if (get_power_rpc(host, port, resp, sizeof(resp)) != 0) {
        return -1;
    }
    plg_json_str(resp, "status", st, sizeof(st));
    if (is_state_on(st)) snprintf(power_out, power_sz, "on");
    else if (is_state_off(st)) snprintf(power_out, power_sz, "off");

    if (get_volume_rpc(host, port, zone, resp, sizeof(resp)) == 0) {
        long v = plg_json_int(resp, "volume", -1);
        long mv = plg_json_int(resp, "maxVolume", 74);
        char mstr[16];
        plg_json_str(resp, "mute", mstr, sizeof(mstr));
        if (v >= 0) *vol_out = (int)v;
        if (mv > 0) *max_vol_out = (int)mv;
        *muted_out = is_state_on(mstr) ? 1 : 0;
    }

    if (strcmp(power_out, "on") == 0) {
        snprintf(params, sizeof(params), "{\"output\":\"%s\"}", out_uri);
        int irc = rpc(host, port, "avContent", "getPlayingContentInfo", "1.2", params, resp, sizeof(resp));
        if (irc == -1) {
            irc = rpc(host, port, "avContent", "getPlayingContentInfo", "1.0", params, resp, sizeof(resp));
        }
        if (irc == -1 && zone == 1) {
            irc = rpc(host, port, "avContent", "getPlayingContentInfo", "1.0", "{\"output\":\"\"}", resp, sizeof(resp));
        }
        if (irc == 0) {
            plg_json_str(resp, "uri", uri_out, uri_sz);
        }
    }
    return 0;
}

static const char *lookup_input_uri(const char *cmd) {
    for (const input_map_t *m = s_inputs; m->cmd; m++) {
        if (plg_streq(cmd, m->cmd)) return m->uri;
    }
    return NULL;
}

static const char *lookup_cmd_for_uri(const char *uri) {
    for (const input_map_t *m = s_inputs; m->cmd; m++) {
        if (plg_streq(uri, m->uri)) return m->cmd;
    }
    return NULL;
}

static const char *lookup_soundfield(const char *cmd) {
    for (const sf_map_t *m = s_soundfields; m->cmd; m++) {
        if (plg_streq(cmd, m->cmd)) return m->value;
    }
    return NULL;
}

/* Match Sony URI to a device's configured input name (docs/PLUGINS.md 13.4).
 * When the device has an inputs list, only a listed name may be reported. */
static void map_input_name(const avr_dev_t *d, const char *uri, char *out, size_t sz) {
    out[0] = '\0';
    if (!uri || !uri[0]) return;
    const char *cmd_name = lookup_cmd_for_uri(uri);
    if (d->n_inputs > 0) {
        for (int i = 0; i < d->n_inputs; i++) {
            if (cmd_name && d->inputs[i].command[0] && plg_streq(d->inputs[i].command, cmd_name)) {
                snprintf(out, sz, "%s", d->inputs[i].name);
                return;
            }
            if (plg_streq(d->inputs[i].name, uri)) {
                snprintf(out, sz, "%s", d->inputs[i].name);
                return;
            }
            if (d->inputs[i].command[0]) {
                const char *u2 = lookup_input_uri(d->inputs[i].command);
                if (u2 && plg_streq(u2, uri)) {
                    snprintf(out, sz, "%s", d->inputs[i].name);
                    return;
                }
            }
        }
        return; /* unmatched against configured list: send null */
    }
    if (cmd_name) snprintf(out, sz, "%s", cmd_name);
    else snprintf(out, sz, "%s", uri);
}

/* Extract the JSON object span [obj_start, obj_end] starting at '{' with brace balancing. */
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
        else if (*p == '}') {
            if (--depth == 0) return p;
        }
    }
    return NULL;
}

/* Auto-discover devices owned by sony-audio and their configured inputs from loopback /api/inventory.
 * Uses HTTP/1.0 so chunked transfer encoding cannot split JSON tokens. */
static void refresh_inventory(void) {
    int fd = plg_tcp_connect("127.0.0.1", HUB_API_PORT, 1000);
    if (fd < 0) return;
    char req[128];
    snprintf(req, sizeof(req),
             "GET /api/inventory HTTP/1.0\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n",
             HUB_API_PORT);
    if (plg_send_all(fd, req, strlen(req)) != 0) { close(fd); return; }

    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    if (!buf) { close(fd); return; }
    for (;;) {
        if (len + 4096 >= cap) {
            if (cap >= 262144) break;
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        ssize_t r = recv(fd, buf + len, cap - 1 - len, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        len += (size_t)r;
    }
    close(fd);
    buf[len] = '\0';
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) { free(buf); return; }
    body += 4;

    const char *p = strstr(body, "\"devices\":");
    if (!p) { free(buf); return; }
    p = strchr(p, '[');
    if (!p) { free(buf); return; }
    p++;

    int seen[MAX_DEVS];
    memset(seen, 0, sizeof(seen));

    while (*p) {
        const char *os = strchr(p, '{');
        if (!os) break;
        const char *oe = find_obj_end(os);
        if (!oe) break;
        size_t olen = (size_t)(oe - os + 1);
        char *obj = malloc(olen + 1);
        if (!obj) break;
        memcpy(obj, os, olen);
        obj[olen] = '\0';

        char plug[48], ss[24];
        plg_json_str(obj, "plugin", plug, sizeof(plug));
        plg_json_str(obj, "stateSource", ss, sizeof(ss));
        int state_disabled = (plg_streq(ss, "hub") || plg_streq(ss, "ir") || plg_streq(ss, "none"));
        if (strcmp(plug, ID) == 0 && !state_disabled) {
            char dev_id[64], host[64], mac[24];
            plg_json_str(obj, "id", dev_id, sizeof(dev_id));
            const char *cfg = strstr(obj, "\"config\":");
            host[0] = '\0';
            mac[0] = '\0';
            if (cfg) {
                plg_json_str(cfg, "host", host, sizeof(host));
                if (!host[0]) plg_json_str(cfg, "ip_address", host, sizeof(host));
                plg_json_str(cfg, "mac", mac, sizeof(mac));
            }
            if (!host[0]) plg_json_str(obj, "host", host, sizeof(host));
            if (!host[0]) plg_json_str(obj, "ip_address", host, sizeof(host));
            if (!mac[0]) plg_json_str(obj, "mac", mac, sizeof(mac));
            int port = SONY_AUDIO_PORT, zone = 1;
            const char *psrc = cfg ? cfg : obj;
            long cp = plg_json_int(psrc, "port", SONY_AUDIO_PORT);
            long cz = plg_json_int(psrc, "zone", 1);
            if (cp >= 1 && cp <= 65535) port = (int)cp;
            if (cz >= 1 && cz <= 3) zone = (int)cz;
            if (dev_id[0] && host[0]) {
                int idx = -1;
                for (int i = 0; i < s_n_devs; i++) {
                    if (strcmp(s_devs[i].id, dev_id) == 0) { idx = i; break; }
                }
                if (idx < 0 && s_n_devs < MAX_DEVS) {
                    idx = s_n_devs++;
                    memset(&s_devs[idx], 0, sizeof(s_devs[idx]));
                    snprintf(s_devs[idx].id, sizeof(s_devs[idx].id), "%s", dev_id);
                    s_devs[idx].max_volume = 74;
                    s_devs[idx].volume = -1;
                    snprintf(s_devs[idx].power, sizeof(s_devs[idx].power), "unknown");
                }
                if (idx >= 0) {
                    avr_dev_t *d = &s_devs[idx];
                    seen[idx] = 1;
                    if (strcmp(d->host, host) != 0) d->mac_learned = 0;
                    snprintf(d->host, sizeof(d->host), "%s", host);
                    d->port = port;
                    d->zone = zone;
                    if (mac[0]) snprintf(d->mac, sizeof(d->mac), "%s", mac);
                    const char *ins = strstr(obj, "\"inputs\":");
                    if (ins) {
                        const char *ia = strchr(ins, '[');
                        const char *ie = ia ? strchr(ia, ']') : NULL;
                        if (ia && ie) {
                            d->n_inputs = 0;
                            const char *ip = ia + 1;
                            while (ip < ie && d->n_inputs < MAX_INPUTS) {
                                const char *io = strchr(ip, '{');
                                if (!io || io >= ie) break;
                                const char *ioe = strchr(io, '}');
                                if (!ioe || ioe > ie) break;
                                size_t ilen = (size_t)(ioe - io + 1);
                                char ibuf[256];
                                if (ilen >= sizeof(ibuf)) ilen = sizeof(ibuf) - 1;
                                memcpy(ibuf, io, ilen);
                                ibuf[ilen] = '\0';
                                char iname[64], icmd[64];
                                plg_json_str(ibuf, "name", iname, sizeof(iname));
                                plg_json_str(ibuf, "command", icmd, sizeof(icmd));
                                if (iname[0]) {
                                    snprintf(d->inputs[d->n_inputs].name, sizeof(d->inputs[0].name), "%s", iname);
                                    snprintf(d->inputs[d->n_inputs].command, sizeof(d->inputs[0].command), "%s", icmd);
                                    d->n_inputs++;
                                }
                                ip = ioe + 1;
                            }
                        }
                    }
                }
            }
        }
        free(obj);
        p = oe + 1;
    }
    free(buf);

    int w = 0;
    for (int i = 0; i < s_n_devs; i++) {
        if (seen[i]) {
            if (w != i) s_devs[w] = s_devs[i];
            w++;
        }
    }
    s_n_devs = w;
}

static void report_all_states(int force) {
    const char *hub_sock = getenv("HARMONY_HUB_SOCKET");
    if (s_n_devs == 0 || !hub_sock || !hub_sock[0]) return;
    uint64_t now = plg_mono_ms();
    if (!force && s_last_report_ms && now - s_last_report_ms < MIN_REPORT_GAP_MS) return;

    int changed = 0;
    for (int i = 0; i < s_n_devs; i++) {
        avr_dev_t *d = &s_devs[i];
        char pwr[16], uri[64], iname[64];
        int vol = -1, mvol = 74, muted = 0;
        int avail = (query_avr_state(d->host, d->port, d->zone, pwr, sizeof(pwr),
                                     &vol, &mvol, &muted, uri, sizeof(uri)) == 0) ? 1 : 0;
        if (avail) {
            if (!d->available) d->mac_learned = 0;
            if (!d->mac_learned) {
                wol_learn(plg_data_dir(ID), d->host);
                d->mac_learned = 1;
            }
        }
        map_input_name(d, uri, iname, sizeof(iname));
        if (!d->has_state || d->available != avail || strcmp(d->power, pwr) != 0 ||
            strcmp(d->input_name, iname) != 0 || d->volume != vol ||
            d->max_volume != mvol || d->muted != muted) {
            changed = 1;
        }
        d->has_state = 1;
        d->available = avail;
        snprintf(d->power, sizeof(d->power), "%s", pwr);
        snprintf(d->input_uri, sizeof(d->input_uri), "%s", uri);
        snprintf(d->input_name, sizeof(d->input_name), "%s", iname);
        d->volume = vol;
        d->max_volume = mvol > 0 ? mvol : 74;
        d->muted = muted;
    }

    if (!changed && !force && s_last_report_ms && now - s_last_report_ms < HEARTBEAT_MS) return;

    char states[2048];
    size_t pos = 0;
    states[pos++] = '[';
    for (int i = 0; i < s_n_devs && pos + 256 < sizeof(states); i++) {
        const avr_dev_t *d = &s_devs[i];
        char esc_id[128], esc_in[128];
        plg_json_escape(d->id, esc_id, sizeof(esc_id));
        plg_json_escape(d->input_name, esc_in, sizeof(esc_in));
        if (i > 0) states[pos++] = ',';
        pos += (size_t)snprintf(states + pos, sizeof(states) - pos,
                                "{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\"",
                                esc_id, d->available ? "true" : "false",
                                d->available ? d->power : "unknown");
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
                                    norm, d->muted ? "true" : "false");
        }
        states[pos++] = '}';
    }
    if (pos + 2 < sizeof(states)) {
        states[pos++] = ']';
        states[pos] = '\0';
        s_seq++;
        plg_state_send(-1, ID, s_session, s_seq, states);
        s_last_report_ms = now;
    }
}

static avr_dev_t *upsert_dev(const char *dev_id, const char *host, int port, int zone, const char *mac) {
    if (!dev_id || !dev_id[0] || !host || !host[0]) return NULL;
    for (int i = 0; i < s_n_devs; i++) {
        if (strcmp(s_devs[i].id, dev_id) == 0) {
            if (strcmp(s_devs[i].host, host) != 0) s_devs[i].mac_learned = 0;
            snprintf(s_devs[i].host, sizeof(s_devs[i].host), "%s", host);
            s_devs[i].port = port > 0 ? port : SONY_AUDIO_PORT;
            s_devs[i].zone = (zone >= 1 && zone <= 3) ? zone : 1;
            if (mac && mac[0]) snprintf(s_devs[i].mac, sizeof(s_devs[i].mac), "%s", mac);
            return &s_devs[i];
        }
    }
    if (s_n_devs >= MAX_DEVS) return NULL;
    avr_dev_t *d = &s_devs[s_n_devs++];
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s", dev_id);
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = port > 0 ? port : SONY_AUDIO_PORT;
    d->zone = (zone >= 1 && zone <= 3) ? zone : 1;
    if (mac && mac[0]) snprintf(d->mac, sizeof(d->mac), "%s", mac);
    d->max_volume = 74;
    d->volume = -1;
    snprintf(d->power, sizeof(d->power), "unknown");
    return d;
}

static int parse_port_cfg(const char *buf) {
    long p = plg_json_int(buf, "port", SONY_AUDIO_PORT);
    return (p >= 1 && p <= 65535) ? (int)p : SONY_AUDIO_PORT;
}

static int parse_zone_cfg(const char *buf) {
    long z = plg_json_int(buf, "zone", 1);
    return (z >= 1 && z <= 3) ? (int)z : 1;
}

static int execute_command(const char *host, int port, int zone, int max_vol, const char *mac,
                           const char *cmd, long value, int is_repeat, int is_release,
                           int *used_wol, char *err_out, size_t err_sz) {
    char params[256], esc[128], resp[1024];
    err_out[0] = '\0';
    if (used_wol) *used_wol = 0;

    if (is_release) return 0;

    if (plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown")) {
        if (set_volume_rpc(host, port, zone, plg_streq(cmd, "VolumeUp") ? "+1" : "-1", resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioVolume failed");
            return -1;
        }
        return 0;
    }

    if (is_repeat) return 0; /* only volume repeats while held */

    if (plg_streq(cmd, "WakeOnLan")) {
        if (wol_wake(plg_data_dir(ID), host, mac, NULL, 0) == 0) {
            if (used_wol) *used_wol = 1;
            return 0;
        }
        snprintf(err_out, err_sz, "no MAC address for Wake-on-LAN");
        return -1;
    }
    if (plg_streq(cmd, "PowerOn")) {
        int rc = set_power_rpc(host, port, 1, resp, sizeof(resp));
        if (rc == 0) return 0;
        if (rc == -2 && wol_wake(plg_data_dir(ID), host, mac, NULL, 0) == 0) {
            printf("[*] " ID ": sent Wake-on-LAN to %s\n", host);
            if (used_wol) *used_wol = 1;
            return 0;
        }
        snprintf(err_out, err_sz, "PowerOn failed");
        return -1;
    }
    if (plg_streq(cmd, "PowerOff")) {
        if (set_power_rpc(host, port, 0, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "PowerOff failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "PowerToggle") || plg_streq(cmd, "Power")) {
        char st[32];
        if (get_power_rpc(host, port, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "getPowerStatus failed");
            return -1;
        }
        plg_json_str(resp, "status", st, sizeof(st));
        if (set_power_rpc(host, port, !is_state_on(st), resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setPowerStatus failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "Volume")) {
        int cap = max_vol > 0 ? max_vol : 74;
        if (value < 0) value = 0;
        if (value > cap) value = cap;
        char vstr[24];
        snprintf(vstr, sizeof(vstr), "%ld", value);
        if (set_volume_rpc(host, port, zone, vstr, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioVolume failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "MuteOn") || plg_streq(cmd, "MuteOff")) {
        if (set_mute_rpc(host, port, zone, plg_streq(cmd, "MuteOn") ? 1 : 0, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioMute failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "VolumeMute") || plg_streq(cmd, "Mute")) {
        if (get_volume_rpc(host, port, zone, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "getVolumeInformation failed");
            return -1;
        }
        char mstr[16];
        plg_json_str(resp, "mute", mstr, sizeof(mstr));
        if (set_mute_rpc(host, port, zone, !is_state_on(mstr), resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioMute failed");
            return -1;
        }
        return 0;
    }

    const char *input_uri = lookup_input_uri(cmd);
    if (!input_uri && plg_prefix(cmd, "Input:")) input_uri = cmd + 6;
    if (input_uri && input_uri[0]) {
        if (set_input_rpc(host, port, zone, input_uri, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setPlayContent failed");
            return -1;
        }
        return 0;
    }

    const char *sf = lookup_soundfield(cmd);
    if (!sf && plg_prefix(cmd, "SoundField:")) sf = cmd + 11;
    if (sf && sf[0]) {
        plg_json_escape(sf, esc, sizeof(esc));
        snprintf(params, sizeof(params), "{\"settings\":[{\"target\":\"soundField\",\"value\":\"%s\"}]}", esc);
        int rc = rpc(host, port, "audio", "setSoundSettings", "1.1", params, resp, sizeof(resp));
        if (rc == -1) {
            rc = rpc(host, port, "audio", "setSoundSettings", "1.0", params, resp, sizeof(resp));
        }
        if (rc != 0) {
            snprintf(err_out, err_sz, "setSoundSettings failed");
            return -1;
        }
        return 0;
    }

    snprintf(err_out, err_sz, "unknown command");
    return -1;
}

static void xml_tag(const char *xml, const char *tag, char *out, size_t sz) {
    out[0] = '\0';
    char open_tag[80], close_tag[80];
    snprintf(open_tag, sizeof(open_tag), "<%s>", tag);
    snprintf(close_tag, sizeof(close_tag), "</%s>", tag);
    const char *s = strstr(xml, open_tag);
    if (!s) return;
    s += strlen(open_tag);
    const char *e = strstr(s, close_tag);
    if (!e || e <= s) return;
    size_t n = (size_t)(e - s);
    if (n >= sz) n = sz - 1;
    memcpy(out, s, n);
    out[n] = '\0';
}

/* Parse "http://10.0.0.36:54380/path" into host, port, path. */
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
    int port;
    char name[96];
    char model[64];
} ssdp_dev_t;

/* SSDP discovery for urn:schemas-sony-com:service:ScalarWebAPI:1 (AVRs, soundbars, wireless speakers). */
static int discover_sony_devices(ssdp_dev_t *out, int max_out, int wait_ms) {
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
        "ST: urn:schemas-sony-com:service:ScalarWebAPI:1\r\n"
        "\r\n";
    (void)sendto(fd, msearch, strlen(msearch), 0, (struct sockaddr *)&maddr, sizeof(maddr));

    int found = 0;
    uint64_t deadline = plg_mono_ms() + (uint64_t)(wait_ms > 0 ? wait_ms : 2500);
    while (found < max_out) {
        uint64_t now = plg_mono_ms();
        if (now >= deadline) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr <= 0) break;
        char pkt[2048];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, pkt, sizeof(pkt) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) continue;
        pkt[n] = '\0';
        char loc[256];
        loc[0] = '\0';
        const char *lp = strcasestr(pkt, "\nLOCATION:");
        if (!lp) lp = strcasestr(pkt, "\rLOCATION:");
        if (!lp) continue;
        lp += 10;
        while (*lp == ' ' || *lp == '\t') lp++;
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

        char base_url[160], api_host[64], api_path[128], name[96], model[64];
        int api_port = SONY_AUDIO_PORT;
        xml_tag(xml, "av:X_ScalarWebAPI_BaseURL", base_url, sizeof(base_url));
        if (!base_url[0]) xml_tag(xml, "X_ScalarWebAPI_BaseURL", base_url, sizeof(base_url));
        if (!base_url[0] || !strstr(xml, "audio")) continue;
        if (parse_http_url(base_url, api_host, sizeof(api_host), &api_port, api_path, sizeof(api_path)) != 0) {
            snprintf(api_host, sizeof(api_host), "%s", xml_host);
            api_port = SONY_AUDIO_PORT;
        }
        xml_tag(xml, "friendlyName", name, sizeof(name));
        xml_tag(xml, "modelName", model, sizeof(model));
        snprintf(out[found].host, sizeof(out[0].host), "%s", api_host);
        out[found].port = api_port;
        snprintf(out[found].name, sizeof(out[0].name), "%s", name[0] ? name : api_host);
        snprintf(out[found].model, sizeof(out[0].model), "%s", model[0] ? model : "Sony Audio");
        found++;
    }
    close(fd);
    return found;
}

static void handle_dgram(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (strcmp(m.action, "start_pair") == 0) {
        ssdp_dev_t devs[8];
        int n = discover_sony_devices(devs, 8, 2500);
        if (n <= 0) {
            plg_status(ID, 0, "start_pair", "error",
                       "No Sony Audio Control API receiver or soundbar answered on the LAN. "
                       "Ensure Network/Bluetooth Standby is ON or enter its IP manually.", "");
            return;
        }
        char cfg[384], msg[384], esc_host[96];
        plg_json_escape(devs[0].host, esc_host, sizeof(esc_host));
        snprintf(cfg, sizeof(cfg), "\"host\":\"%s\",\"port\":%d,\"zone\":1", esc_host, devs[0].port);
        snprintf(msg, sizeof(msg), "Found %s (%s) at %s:%d%s",
                 devs[0].name, devs[0].model, devs[0].host, devs[0].port,
                 n > 1 ? " (more found via --discover)" : "");
        plg_status(ID, 1, "start_pair", "done", msg, cfg);
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    char mac[24], err[128];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    int port = parse_port_cfg(buf);
    int zone = parse_zone_cfg(buf);
    avr_dev_t *d = upsert_dev(m.device_id, m.host, port, zone, mac);
    int max_vol = d ? d->max_volume : 74;
    const char *use_mac = mac[0] ? mac : (d ? d->mac : "");

    int used_wol = 0;
    int rc = execute_command(m.host, port, zone, max_vol, use_mac, m.command, m.value,
                             m.is_repeat, m.is_release, &used_wol, err, sizeof(err));
    if (rc == 0 && !used_wol && d && !d->mac_learned) {
        wol_learn(plg_data_dir(ID), d->host);
        d->mac_learned = 1;
    }
    plg_reply(-1, &m, rc == 0, rc == 0 ? "" : err);
    if (rc == 0 && !used_wol && !m.is_repeat && !m.is_release) {
        report_all_states(1);
    }
}

/* Read-only live discovery mode: sony_audio --discover [wait_ms] */
static int run_discover(int wait_ms) {
    ssdp_dev_t devs[16];
    int n = discover_sony_devices(devs, 16, wait_ms);
    if (n == 0) {
        printf("[-] No Sony Audio Control API devices discovered.\n");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        char pwr[16], uri[64];
        int vol = -1, mvol = 74, muted = 0;
        int ok = query_avr_state(devs[i].host, devs[i].port, 1, pwr, sizeof(pwr), &vol, &mvol, &muted, uri, sizeof(uri)) == 0;
        printf("[+] %s | model=%s | %s:%d | power=%s | volume=%d/%d | muted=%s | input=%s\n",
               devs[i].name, devs[i].model, devs[i].host, devs[i].port,
               ok ? pwr : "unreachable", vol, mvol, muted ? "on" : "off", uri[0] ? uri : "(none)");
    }
    return 0;
}

/* Read-only live probe mode: sony_audio --probe <host> [port] [zone] */
static int run_probe(const char *host, int port, int zone) {
    char pwr[16], uri[64];
    int vol = -1, mvol = 74, muted = 0;
    if (query_avr_state(host, port, zone, pwr, sizeof(pwr), &vol, &mvol, &muted, uri, sizeof(uri)) != 0) {
        printf("[-] %s:%d unreachable\n", host, port);
        return 1;
    }
    printf("[+] %s:%d zone=%d power=%s volume=%d/%d muted=%s input=%s\n",
           host, port, zone, pwr, vol, mvol, muted ? "on" : "off", uri[0] ? uri : "(none)");
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--discover") == 0) {
        int wait_ms = argc >= 3 ? atoi(argv[2]) : 2500;
        return run_discover(wait_ms > 0 ? wait_ms : 2500);
    }
    if (argc >= 3 && strcmp(argv[1], "--probe") == 0) {
        int port = argc >= 4 ? atoi(argv[3]) : SONY_AUDIO_PORT;
        int zone = argc >= 5 ? atoi(argv[4]) : 1;
        return run_probe(argv[2], port > 0 ? port : SONY_AUDIO_PORT, zone);
    }

    char sock_path[108];
    int fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (fd < 0) return 1;

    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);
    if (s_session == 0) s_session = 1;

    char buf[4096];
    refresh_inventory();
    s_last_inv_ms = plg_mono_ms();
    if (s_n_devs > 0) {
        report_all_states(1);
        s_last_poll_ms = plg_mono_ms();
    }
    while (plg_running) {
        int r = plg_recv(fd, buf, sizeof(buf), 500);
        if (r > 0) {
            handle_dgram(buf);
        }
        uint64_t now = plg_mono_ms();
        if (now - s_last_inv_ms >= INV_REFRESH_MS) {
            s_last_inv_ms = now;
            refresh_inventory();
        }
        int any_active = 0;
        for (int i = 0; i < s_n_devs; i++) {
            if (s_devs[i].available && strcmp(s_devs[i].power, "on") == 0) {
                any_active = 1;
                break;
            }
        }
        uint64_t poll_ms = any_active ? POLL_ACTIVE_MS : POLL_IDLE_MS;
        if (s_n_devs > 0 && now - s_last_poll_ms >= poll_ms) {
            s_last_poll_ms = now;
            report_all_states(0);
        }
    }
    close(fd);
    unlink(sock_path);
    return 0;
}
