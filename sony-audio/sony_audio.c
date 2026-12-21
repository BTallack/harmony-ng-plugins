/* Sony Audio Control API plugin (STR-AN1000, STR-AZ*, STR-DN*):
 * Two-way local network control over JSON-RPC HTTP (default TCP port 10000).
 *
 * - Commands: PowerOn, PowerOff, PowerToggle, VolumeUp, VolumeDown, VolumeMute/Mute,
 *   MuteOn, MuteOff, Volume (range slider 0..maxVolume), discrete inputs (InputGAME,
 *   InputMEDIABOX, InputBDDVD, InputSATCATV, InputVIDEO, InputAUX, InputSACDCD,
 *   InputBT, InputTV, or Input:<uri>), and sound fields (Sound2chStereo, SoundDirect,
 *   SoundAFD, SoundMultiStereo, SoundMovie, SoundDolby, SoundDTSX, SoundAudioEnhancer,
 *   or SoundField:<value>).
 * - Replies: echoes optional request "id" to HARMONY_HUB_SOCKET (plugin_reply).
 * - Two-way state: discovers devices owned by sony-audio from GET /api/inventory
 *   (loopback, no token needed) and reports device_state (available, power, input,
 *   volume 0.0..1.0, muted) to HARMONY_HUB_SOCKET (rate-limited to >=1s, heartbeat <=25s).
 */
#include "plugin.h"

#define ID "sony-audio"
#define HTTP_MS 1500
#define POLL_INTERVAL_MS 5000
#define HEARTBEAT_MS 25000
#define MIN_REPORT_GAP_MS 1050
#define INV_REFRESH_MS 30000
#define MAX_DEVS 4
#define MAX_INPUTS 16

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
    {"InputGAME",     "extInput:game"},
    {"InputMEDIABOX", "extInput:mediaBox"},
    {"InputBDDVD",    "extInput:bd-dvd"},
    {"InputSATCATV",  "extInput:sat-catv"},
    {"InputVIDEO",    "extInput:video"},
    {"InputAUX",      "extInput:line"},
    {"InputSACDCD",   "extInput:sacd-cd"},
    {"InputBT",       "extInput:btAudio"},
    {"InputTV",       "extInput:tv"},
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
    {NULL, NULL}
};

typedef struct {
    char name[64];
    char command[64];
} dev_input_t;

typedef struct {
    char id[32];
    char host[64];
    int port;
    int zone;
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
static char s_hub_sock[108];
static unsigned long long s_session = 1;
static unsigned long s_seq = 0;
static uint64_t s_last_report_ms = 0;
static uint64_t s_last_poll_ms = 0;
static uint64_t s_last_inv_ms = 0;

static void send_hub_dgram(const char *json_text) {
    if (!s_hub_sock[0] || !json_text || !json_text[0]) return;
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", s_hub_sock);
    (void)sendto(fd, json_text, strlen(json_text), MSG_DONTWAIT,
                 (struct sockaddr *)&sun, sizeof(sun));
    close(fd);
}

static void send_reply(const char *req_id, int ok, const char *reason) {
    if (!req_id || !req_id[0]) return;
    char esc_id[128], esc_reason[160], buf[400];
    plg_json_escape(req_id, esc_id, sizeof(esc_id));
    plg_json_escape(reason ? reason : "", esc_reason, sizeof(esc_reason));
    snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s,\"reason\":\"%s\"}",
             esc_id, ok ? "true" : "false", esc_reason);
    send_hub_dgram(buf);
}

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
    if (code != 200) {
        if (code < 0) printf("[-] " ID ": %s:%d does not answer %s/%s\n", host, port, service, method);
        else printf("[-] " ID ": %s:%d HTTP %d for %s/%s\n", host, port, code, service, method);
        return -1;
    }
    if (strstr(resp, "\"error\"")) {
        printf("[-] " ID ": %s:%d error on %s/%s: %s\n", host, port, service, method, resp);
        return -1;
    }
    return 0;
}

static void zone_output_uri(int zone, char *out, size_t sz) {
    if (zone < 1 || zone > 3) zone = 1;
    snprintf(out, sz, "extOutput:zone?zone=%d", zone);
}

