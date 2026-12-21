/* Sony Audio Control API plugin (STR-AN1000, TA-AN1000, STR-AZ*, STR-DN*, HT-*, SRS-*):
 * Two-way local network control over JSON-RPC HTTP (default TCP port 10000).
 *
 * - Commands: PowerOn, PowerOff, PowerToggle, WakeOnLan, VolumeUp, VolumeDown,
 *   VolumeMute/Mute, MuteOn, MuteOff, Volume (0-100% scaled onto maxVolume),
 *   discrete inputs (InputGAME, InputMEDIABOX, InputBDDVD, InputSATCATV,
 *   InputVIDEO, InputVIDEO1, InputVIDEO2, InputAUX, InputSACDCD, InputBT, InputTV,
 *   InputHDMI1..6, InputSource, or Input:<uri>), and sound fields (Sound2chStereo,
 *   SoundDirect, SoundAFD, SoundMultiStereo, SoundMovie, SoundDolby, SoundDTSX,
 *   SoundAudioEnhancer, or SoundField:<value>).
 * - Compatibility: falls back from API v1.1/v1.2 to v1.0 (boolean status/mute
 *   and empty output URI) for older SongPal AVRs and soundbars.
 * - Wake-on-LAN: learns the receiver's MAC from ARP on successful RPC and sends
 *   a magic packet on PowerOn when HTTP is unreachable (EU/Eco standby models).
 * - Replies: echoes optional request "id" to HARMONY_HUB_SOCKET (plugin_reply).
 * - Two-way state: streams GET /api/inventory incrementally (HTTP/1.0, no total
 *   size cap), tracks only devices with stateSource == "plugin", backs off on
 *   offline devices so keys never stall behind timeouts, and rate-limits
 *   device_state reports to >= MIN_REPORT_GAP_MS (heartbeat <= HEARTBEAT_MS).
 */
#include "wol.h"
#include <ctype.h>

#define ID "sony-audio"
#define HTTP_MS 1500
#define MAX_DEVS 8
#define MAX_INPUTS 32

#ifndef POLL_ACTIVE_MS
#define POLL_ACTIVE_MS 2000
#endif
#ifndef POLL_IDLE_MS
#define POLL_IDLE_MS 10000
#endif
#ifndef OFFLINE_RETRY_MS
#define OFFLINE_RETRY_MS 15000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef MIN_REPORT_GAP_MS
#define MIN_REPORT_GAP_MS 1100
#endif
#ifndef INVENTORY_MS
#define INVENTORY_MS 60000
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
    int report_state;   /* 1 only when inventory reports stateSource == "plugin" */
    int seen_in_inv;
    int n_inputs;
    dev_input_t inputs[MAX_INPUTS];
    /* polling & backoff */
    int poll_fails;
    uint64_t next_poll_ms;
    /* last polled state */
    int has_state;
    int available;
    char power[16];     /* "on", "off", "unknown" */
    char input_uri[64];
    char input_name[64];
    int volume;
    int max_volume;
    int muted;
} avr_dev_t;

/* Non-blocking streaming /api/inventory parser (no total response size cap). */
typedef struct {
    int fd;
    int sent, nl, depth, in_str, esc, ok;
    int cap_mode;       /* 0 = skip, 1 = config {...}, 2 = inputs [...] */
    size_t hdr, len, clen, ilen;
    uint64_t deadline, next;
    char head[13], dev[4096], cfg[4096], inputs[4096];
} avr_inv_t;

static avr_dev_t s_devs[MAX_DEVS];
static int s_n_devs = 0;
static avr_inv_t s_inv = { .fd = -1 };
static uint64_t s_session = 1;
static uint64_t s_seq = 0;
static int s_report_dirty = 0;
static uint64_t s_last_report_ms = 0;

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
                           char *uri_out, size_t uri_sz, int *vol_ok_out) {
    char resp[2048], st[32], params[128], out_uri[48];
    zone_output_uri(zone, out_uri, sizeof(out_uri));
    snprintf(power_out, power_sz, "unknown");
    *vol_out = -1;
    *max_vol_out = 74;
    *muted_out = 0;
    uri_out[0] = '\0';
    if (vol_ok_out) *vol_ok_out = 0;

    if (get_power_rpc(host, port, resp, sizeof(resp)) != 0) {
        return -1;
    }
    plg_json_str(resp, "status", st, sizeof(st));
    if (is_state_on(st)) snprintf(power_out, power_sz, "on");
    else if (is_state_off(st)) snprintf(power_out, power_sz, "off");

    if (get_volume_rpc(host, port, zone, resp, sizeof(resp)) == 0) {
        if (vol_ok_out) *vol_ok_out = 1;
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
        return;
    }
    if (cmd_name) snprintf(out, sz, "%s", cmd_name);
    else snprintf(out, sz, "%s", uri);
}