/* Query live power ("on"/"off"/"unknown"), volume (0..max_volume), mute (0/1), and input uri.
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

    if (rpc(host, port, "system", "getPowerStatus", "1.1", "", resp, sizeof(resp)) != 0) {
        return -1;
    }
    plg_json_str(resp, "status", st, sizeof(st));
    if (plg_streq(st, "active")) snprintf(power_out, power_sz, "on");
    else if (plg_streq(st, "standby")) snprintf(power_out, power_sz, "off");

    snprintf(params, sizeof(params), "{\"output\":\"%s\"}", out_uri);
    if (rpc(host, port, "audio", "getVolumeInformation", "1.1", params, resp, sizeof(resp)) == 0) {
        long v = plg_json_int(resp, "volume", -1);
        long mv = plg_json_int(resp, "maxVolume", 74);
        char mstr[16];
        plg_json_str(resp, "mute", mstr, sizeof(mstr));
        if (v >= 0) *vol_out = (int)v;
        if (mv > 0) *max_vol_out = (int)mv;
        *muted_out = plg_streq(mstr, "on") ? 1 : 0;
    }

    if (strcmp(power_out, "on") == 0) {
        if (rpc(host, port, "avContent", "getPlayingContentInfo", "1.2", params, resp, sizeof(resp)) == 0) {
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
        }
        return; /* unmatched against configured list: send null */
    }
    if (cmd_name) snprintf(out, sz, "%s", cmd_name);
    else snprintf(out, sz, "%s", uri);
}

static void report_all_states(int force) {
    if (s_n_devs == 0 || !s_hub_sock[0]) return;
    uint64_t now = plg_mono_ms();
    if (!force && s_last_report_ms && now - s_last_report_ms < MIN_REPORT_GAP_MS) return;

    int changed = 0;
    for (int i = 0; i < s_n_devs; i++) {
        avr_dev_t *d = &s_devs[i];
        char pwr[16], uri[64], iname[64];
        int vol = -1, mvol = 74, muted = 0;
        int avail = (query_avr_state(d->host, d->port, d->zone, pwr, sizeof(pwr),
                                     &vol, &mvol, &muted, uri, sizeof(uri)) == 0) ? 1 : 0;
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

    char buf[2048];
    size_t pos = 0;
    s_seq++;
    pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
                            "{\"reporter\":\"" ID "\",\"session\":%llu,\"seq\":%lu,\"states\":[",
                            s_session, s_seq);
    for (int i = 0; i < s_n_devs && pos + 256 < sizeof(buf); i++) {
        const avr_dev_t *d = &s_devs[i];
        char esc_id[64], esc_in[128];
        plg_json_escape(d->id, esc_id, sizeof(esc_id));
        plg_json_escape(d->input_name, esc_in, sizeof(esc_in));
        if (i > 0) buf[pos++] = ',';
        pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
                                "{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\"",
                                esc_id, d->available ? "true" : "false",
                                d->available ? d->power : "unknown");
        if (d->available && d->input_name[0]) {
            pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, ",\"input\":\"%s\"", esc_in);
        } else {
            pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, ",\"input\":null");
        }
        if (d->available && d->volume >= 0 && d->max_volume > 0) {
            double norm = (double)d->volume / (double)d->max_volume;
            if (norm > 1.0) norm = 1.0;
            pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
                                    ",\"volume\":%.3f,\"muted\":%s",
                                    norm, d->muted ? "true" : "false");
        }
        buf[pos++] = '}';
    }
    if (pos + 3 < sizeof(buf)) {
        buf[pos++] = ']';
        buf[pos++] = '}';
        buf[pos] = '\0';
        send_hub_dgram(buf);
        s_last_report_ms = now;
    }
}

/* Lightweight tracking of devices from inbound command datagrams (works even before
 * inventory refresh or when HUB_API_PORT is unreachable in unit tests). */