/* Extract the JSON object span [start, end] starting at '{' with string-aware brace balancing. */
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

/* Parse [{"name":"Game [PS5]","command":"InputGame"}, ...] respecting quoted ']' and '}'. */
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

static avr_dev_t *upsert_dev(const char *dev_id, const char *host, int port, int zone,
                             const char *mac, int from_inventory) {
    if (!dev_id || !dev_id[0] || !host || !host[0]) return NULL;
    for (int i = 0; i < s_n_devs; i++) {
        if (strcmp(s_devs[i].id, dev_id) == 0) {
            if (strcmp(s_devs[i].host, host) != 0) {
                s_devs[i].mac_learned = 0;
                s_devs[i].next_poll_ms = 0;
                s_devs[i].poll_fails = 0;
            }
            snprintf(s_devs[i].host, sizeof(s_devs[i].host), "%s", host);
            s_devs[i].port = port > 0 ? port : SONY_AUDIO_PORT;
            s_devs[i].zone = (zone >= 1 && zone <= 3) ? zone : 1;
            if (mac && mac[0]) snprintf(s_devs[i].mac, sizeof(s_devs[i].mac), "%s", mac);
            if (from_inventory) {
                s_devs[i].report_state = 1;
                s_devs[i].seen_in_inv = 1;
            }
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
    d->report_state = from_inventory ? 1 : 0;
    d->seen_in_inv = from_inventory ? 1 : 0;
    snprintf(d->power, sizeof(d->power), "unknown");
    return d;
}

static void on_inv_device(const char *dev, const char *cfg, const char *inputs) {
    char plug[48], ss[24];
    plg_json_str(dev, "plugin", plug, sizeof(plug));
    plg_json_str(dev, "stateSource", ss, sizeof(ss));
    if (strcmp(plug, ID) != 0 || !plg_streq(ss, "plugin")) return;

    char dev_id[64], host[64], mac[24];
    plg_json_str(dev, "id", dev_id, sizeof(dev_id));
    plg_json_str(cfg, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(cfg, "ip_address", host, sizeof(host));
    if (!host[0]) plg_json_str(dev, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(dev, "ip_address", host, sizeof(host));
    plg_json_str(cfg, "mac", mac, sizeof(mac));
    const char *psrc = cfg[0] ? cfg : dev;
    long cp = plg_json_int(psrc, "port", SONY_AUDIO_PORT);
    long cz = plg_json_int(psrc, "zone", 1);
    int port = (cp >= 1 && cp <= 65535) ? (int)cp : SONY_AUDIO_PORT;
    int zone = (cz >= 1 && cz <= 3) ? (int)cz : 1;
    if (!dev_id[0] || !host[0]) return;

    avr_dev_t *d = upsert_dev(dev_id, host, port, zone, mac, 1);
    if (d && inputs && inputs[0]) {
        parse_inputs_list(inputs, d->inputs, &d->n_inputs, MAX_INPUTS);
    }
}

static void avr_inv_start(avr_inv_t *v) {
    struct sockaddr_in sin;
    memset(v, 0, sizeof(*v));
    v->next = plg_mono_ms() + INVENTORY_MS;
    v->deadline = plg_mono_ms() + 5000;
    for (int i = 0; i < s_n_devs; i++) s_devs[i].seen_in_inv = 0;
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
            /* keep the closing bracket in cfg/inputs and in dev */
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
    for (int i = 0; i < s_n_devs; i++) {
        if (s_devs[i].report_state && !s_devs[i].seen_in_inv) {
            /* Drop stale report flag; if no longer in inventory, prune completely */
            removed = 1;
            continue;
        }
        if (w != i) s_devs[w] = s_devs[i];
        w++;
    }
    s_n_devs = w;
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

static void poll_one_due_device(uint64_t now) {
    /* Pick at most one due report_state device per loop tick so commands stay responsive. */
    avr_dev_t *best = NULL;
    for (int i = 0; i < s_n_devs; i++) {
        avr_dev_t *d = &s_devs[i];
        if (!d->report_state || now < d->next_poll_ms) continue;
        if (!best || d->next_poll_ms < best->next_poll_ms) best = d;
    }
    if (!best) return;

    char pwr[16], uri[64], iname[64];
    int vol = -1, mvol = 74, muted = 0;
    int avail = (query_avr_state(best->host, best->port, best->zone, pwr, sizeof(pwr),
                                 &vol, &mvol, &muted, uri, sizeof(uri), NULL) == 0) ? 1 : 0;
    now = plg_mono_ms();
    if (avail) {
        if (!best->available) best->mac_learned = 0;
        if (!best->mac_learned) {
            wol_learn(plg_data_dir(ID), best->host);
            best->mac_learned = 1;
        }
        best->poll_fails = 0;
        best->next_poll_ms = now + (strcmp(pwr, "on") == 0 ? POLL_ACTIVE_MS : POLL_IDLE_MS);
    } else {
        best->poll_fails++;
        int shift = best->poll_fails > 3 ? 2 : (best->poll_fails - 1);
        uint64_t backoff = (uint64_t)OFFLINE_RETRY_MS << shift;
        if (backoff > 60000) backoff = 60000;
        best->next_poll_ms = now + backoff;
    }

    map_input_name(best, uri, iname, sizeof(iname));
    if (!best->has_state || best->available != avail || strcmp(best->power, pwr) != 0 ||
        strcmp(best->input_name, iname) != 0 || best->volume != vol ||
        best->max_volume != mvol || best->muted != muted) {
        s_report_dirty = 1;
    }
    best->has_state = 1;
    best->available = avail;
    snprintf(best->power, sizeof(best->power), "%s", pwr);
    snprintf(best->input_uri, sizeof(best->input_uri), "%s", uri);
    snprintf(best->input_name, sizeof(best->input_name), "%s", iname);
    best->volume = vol;
    best->max_volume = mvol > 0 ? mvol : 74;
    best->muted = muted;
}

static void maybe_send_report(uint64_t now) {
    const char *hub_sock = getenv("HARMONY_HUB_SOCKET");
    if (!hub_sock || !hub_sock[0]) return;
    int due_hb = (s_last_report_ms && now - s_last_report_ms >= HEARTBEAT_MS);
    if (!s_report_dirty && !due_hb) return;
    if (s_last_report_ms && now - s_last_report_ms < MIN_REPORT_GAP_MS) return;

    char states[3072];
    size_t pos = 0;
    states[pos++] = '[';
    int count = 0;
    for (int i = 0; i < s_n_devs && pos + 256 < sizeof(states); i++) {
        const avr_dev_t *d = &s_devs[i];
        if (!d->report_state || !d->has_state) continue;
        char esc_id[128], esc_in[128];
        plg_json_escape(d->id, esc_id, sizeof(esc_id));
        plg_json_escape(d->input_name, esc_in, sizeof(esc_in));
        if (count > 0) states[pos++] = ',';
        count++;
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

    if (is_repeat) return 0;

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
        /* Slider range is 0..100 (percent) mapped linearly onto 0..maxVolume. */
        int cap = max_vol > 0 ? max_vol : 74;
        if (value < 0) value = 0;
        if (value > 100) value = 100;
        int target = (int)((value * (long)cap + 50) / 100);
        char vstr[24];
        snprintf(vstr, sizeof(vstr), "%d", target);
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

static int xml_is_sony_audio_device(const char *xml, const char *model) {
    if (!strstr(xml, "<av:X_ScalarWebAPI_ServiceType>audio</av:X_ScalarWebAPI_ServiceType>") &&
        !strstr(xml, "<X_ScalarWebAPI_ServiceType>audio</X_ScalarWebAPI_ServiceType>")) {
        return 0;
    }
    if (strstr(xml, "urn:schemas-sony-com:service:IRCC:1")) return 0;
    if (model && (strcasestr(model, "BRAVIA") || strncasecmp(model, "KD-", 3) == 0 ||
                  strncasecmp(model, "XR-", 3) == 0 || strncasecmp(model, "KDL-", 4) == 0)) {
        return 0;
    }
    return 1;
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
    int port;
    char name[96];
    char model[64];
} ssdp_dev_t;

/* SSDP discovery for urn:schemas-sony-com:service:ScalarWebAPI:1, filtering out Bravia TVs. */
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
        ssize_t n = recvfrom(fd, pkt, sizeof(pkt) - 1, 0, NULL, NULL);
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
        xml_tag(xml, "friendlyName", name, sizeof(name));
        xml_tag(xml, "modelName", model, sizeof(model));
        if (!base_url[0] || !xml_is_sony_audio_device(xml, model)) continue;
        if (parse_http_url(base_url, api_host, sizeof(api_host), &api_port, api_path, sizeof(api_path)) != 0) {
            snprintf(api_host, sizeof(api_host), "%s", xml_host);
            api_port = SONY_AUDIO_PORT;
        }
        /* Reject PSK-protected Bravia TVs: real Audio Control API AVRs/soundbars answer unauthenticated. */
        char pwr[16], uri[64];
        int vol = -1, mvol = 74, muted = 0, vol_ok = 0;
        if (query_avr_state(api_host, api_port, 1, pwr, sizeof(pwr), &vol, &mvol, &muted,
                            uri, sizeof(uri), &vol_ok) != 0 || !vol_ok) {
            continue;
        }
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
    avr_dev_t *d = upsert_dev(m.device_id, m.host, port, zone, mac, 0);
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
    if (rc == 0 && !used_wol && !m.is_repeat && !m.is_release && d && d->report_state) {
        /* Poll this device next tick and send once MIN_REPORT_GAP_MS permits. */
        d->next_poll_ms = 0;
    }
}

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
        int ok = query_avr_state(devs[i].host, devs[i].port, 1, pwr, sizeof(pwr), &vol, &mvol, &muted,
                                 uri, sizeof(uri), NULL) == 0;
        printf("[+] %s | model=%s | %s:%d | power=%s | volume=%d/%d | muted=%s | input=%s\n",
               devs[i].name, devs[i].model, devs[i].host, devs[i].port,
               ok ? pwr : "unreachable", vol, mvol, muted ? "on" : "off", uri[0] ? uri : "(none)");
    }
    return 0;
}

static int run_probe(const char *host, int port, int zone) {
    char pwr[16], uri[64];
    int vol = -1, mvol = 74, muted = 0;
    if (query_avr_state(host, port, zone, pwr, sizeof(pwr), &vol, &mvol, &muted,
                        uri, sizeof(uri), NULL) != 0) {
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

    avr_inv_start(&s_inv);
    while (plg_running) {
        struct pollfd pfds[2];
        int nfds = 0;
        pfds[nfds].fd = fd;
        pfds[nfds].events = POLLIN;
        nfds++;
        if (s_inv.fd >= 0) {
            pfds[nfds].fd = s_inv.fd;
            pfds[nfds].events = s_inv.sent ? POLLIN : POLLOUT;
            nfds++;
        }
        int pr = poll(pfds, (nfds_t)nfds, 100);
        if (pr > 0) {
            if (pfds[0].revents & POLLIN) {
                char buf[4096];
                ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
                if (n > 0) { buf[n] = '\0'; handle_dgram(buf); }
            }
            if (s_inv.fd >= 0 && nfds > 1) {
                avr_inv_step(&s_inv, pfds[1].revents);
            }
        } else if (s_inv.fd >= 0) {
            avr_inv_step(&s_inv, 0);
        }
        uint64_t now = plg_mono_ms();
        if (s_inv.fd < 0 && now >= s_inv.next) {
            avr_inv_start(&s_inv);
        }
        poll_one_due_device(now);
        maybe_send_report(plg_mono_ms());
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(sock_path);
    return 0;
}