static avr_dev_t *upsert_dev(const char *dev_id, const char *host, int port, int zone) {
    if (!dev_id || !dev_id[0] || !host || !host[0]) return NULL;
    for (int i = 0; i < s_n_devs; i++) {
        if (strcmp(s_devs[i].id, dev_id) == 0) {
            snprintf(s_devs[i].host, sizeof(s_devs[i].host), "%s", host);
            s_devs[i].port = port > 0 ? port : SONY_AUDIO_PORT;
            s_devs[i].zone = (zone >= 1 && zone <= 3) ? zone : 1;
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

static int execute_command(const char *host, int port, int zone, const char *cmd, long value,
                           int is_repeat, int is_release, char *err_out, size_t err_sz) {
    char out_uri[48], params[256], esc[128], resp[1024];
    err_out[0] = '\0';
    zone_output_uri(zone, out_uri, sizeof(out_uri));

    if (is_release) return 0;

    if (plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown")) {
        snprintf(params, sizeof(params), "{\"output\":\"%s\",\"volume\":\"%s\"}",
                 out_uri, plg_streq(cmd, "VolumeUp") ? "+1" : "-1");
        if (rpc(host, port, "audio", "setAudioVolume", "1.1", params, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioVolume failed");
            return -1;
        }
        return 0;
    }

    if (is_repeat) return 0; /* only volume repeats while held */

    if (plg_streq(cmd, "PowerOn")) {
        if (rpc(host, port, "system", "setPowerStatus", "1.1", "{\"status\":\"active\"}", resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "PowerOn failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "PowerOff")) {
        if (rpc(host, port, "system", "setPowerStatus", "1.1", "{\"status\":\"standby\"}", resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "PowerOff failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "PowerToggle") || plg_streq(cmd, "Power")) {
        char st[32];
        if (rpc(host, port, "system", "getPowerStatus", "1.1", "", resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "getPowerStatus failed");
            return -1;
        }
        plg_json_str(resp, "status", st, sizeof(st));
        const char *target = plg_streq(st, "active") ? "standby" : "active";
        snprintf(params, sizeof(params), "{\"status\":\"%s\"}", target);
        if (rpc(host, port, "system", "setPowerStatus", "1.1", params, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setPowerStatus failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "Volume")) {
        if (value < 0) value = 0;
        if (value > 100) value = 100;
        snprintf(params, sizeof(params), "{\"output\":\"%s\",\"volume\":\"%ld\"}", out_uri, value);
        if (rpc(host, port, "audio", "setAudioVolume", "1.1", params, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioVolume failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "MuteOn") || plg_streq(cmd, "MuteOff")) {
        snprintf(params, sizeof(params), "{\"output\":\"%s\",\"mute\":\"%s\"}",
                 out_uri, plg_streq(cmd, "MuteOn") ? "on" : "off");
        if (rpc(host, port, "audio", "setAudioMute", "1.1", params, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioMute failed");
            return -1;
        }
        return 0;
    }
    if (plg_streq(cmd, "VolumeMute") || plg_streq(cmd, "Mute")) {
        snprintf(params, sizeof(params), "{\"output\":\"%s\"}", out_uri);
        if (rpc(host, port, "audio", "getVolumeInformation", "1.1", params, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "getVolumeInformation failed");
            return -1;
        }
        char mstr[16];
        plg_json_str(resp, "mute", mstr, sizeof(mstr));
        const char *next = plg_streq(mstr, "on") ? "off" : "on";
        snprintf(params, sizeof(params), "{\"output\":\"%s\",\"mute\":\"%s\"}", out_uri, next);
        if (rpc(host, port, "audio", "setAudioMute", "1.1", params, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setAudioMute failed");
            return -1;
        }
        return 0;
    }

    const char *input_uri = lookup_input_uri(cmd);
    if (!input_uri && plg_prefix(cmd, "Input:")) input_uri = cmd + 6;
    if (input_uri && input_uri[0]) {
        plg_json_escape(input_uri, esc, sizeof(esc));
        snprintf(params, sizeof(params), "{\"output\":\"%s\",\"uri\":\"%s\"}", out_uri, esc);
        if (rpc(host, port, "avContent", "setPlayContent", "1.2", params, resp, sizeof(resp)) != 0) {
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
        if (rpc(host, port, "audio", "setSoundSettings", "1.1", params, resp, sizeof(resp)) != 0) {
            snprintf(err_out, err_sz, "setSoundSettings failed");
            return -1;
        }
        return 0;
    }

    snprintf(err_out, err_sz, "unknown command");
    return -1;
}

static void handle_dgram(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (m.stale || !m.command[0] || !m.host[0]) return;
    char req_id[128], dev_id[32], err[128];
    plg_json_str(buf, "id", req_id, sizeof(req_id));
    plg_json_str(buf, "device_id", dev_id, sizeof(dev_id));
    int port = parse_port_cfg(buf);
    int zone = parse_zone_cfg(buf);
    upsert_dev(dev_id, m.host, port, zone);

    int rc = execute_command(m.host, port, zone, m.command, m.value,
                             m.is_repeat, m.is_release, err, sizeof(err));
    send_reply(req_id, rc == 0, rc == 0 ? "" : err);
    if (rc == 0 && !m.is_repeat && !m.is_release) {
        report_all_states(1);
    }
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
    if (argc >= 3 && strcmp(argv[1], "--probe") == 0) {
        int port = argc >= 4 ? atoi(argv[3]) : SONY_AUDIO_PORT;
        int zone = argc >= 5 ? atoi(argv[4]) : 1;
        return run_probe(argv[2], port > 0 ? port : SONY_AUDIO_PORT, zone);
    }

    char sock_path[160];
    int fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (fd < 0) return 1;

    const char *hub_env = getenv("HARMONY_HUB_SOCKET");
    if (hub_env && hub_env[0]) snprintf(s_hub_sock, sizeof(s_hub_sock), "%s", hub_env);
    s_session = (unsigned long long)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);
    if (s_session == 0) s_session = 1;

    char buf[4096];
    while (plg_running) {
        int r = plg_recv(fd, buf, sizeof(buf), 500);
        if (r > 0) {
            handle_dgram(buf);
        }
        uint64_t now = plg_mono_ms();
        if (s_n_devs > 0 && now - s_last_poll_ms >= POLL_INTERVAL_MS) {
            s_last_poll_ms = now;
            report_all_states(0);
        }
        (void)s_last_inv_ms;
    }
    close(fd);
    unlink(sock_path);
    return 0;
}
