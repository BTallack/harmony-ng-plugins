/* Denon / Marantz AV Receiver plugin (AVR-S/X, AVC-X, DRA, NR/SR/Cinema/AV):
 * Two-way local network control over persistent Telnet (TCP port 23) with
 * automatic HTTP XML fallback (port 8080 / 80), Wake-on-LAN, and SSDP discovery.
 *
 * - Single poll() event loop, non-blocking TCP sockets, zero external deps.
 * - Unsolicited Telnet push updates (PW/ZM/Z2/Z3/MV/MVMAX/MU/SI/MS) immediately
 *   update device_state (power, input, normalized 0.0..1.0 volume with 0.5 dB
 *   resolution, muted) and report via HARMONY_HUB_SOCKET within the 1/s limit.
 * - Denon/Marantz receivers accept only one concurrent Telnet client; set
 *   config.transport="http" if another tool holds port 23.
 * - Streams GET /api/inventory incrementally (HTTP/1.0, no total size cap) and
 *   reports only devices with stateSource == "plugin" (never command-only ones).
 */
#include "wol.h"
#include <ctype.h>

#define ID "denon-avr"
#define DEFAULT_TELNET_PORT 23
#define DEFAULT_HTTP_PORT 8080
#define LEGACY_HTTP_PORT 80
#define MAX_DEVS 8
#define MAX_INPUTS 32
#define RX_BUF 2048
#define TX_BUF 1024
#define DEFAULT_MAX_VOL_TENTHS 980

#ifndef CONNECT_TIMEOUT_MS
#define CONNECT_TIMEOUT_MS 1200
#endif
#ifndef CONNECT_RETRY_MS
#define CONNECT_RETRY_MS 3000
#endif
#ifndef CONNECT_BACKOFF_MAX_MS
#define CONNECT_BACKOFF_MAX_MS 60000
#endif
#ifndef HTTP_TIMEOUT_MS
#define HTTP_TIMEOUT_MS 1500
#endif
#ifndef KEEPALIVE_MS
#define KEEPALIVE_MS 20000
#endif
#ifndef SILENCE_MS
#define SILENCE_MS 45000
#endif
#ifndef CMD_ONLY_IDLE_MS
#define CMD_ONLY_IDLE_MS 15000
#endif
#ifndef HTTP_POLL_ACTIVE_MS
#define HTTP_POLL_ACTIVE_MS 3000
#endif
#ifndef HTTP_POLL_IDLE_MS
#define HTTP_POLL_IDLE_MS 10000
#endif
#ifndef REPORT_MIN_GAP_MS
#define REPORT_MIN_GAP_MS 1100
#endif
#ifndef REPORT_SETTLE_MS
#define REPORT_SETTLE_MS 300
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
    const char *code;
} map_entry_t;

static const map_entry_t s_inputs[] = {
    {"InputTV",            "TV"},
    {"InputBluRay",        "BD"},
    {"InputBD",            "BD"},
    {"InputDVD",           "DVD"},
    {"InputGame",          "GAME"},
    {"InputMediaPlayer",   "MPLAY"},
    {"InputMPlay",         "MPLAY"},
    {"InputCable",         "SAT/CBL"},
    {"InputSat/Cbl",       "SAT/CBL"},
    {"InputSATCBL",        "SAT/CBL"},
    {"InputAux1",          "AUX1"},
    {"InputAux2",          "AUX2"},
    {"InputBluetooth",     "BT"},
    {"InputBT",            "BT"},
    {"InputTuner",         "TUNER"},
    {"InputNetwork",       "NET"},
    {"InputHEOS",          "HEOS"},
    {"InputPhono",         "PHONO"},
    {"InputCD",            "CD"},
    {"Input8K",            "8K"},
    {"InputUSB",           "USB/IPOD"},
    {"InputInternetRadio", "IRADIO"},
    {"InputMediaServer",   "SERVER"},
    {"InputSpotify",       "SPOTIFY"},
    {"InputPandora",       "PANDORA"},
    {"InputHDRadio",       "HDRADIO"},
    {NULL, NULL}
};

static const map_entry_t s_soundmodes[] = {
    {"SoundMovie",         "MOVIE"},
    {"SoundMusic",         "MUSIC"},
    {"SoundGame",          "GAME"},
    {"SoundStereo",        "STEREO"},
    {"SoundDirect",        "DIRECT"},
    {"SoundPureDirect",    "PURE DIRECT"},
    {"SoundAuto",          "AUTO"},
    {"SoundMultiChStereo", "MCH STEREO"},
    {"SoundDolby",         "DOLBY DIGITAL"},
    {"SoundDTS",           "DTS SURROUND"},
    {NULL, NULL}
};

static const map_entry_t s_direct_cmds[] = {
    {"QuickSelect1",  "MSQUICK1"},
    {"QuickSelect2",  "MSQUICK2"},
    {"QuickSelect3",  "MSQUICK3"},
    {"QuickSelect4",  "MSQUICK4"},
    {"SmartSelect1",  "MSSMART1"},
    {"SmartSelect2",  "MSSMART2"},
    {"SmartSelect3",  "MSSMART3"},
    {"SmartSelect4",  "MSSMART4"},
    {"EcoOn",         "ECOON"},
    {"EcoAuto",       "ECOAUTO"},
    {"EcoOff",        "ECOOFF"},
    {"DynamicEQOn",   "PSDYNEQ ON"},
    {"DynamicEQOff",  "PSDYNEQ OFF"},
    {"CursorUp",      "MNCUP"},
    {"CursorDown",    "MNCDN"},
    {"CursorLeft",    "MNCLT"},
    {"CursorRight",   "MNCRT"},
    {"Enter",         "MNENT"},
    {"Return",        "MNRTN"},
    {"Setup",         "MNMEN ON"},
    {"SetupOff",      "MNMEN OFF"},
    {"Option",        "MNOPT"},
    {"Info",          "MNINF"},
    {"MainZoneOn",    "ZMON"},
    {"MainZoneOff",   "ZMOFF"},
    {"SystemStandby", "PWSTANDBY"},
    {NULL, NULL}
};

typedef struct {
    char name[64];
    char command[64];
} dev_input_t;

typedef struct {
    char device_id[64];
    char host[128];
    int port;
    int http_port;
    int http_port_explicit;
    int zone;              /* 1, 2, or 3 */
    int force_http;        /* 1 when config.transport == "http" */
    char mac[24];
    int mac_learned;
    int report_state;      /* 1 ONLY when inventory reports stateSource == "plugin" */
    int seen_in_inv;
    int n_inputs;
    dev_input_t inputs[MAX_INPUTS];

    /* Telnet connection */
    int sock;
    int connecting;
    int cfd;
    uint64_t connect_deadline_ms;
    uint64_t last_connect_try_ms;
    int connect_fails;
    unsigned char rx[RX_BUF];
    size_t rx_len;
    char line[256];
    size_t line_len;
    int iac_state;
    char tx[TX_BUF];
    size_t tx_len;
    uint64_t tx_since_ms;
    uint64_t last_rx_ms;
    uint64_t last_cmd_ms;
    uint64_t last_keepalive_ms;
    uint64_t next_http_poll_ms;
    int http_fails;
    int telnet_unreachable;

    /* Live state */
    int available;
    int power;             /* -1 unknown, 0 off, 1 on */
    int muted;             /* -1 unknown, 0 off, 1 on */
    int vol_tenths;        /* -1 unknown, 0..985 (455 = 45.5) */
    int max_vol_tenths;    /* default 980 (98.0) */
    char input_code[64];
    char input_name[64];
    char sound_mode[48];
    int toggle_pending;    /* 1=power toggle, 2=mute toggle */
    uint64_t toggle_until_ms;
} denon_dev_t;

/* Non-blocking streaming /api/inventory parser (no total response size cap). */
typedef struct {
    int fd;
    int sent, nl, depth, in_str, esc, ok;
    int cap_mode;          /* 0 = skip, 1 = config {...}, 2 = inputs [...] */
    size_t hdr, len, clen, ilen;
    uint64_t deadline, next;
    char head[13], dev[4096], cfg[4096], inputs[4096];
} avr_inv_t;

static denon_dev_t s_devs[MAX_DEVS];
static int s_ndevs = 0;
#ifndef DENON_AVR_TEST
static avr_inv_t s_inv = { .fd = -1 };
#endif
static int s_report_dirty = 0;
static uint64_t s_dirty_first_ms = 0;
static uint64_t s_dirty_last_ms = 0;
static uint64_t s_last_report_ms = 0;
static uint64_t s_session = 1;
static uint64_t s_seq = 0;

static void mark_dirty(void) {
    uint64_t now = plg_mono_ms();
    if (!s_report_dirty) s_dirty_first_ms = now;
    s_dirty_last_ms = now;
    s_report_dirty = 1;
}

static const char *lookup_code(const map_entry_t *tbl, const char *cmd) {
    for (const map_entry_t *m = tbl; m->cmd; m++) {
        if (plg_streq(cmd, m->cmd)) return m->code;
    }
    return NULL;
}

static const char *lookup_cmd_for_input_code(const char *code) {
    for (const map_entry_t *m = s_inputs; m->cmd; m++) {
        if (plg_streq(code, m->code)) return m->cmd;
    }
    return NULL;
}

static void map_input_name(const denon_dev_t *d, const char *code, char *out, size_t sz) {
    out[0] = '\0';
    if (!code || !code[0]) return;
    const char *cmd_name = lookup_cmd_for_input_code(code);
    if (d->n_inputs > 0) {
        for (int i = 0; i < d->n_inputs; i++) {
            if (cmd_name && d->inputs[i].command[0] && plg_streq(d->inputs[i].command, cmd_name)) {
                snprintf(out, sz, "%s", d->inputs[i].name);
                return;
            }
            if (d->inputs[i].command[0]) {
                const char *c2 = lookup_code(s_inputs, d->inputs[i].command);
                if (c2 && plg_streq(c2, code)) {
                    snprintf(out, sz, "%s", d->inputs[i].name);
                    return;
                }
                if (plg_streq(d->inputs[i].command, code)) {
                    snprintf(out, sz, "%s", d->inputs[i].name);
                    return;
                }
            }
            if (plg_streq(d->inputs[i].name, code)) {
                snprintf(out, sz, "%s", d->inputs[i].name);
                return;
            }
        }
        return;
    }
    if (cmd_name) snprintf(out, sz, "%s", cmd_name);
    else snprintf(out, sz, "%s", code);
}

static int parse_vol_digits(const char *s) {
    if (!s || !s[0]) return -1;
    int len = 0;
    while (s[len] >= '0' && s[len] <= '9') len++;
    if (len < 2 || len > 3 || s[len] != '\0') return -1;
    int v = atoi(s);
    if (len == 2) v *= 10;
    if (v < 0 || v > 995) return -1;
    return v;
}

static int is_all_digits(const char *s) {
    if (!s || !s[0]) return 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
    }
    return 1;
}

static void dev_reset_conn_state(denon_dev_t *d) {
    d->rx_len = 0;
    d->line_len = 0;
    d->iac_state = 0;
    d->tx_len = 0;
    d->toggle_pending = 0;
    d->toggle_until_ms = 0;
}

static void dev_abort_connect(denon_dev_t *d) {
    if (!d->connecting) return;
    close(d->cfd);
    d->connecting = 0;
    d->cfd = -1;
}

static void url_encode(const char *in, char *out, size_t out_sz) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < out_sz; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[(c >> 4) & 0xF];
            out[o++] = hex[c & 0xF];
        }
    }
    out[o] = '\0';
}

static int http_send_cmd(denon_dev_t *d, const char *ascii_cmd) {
    char enc[192], path[256], resp[512];
    url_encode(ascii_cmd, enc, sizeof(enc));
    snprintf(path, sizeof(path), "/goform/formiPhoneAppDirect.xml?%s", enc);
    int code = plg_http(d->host, d->http_port, "GET", path, "", NULL, resp, sizeof(resp), HTTP_TIMEOUT_MS);
    if (code < 0 && !d->http_port_explicit && d->http_port == DEFAULT_HTTP_PORT) {
        code = plg_http(d->host, LEGACY_HTTP_PORT, "GET", path, "", NULL, resp, sizeof(resp), HTTP_TIMEOUT_MS);
        if (code >= 0) d->http_port = LEGACY_HTTP_PORT;
    }
    if (code < 0) return -2;
    return (code >= 200 && code < 300) ? 0 : -1;
}

static void xml_tag_raw(const char *xml, const char *tag, char *out, size_t sz) {
    out[0] = '\0';
    char open_t[64], close_t[64];
    snprintf(open_t, sizeof(open_t), "<%s>", tag);
    snprintf(close_t, sizeof(close_t), "</%s>", tag);
    const char *s = strstr(xml, open_t);
    if (!s) return;
    s += strlen(open_t);
    const char *e = strstr(s, close_t);
    if (!e || e <= s) return;
    size_t n = (size_t)(e - s);
    if (n >= sz) n = sz - 1;
    memcpy(out, s, n);
    out[n] = '\0';
}

static void xml_tag_val(const char *xml, const char *tag, char *out, size_t sz) {
    char block[160];
    xml_tag_raw(xml, tag, block, sizeof(block));
    if (!block[0]) { out[0] = '\0'; return; }
    if (strstr(block, "<value>")) xml_tag_raw(block, "value", out, sz);
    else {
        size_t n = strlen(block);
        if (n >= sz) n = sz - 1;
        memcpy(out, block, n);
        out[n] = '\0';
    }
}

static int apply_http_xml(denon_dev_t *d, const char *xml) {
    int old_av = d->available, old_p = d->power, old_m = d->muted, old_v = d->vol_tenths;
    char old_in[64];
    snprintf(old_in, sizeof(old_in), "%s", d->input_name);

    char val[64];
    xml_tag_val(xml, d->zone == 1 ? "ZonePower" : "Power", val, sizeof(val));
    if (!val[0]) xml_tag_val(xml, "Power", val, sizeof(val));
    if (plg_streq(val, "ON")) d->power = 1;
    else if (plg_streq(val, "STANDBY") || plg_streq(val, "OFF")) d->power = 0;

    xml_tag_val(xml, "MasterVolume", val, sizeof(val));
    if (val[0] && strcmp(val, "--") != 0) {
        double db = strtod(val, NULL);
        int tenths = (int)((db + 80.0) * 10.0 + 0.5);
        if (tenths >= 0 && tenths <= 995) d->vol_tenths = tenths;
    }

    xml_tag_val(xml, "Mute", val, sizeof(val));
    if (plg_streq(val, "on")) d->muted = 1;
    else if (plg_streq(val, "off")) d->muted = 0;

    xml_tag_val(xml, "InputFuncSelect", val, sizeof(val));
    if (val[0]) {
        snprintf(d->input_code, sizeof(d->input_code), "%s", val);
        map_input_name(d, d->input_code, d->input_name, sizeof(d->input_name));
    }

    d->available = 1;
    if (d->report_state && (d->power != old_p || d->muted != old_m || d->vol_tenths != old_v ||
        d->available != old_av || strcmp(d->input_name, old_in) != 0)) {
        mark_dirty();
    }
    return 0;
}

static int http_poll_state(denon_dev_t *d) {
    char xml[4096];
    const char *path = (d->zone == 2) ? "/goform/formZone2_Zone2XmlStatus.xml" :
                       (d->zone == 3) ? "/goform/formZone3_Zone3XmlStatus.xml" :
                                        "/goform/formMainZone_MainZoneXmlStatus.xml";
    int code = plg_http(d->host, d->http_port, "GET", path, "", NULL, xml, sizeof(xml), HTTP_TIMEOUT_MS);
    if (code < 0 && !d->http_port_explicit && d->http_port == DEFAULT_HTTP_PORT) {
        code = plg_http(d->host, LEGACY_HTTP_PORT, "GET", path, "", NULL, xml, sizeof(xml), HTTP_TIMEOUT_MS);
        if (code >= 0) d->http_port = LEGACY_HTTP_PORT;
    }
    uint64_t now = plg_mono_ms();
    if (code != 200) {
        d->http_fails++;
        int shift = d->http_fails > 3 ? 2 : (d->http_fails - 1);
        uint64_t backoff = (uint64_t)HTTP_POLL_IDLE_MS << shift;
        if (backoff > 60000) backoff = 60000;
        d->next_http_poll_ms = now + backoff;
        if (d->available && d->sock < 0) {
            d->available = 0;
            if (d->report_state) mark_dirty();
        }
        return -1;
    }
    d->http_fails = 0;
    if (!d->mac_learned) {
        wol_learn(plg_data_dir(ID), d->host);
        d->mac_learned = 1;
    }
    apply_http_xml(d, xml);
    d->next_http_poll_ms = now + (d->power == 1 ? HTTP_POLL_ACTIVE_MS : HTTP_POLL_IDLE_MS);
    return 0;
}

static void dev_flush_tx(denon_dev_t *d) {
    while (d->sock >= 0 && d->tx_len > 0) {
        ssize_t n = send(d->sock, d->tx, d->tx_len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            memmove(d->tx, d->tx + n, d->tx_len - (size_t)n);
            d->tx_len -= (size_t)n;
            d->tx_since_ms = plg_mono_ms();
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            return;
        } else {
            close(d->sock);
            d->sock = -1;
            dev_reset_conn_state(d);
            if (d->report_state) mark_dirty();
            return;
        }
    }
}

static int dev_send_telnet(denon_dev_t *d, const char *ascii_cmd) {
    if (d->sock < 0) return -1;
    char pkt[196];
    int n = snprintf(pkt, sizeof(pkt), "%s\r", ascii_cmd);
    if (n <= 0 || (size_t)n >= sizeof(pkt) || d->tx_len + (size_t)n > sizeof(d->tx)) return -1;
    if (d->tx_len == 0) d->tx_since_ms = plg_mono_ms();
    memcpy(d->tx + d->tx_len, pkt, (size_t)n);
    d->tx_len += (size_t)n;
    dev_flush_tx(d);
    return d->sock >= 0 ? 0 : -1;
}

static void dev_close(denon_dev_t *d, int report) {
    dev_abort_connect(d);
    if (d->sock >= 0) {
        close(d->sock);
        d->sock = -1;
        dev_reset_conn_state(d);
        if (d->available) {
            d->available = 0;
            if (report && d->report_state) mark_dirty();
        }
    }
}

static int build_ascii_command(int zone, int max_vol_tenths, const char *cmd, long value,
                               char *out, size_t out_sz) {
    if (plg_streq(cmd, "PowerOn")) {
        snprintf(out, out_sz, "%s", zone == 2 ? "Z2ON" : zone == 3 ? "Z3ON" : "PWON");
        return 0;
    }
    if (plg_streq(cmd, "PowerOff")) {
        /* Zone 1 uses ZMOFF so Zone 2/3 listeners stay on; use SystemStandby for PWSTANDBY. */
        snprintf(out, out_sz, "%s", zone == 2 ? "Z2OFF" : zone == 3 ? "Z3OFF" : "ZMOFF");
        return 0;
    }
    if (plg_streq(cmd, "VolumeUp")) {
        snprintf(out, out_sz, "%s", zone == 2 ? "Z2UP" : zone == 3 ? "Z3UP" : "MVUP");
        return 0;
    }
    if (plg_streq(cmd, "VolumeDown")) {
        snprintf(out, out_sz, "%s", zone == 2 ? "Z2DOWN" : zone == 3 ? "Z3DOWN" : "MVDOWN");
        return 0;
    }
    if (plg_streq(cmd, "Volume")) {
        /* Slider range is 0..100 (percent) mapped linearly onto 0..(max_vol_tenths/10). */
        int cap = max_vol_tenths > 0 ? (max_vol_tenths / 10) : 98;
        if (value < 0) value = 0;
        if (value > 100) value = 100;
        long target = (value * (long)cap + 50) / 100;
        if (zone == 2) snprintf(out, out_sz, "Z2%02ld", target);
        else if (zone == 3) snprintf(out, out_sz, "Z3%02ld", target);
        else snprintf(out, out_sz, "MV%02ld", target);
        return 0;
    }
    if (plg_streq(cmd, "MuteOn")) {
        snprintf(out, out_sz, "%s", zone == 2 ? "Z2MUON" : zone == 3 ? "Z3MUON" : "MUON");
        return 0;
    }
    if (plg_streq(cmd, "MuteOff")) {
        snprintf(out, out_sz, "%s", zone == 2 ? "Z2MUOFF" : zone == 3 ? "Z3MUOFF" : "MUOFF");
        return 0;
    }

    const char *in_code = lookup_code(s_inputs, cmd);
    if (!in_code && plg_prefix(cmd, "Input:")) in_code = cmd + 6;
    if (in_code && in_code[0]) {
        if (zone == 2) snprintf(out, out_sz, "Z2%s", in_code);
        else if (zone == 3) snprintf(out, out_sz, "Z3%s", in_code);
        else snprintf(out, out_sz, "SI%s", in_code);
        return 0;
    }

    const char *sm = lookup_code(s_soundmodes, cmd);
    if (!sm && plg_prefix(cmd, "SoundMode:")) sm = cmd + 10;
    if (sm && sm[0]) {
        snprintf(out, out_sz, "MS%s", sm);
        return 0;
    }

    const char *direct = lookup_code(s_direct_cmds, cmd);
    if (direct) {
        snprintf(out, out_sz, "%s", direct);
        return 0;
    }

    if (plg_prefix(cmd, "Raw:") && cmd[4]) {
        snprintf(out, out_sz, "%s", cmd + 4);
        return 0;
    }
    return -1;
}

static int is_reserved_zone_suffix(const char *s) {
    static const char *const prefs[] = {
        "QUICK", "SMART", "CS", "CV", "HP", "PS", "SL", "FAV", "STBY", "CH",
        "UP", "DOWN", "MU", "ON", "OFF", "SOURCE", NULL
    };
    for (int i = 0; prefs[i]; i++) {
        if (plg_prefix(s, prefs[i])) return 1;
    }
    return 0;
}

static int is_exact_mute_line(int zone, const char *line) {
    if (zone == 2) return strcmp(line, "Z2MUON") == 0 || strcmp(line, "Z2MUOFF") == 0;
    if (zone == 3) return strcmp(line, "Z3MUON") == 0 || strcmp(line, "Z3MUOFF") == 0;
    return strcmp(line, "MUON") == 0 || strcmp(line, "MUOFF") == 0;
}

static void apply_line(denon_dev_t *d, const char *line) {
    if (!line || !line[0]) return;
    int old_av = d->available, old_p = d->power, old_m = d->muted;
    int old_v = d->vol_tenths, old_mv = d->max_vol_tenths;
    char old_in[64];
    snprintf(old_in, sizeof(old_in), "%s", d->input_name);
    d->available = 1;

    if (d->zone == 1) {
        if (strcmp(line, "PWON") == 0) {
            if (d->power < 0) d->power = 1;
        } else if (strcmp(line, "PWSTANDBY") == 0) {
            d->power = 0;
        } else if (strcmp(line, "ZMON") == 0) {
            d->power = 1;
        } else if (strcmp(line, "ZMOFF") == 0) {
            d->power = 0;
        } else if (strncmp(line, "MVMAX ", 6) == 0) {
            int mv = parse_vol_digits(line + 6);
            if (mv > 0) d->max_vol_tenths = mv;
        } else if (line[0] == 'M' && line[1] == 'V' && is_all_digits(line + 2)) {
            int v = parse_vol_digits(line + 2);
            if (v >= 0) d->vol_tenths = v;
        } else if (strcmp(line, "MUON") == 0) {
            d->muted = 1;
        } else if (strcmp(line, "MUOFF") == 0) {
            d->muted = 0;
        } else if (strncmp(line, "SI", 2) == 0 && line[2]) {
            snprintf(d->input_code, sizeof(d->input_code), "%s", line + 2);
            map_input_name(d, d->input_code, d->input_name, sizeof(d->input_name));
        } else if (strncmp(line, "MS", 2) == 0 && line[2]) {
            snprintf(d->sound_mode, sizeof(d->sound_mode), "%s", line + 2);
        }
    } else {
        const char *zp = (d->zone == 2) ? "Z2" : "Z3";
        if (strncmp(line, zp, 2) == 0 && line[2]) {
            const char *arg = line + 2;
            if (strcmp(arg, "ON") == 0) d->power = 1;
            else if (strcmp(arg, "OFF") == 0) d->power = 0;
            else if (strcmp(arg, "MUON") == 0) d->muted = 1;
            else if (strcmp(arg, "MUOFF") == 0) d->muted = 0;
            else if (is_all_digits(arg)) {
                int v = parse_vol_digits(arg);
                if (v >= 0) d->vol_tenths = v;
            } else if (lookup_cmd_for_input_code(arg) || !is_reserved_zone_suffix(arg)) {
                snprintf(d->input_code, sizeof(d->input_code), "%s", arg);
                map_input_name(d, d->input_code, d->input_name, sizeof(d->input_name));
            }
        }
    }

    if (d->toggle_pending && d->toggle_until_ms && plg_mono_ms() < d->toggle_until_ms) {
        int is_pwr = (d->zone == 1)
            ? (strcmp(line, "PWON") == 0 || strcmp(line, "PWSTANDBY") == 0 ||
               strcmp(line, "ZMON") == 0 || strcmp(line, "ZMOFF") == 0)
            : (strlen(line) >= 4 && strncmp(line, d->zone == 2 ? "Z2" : "Z3", 2) == 0 &&
               (strcmp(line + 2, "ON") == 0 || strcmp(line + 2, "OFF") == 0));
        if (d->toggle_pending == 1 && is_pwr) {
            if (d->power >= 0) {
                if (d->zone == 1 && !d->power) {
                    dev_send_telnet(d, "PWON");
                    dev_send_telnet(d, "ZMON");
                } else {
                    char cmd[32];
                    build_ascii_command(d->zone, d->max_vol_tenths, d->power ? "PowerOff" : "PowerOn", 0, cmd, sizeof(cmd));
                    dev_send_telnet(d, cmd);
                }
            }
            d->toggle_pending = 0;
            d->toggle_until_ms = 0;
        } else if (d->toggle_pending == 2 && is_exact_mute_line(d->zone, line)) {
            if (d->muted >= 0) {
                char cmd[32];
                build_ascii_command(d->zone, d->max_vol_tenths, d->muted ? "MuteOff" : "MuteOn", 0, cmd, sizeof(cmd));
                dev_send_telnet(d, cmd);
            }
            d->toggle_pending = 0;
            d->toggle_until_ms = 0;
        }
    }

    if (d->report_state && (d->available != old_av || d->power != old_p || d->muted != old_m ||
        d->vol_tenths != old_v || d->max_vol_tenths != old_mv || strcmp(d->input_name, old_in) != 0)) {
        mark_dirty();
    }
}

static void dev_rx_feed(denon_dev_t *d, const unsigned char *data, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = data[i];
        if (d->iac_state == 1) {
            if (c == 0xFF) {
                d->iac_state = 0;
                if (d->line_len + 1 < sizeof(d->line)) d->line[d->line_len++] = (char)c;
            } else if (c >= 0xFB && c <= 0xFE) {
                d->iac_state = 2;
            } else {
                d->iac_state = 0;
            }
            continue;
        }
        if (d->iac_state == 2) {
            d->iac_state = 0;
            continue;
        }
        if (c == 0xFF) {
            d->iac_state = 1;
            continue;
        }
        if (c == '\r') {
            d->line[d->line_len] = '\0';
            if (d->line_len > 0) apply_line(d, d->line);
            d->line_len = 0;
        } else if (c == '\n') {
            continue;
        } else if (c >= 0x20 && c < 0x7F && d->line_len + 1 < sizeof(d->line)) {
            d->line[d->line_len++] = (char)c;
        }
    }
}

static void dev_send_sync_queries(denon_dev_t *d) {
    if (d->zone == 1) {
        dev_send_telnet(d, "PW?");
        dev_send_telnet(d, "ZM?");
        dev_send_telnet(d, "MV?");
        dev_send_telnet(d, "MU?");
        dev_send_telnet(d, "SI?");
        dev_send_telnet(d, "MS?");
    } else if (d->zone == 2) {
        dev_send_telnet(d, "Z2?");
        dev_send_telnet(d, "Z2MU?");
    } else {
        dev_send_telnet(d, "Z3?");
        dev_send_telnet(d, "Z3MU?");
    }
}

static void dev_start_connect(denon_dev_t *d, uint64_t now) {
    if (d->force_http || d->sock >= 0 || d->connecting || !d->host[0]) return;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)d->port);
    if (plg_resolve_ipv4(d->host, &sin.sin_addr) != 0) {
        d->last_connect_try_ms = now;
        d->connect_fails++;
        return;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    d->last_connect_try_ms = now;
    int r = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (r == 0) {
        d->sock = fd;
        d->connect_fails = 0;
        d->telnet_unreachable = 0;
        d->last_rx_ms = now;
        d->last_keepalive_ms = now;
        if (!d->mac_learned) { wol_learn(plg_data_dir(ID), d->host); d->mac_learned = 1; }
        dev_send_sync_queries(d);
    } else if (errno == EINPROGRESS) {
        d->connecting = 1;
        d->cfd = fd;
        d->connect_deadline_ms = now + CONNECT_TIMEOUT_MS;
    } else {
        close(fd);
        d->connect_fails++;
        d->telnet_unreachable = 1;
    }
}

static int run_command_on_dev(denon_dev_t *d, const plg_msg_t *m, int *used_wol, char *err, size_t err_sz) {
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

    if (plg_streq(m->command, "PowerOn") && d->zone == 1) {
        if (!d->force_http && d->sock >= 0) {
            if (dev_send_telnet(d, "PWON") == 0 && dev_send_telnet(d, "ZMON") == 0) return 0;
        }
        int hrc = http_send_cmd(d, "PWON");
        if (hrc == 0) {
            (void)http_send_cmd(d, "ZMON");
            if (!d->mac_learned) { wol_learn(plg_data_dir(ID), d->host); d->mac_learned = 1; }
            if (d->report_state) d->next_http_poll_ms = 0;
            return 0;
        }
        if (wol_wake(plg_data_dir(ID), d->host, d->mac, NULL, 0) == 0) {
            printf("[*] " ID ": sent Wake-on-LAN to %s\n", d->host);
            if (used_wol) *used_wol = 1;
            return 0;
        }
        snprintf(err, err_sz, hrc == -2 ? "receiver unreachable" : "command failed");
        return -1;
    }

    if (plg_streq(m->command, "PowerToggle") || plg_streq(m->command, "Power")) {
        if (d->sock >= 0 && !d->force_http) {
            if (d->power >= 0) {
                if (d->zone == 1 && !d->power) {
                    return (dev_send_telnet(d, "PWON") == 0 && dev_send_telnet(d, "ZMON") == 0) ? 0 : -1;
                }
                char cmd[32];
                build_ascii_command(d->zone, d->max_vol_tenths, d->power ? "PowerOff" : "PowerOn", 0, cmd, sizeof(cmd));
                return dev_send_telnet(d, cmd);
            }
            d->toggle_pending = 1;
            d->toggle_until_ms = plg_mono_ms() + 3000;
            dev_send_telnet(d, d->zone == 2 ? "Z2?" : d->zone == 3 ? "Z3?" : "ZM?");
            return 0;
        }
        if (http_poll_state(d) == 0 && d->power >= 0) {
            if (d->zone == 1 && !d->power) {
                int r = http_send_cmd(d, "PWON");
                if (r == 0) (void)http_send_cmd(d, "ZMON");
                return r == 0 ? 0 : -1;
            }
            char cmd[32];
            build_ascii_command(d->zone, d->max_vol_tenths, d->power ? "PowerOff" : "PowerOn", 0, cmd, sizeof(cmd));
            return http_send_cmd(d, cmd) == 0 ? 0 : -1;
        }
        snprintf(err, err_sz, "cannot query power state");
        return -1;
    }

    if (plg_streq(m->command, "MuteToggle") || plg_streq(m->command, "VolumeMute") || plg_streq(m->command, "Mute")) {
        if (d->sock >= 0 && !d->force_http) {
            if (d->muted >= 0) {
                char cmd[32];
                build_ascii_command(d->zone, d->max_vol_tenths, d->muted ? "MuteOff" : "MuteOn", 0, cmd, sizeof(cmd));
                return dev_send_telnet(d, cmd);
            }
            d->toggle_pending = 2;
            d->toggle_until_ms = plg_mono_ms() + 3000;
            dev_send_telnet(d, d->zone == 2 ? "Z2MU?" : d->zone == 3 ? "Z3MU?" : "MU?");
            return 0;
        }
        if (http_poll_state(d) == 0 && d->muted >= 0) {
            char cmd[32];
            build_ascii_command(d->zone, d->max_vol_tenths, d->muted ? "MuteOff" : "MuteOn", 0, cmd, sizeof(cmd));
            return http_send_cmd(d, cmd) == 0 ? 0 : -1;
        }
        snprintf(err, err_sz, "cannot query mute state");
        return -1;
    }

    char ascii[128];
    if (build_ascii_command(d->zone, d->max_vol_tenths, m->command, m->value, ascii, sizeof(ascii)) != 0) {
        snprintf(err, err_sz, "unknown command");
        return -1;
    }

    if (!d->force_http && d->sock >= 0) {
        if (dev_send_telnet(d, ascii) == 0) return 0;
    }

    int hrc = http_send_cmd(d, ascii);
    if (hrc == 0) {
        if (!d->mac_learned) { wol_learn(plg_data_dir(ID), d->host); d->mac_learned = 1; }
        if (d->report_state) d->next_http_poll_ms = 0;
        return 0;
    }

    snprintf(err, err_sz, hrc == -2 ? "receiver unreachable" : "command failed");
    return -1;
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

static denon_dev_t *upsert_dev(const char *dev_id, const char *host, int port, int http_port,
                               int http_explicit, int zone, int force_http, const char *mac,
                               int from_inventory) {
    if (!dev_id || !dev_id[0] || !host || !host[0]) return NULL;
    denon_dev_t *d = NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].device_id, dev_id) == 0) { d = &s_devs[i]; break; }
    }
    if (!d) {
        if (s_ndevs >= MAX_DEVS) return NULL;
        d = &s_devs[s_ndevs++];
        memset(d, 0, sizeof(*d));
        snprintf(d->device_id, sizeof(d->device_id), "%s", dev_id);
        d->sock = -1;
        d->cfd = -1;
        d->power = -1;
        d->muted = -1;
        d->vol_tenths = -1;
        d->max_vol_tenths = DEFAULT_MAX_VOL_TENTHS;
        d->report_state = from_inventory ? 1 : 0;
        d->seen_in_inv = from_inventory ? 1 : 0;
    } else if (from_inventory) {
        d->report_state = 1;
        d->seen_in_inv = 1;
    }
    int changed = (strcmp(d->host, host) != 0 || d->port != port || d->force_http != force_http);
    if (strcmp(d->host, host) != 0) d->mac_learned = 0;
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = (port > 0 && port <= 65535) ? port : DEFAULT_TELNET_PORT;
    d->http_port = (http_port > 0 && http_port <= 65535) ? http_port : DEFAULT_HTTP_PORT;
    d->http_port_explicit = http_explicit;
    d->zone = (zone >= 1 && zone <= 3) ? zone : 1;
    d->force_http = force_http;
    if (mac && mac[0]) snprintf(d->mac, sizeof(d->mac), "%s", mac);
    if (changed && (d->sock >= 0 || d->connecting)) dev_close(d, 0);
    return d;
}

static void on_inv_device(const char *dev, const char *cfg, const char *inputs) {
    char plug[48], ss[24];
    plg_json_str(dev, "plugin", plug, sizeof(plug));
    plg_json_str(dev, "stateSource", ss, sizeof(ss));
    if (strcmp(plug, ID) != 0 || !plg_streq(ss, "plugin")) return;

    char dev_id[64], host[128], mac[24], transport[16];
    plg_json_str(dev, "id", dev_id, sizeof(dev_id));
    const char *psrc = cfg[0] ? cfg : dev;
    plg_json_str(psrc, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(psrc, "ip_address", host, sizeof(host));
    plg_json_str(psrc, "mac", mac, sizeof(mac));
    plg_json_str(psrc, "transport", transport, sizeof(transport));
    long cp = plg_json_int(psrc, "port", DEFAULT_TELNET_PORT);
    long chp = plg_json_int(psrc, "http_port", -1);
    int http_explicit = (chp > 0 && chp <= 65535) ? 1 : 0;
    int http_port = http_explicit ? (int)chp : DEFAULT_HTTP_PORT;
    long cz = plg_json_int(psrc, "zone", 1);
    int force_http = plg_streq(transport, "http") ? 1 : 0;

    denon_dev_t *d = upsert_dev(dev_id, host, (int)cp, http_port, http_explicit,
                                (int)cz, force_http, mac, 1);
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
            dev_close(&s_devs[i], 0);
            removed = 1;
            continue;
        }
        if (w != i) s_devs[w] = s_devs[i];
        w++;
    }
    s_ndevs = w;
    if (removed) mark_dirty();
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
    int due_heartbeat = (s_last_report_ms && now - s_last_report_ms >= REPORT_HEARTBEAT_MS);
    if (!s_report_dirty && !due_heartbeat) return;
    if (s_last_report_ms && now - s_last_report_ms < REPORT_MIN_GAP_MS) return;
    if (!due_heartbeat && now - s_dirty_last_ms < REPORT_SETTLE_MS && now - s_dirty_first_ms < 2000) return;

    char states[3072];
    size_t pos = 0;
    states[pos++] = '[';
    int count = 0;
    for (int i = 0; i < s_ndevs && pos + 256 < sizeof(states); i++) {
        const denon_dev_t *d = &s_devs[i];
        if (!d->report_state) continue;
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
        if (d->available && d->vol_tenths >= 0 && d->max_vol_tenths > 0) {
            double norm = (double)d->vol_tenths / (double)d->max_vol_tenths;
            if (norm > 1.0) norm = 1.0;
            pos += (size_t)snprintf(states + pos, sizeof(states) - pos,
                                    ",\"volume\":%.3f,\"muted\":%s",
                                    norm, d->muted == 1 ? "true" : "false");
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
    char brand[64];
} ssdp_dev_t;

static int discover_denon_devices(ssdp_dev_t *out, int max_out, int wait_ms) {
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

        char mfg[64], name[96], model[64];
        xml_tag_ci(xml, "manufacturer", mfg, sizeof(mfg));
        if (!strcasestr(mfg, "Denon") && !strcasestr(mfg, "Marantz")) continue;
        xml_tag_ci(xml, "friendlyName", name, sizeof(name));
        xml_tag_ci(xml, "modelName", model, sizeof(model));
        snprintf(out[found].host, sizeof(out[0].host), "%s", xml_host);
        snprintf(out[found].name, sizeof(out[0].name), "%s", name[0] ? name : xml_host);
        snprintf(out[found].model, sizeof(out[0].model), "%s", model[0] ? model : mfg);
        snprintf(out[found].brand, sizeof(out[0].brand), "%s", mfg);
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
        int n = discover_denon_devices(devs, 8, 2500);
        if (n <= 0) {
            plg_status(ID, 0, "start_pair", "error",
                       "No Denon or Marantz AV receiver answered on the LAN. "
                       "Set Network Control to Always On or enter its IP manually.", "");
            return;
        }
        char esc_host[96], cfg[256], msg[384];
        plg_json_escape(devs[0].host, esc_host, sizeof(esc_host));
        snprintf(cfg, sizeof(cfg), "\"host\":\"%s\",\"port\":23,\"http_port\":8080,\"zone\":1", esc_host);
        snprintf(msg, sizeof(msg), "Found %s (%s) at %s%s",
                 devs[0].name, devs[0].model, devs[0].host,
                 n > 1 ? " (more found via --discover)" : "");
        plg_status(ID, 1, "start_pair", "done", msg, cfg);
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    char mac[24], transport[16], err[128];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    plg_json_str(buf, "transport", transport, sizeof(transport));
    long cp = plg_json_int(buf, "port", DEFAULT_TELNET_PORT);
    long chp = plg_json_int(buf, "http_port", -1);
    int http_explicit = (chp > 0 && chp <= 65535) ? 1 : 0;
    int http_port = http_explicit ? (int)chp : DEFAULT_HTTP_PORT;
    long cz = plg_json_int(buf, "zone", 1);
    int force_http = plg_streq(transport, "http") ? 1 : 0;

    denon_dev_t *d = upsert_dev(m.device_id[0] ? m.device_id : "0", m.host, (int)cp, http_port,
                                http_explicit, (int)cz, force_http, mac, 0);
    if (!d) { plg_reply(-1, &m, 0, "device limit reached"); return; }
    d->last_cmd_ms = plg_mono_ms();

    if (!d->force_http && d->sock < 0 && !d->connecting && !d->telnet_unreachable) {
        int fd = plg_tcp_connect(d->host, d->port, CONNECT_TIMEOUT_MS);
        if (fd >= 0) {
            int flags = fcntl(fd, F_GETFL, 0);
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            d->sock = fd;
            d->connect_fails = 0;
            d->last_rx_ms = plg_mono_ms();
            d->last_keepalive_ms = d->last_rx_ms;
            if (!d->mac_learned) { wol_learn(plg_data_dir(ID), d->host); d->mac_learned = 1; }
            dev_send_sync_queries(d);
        } else {
            d->telnet_unreachable = 1;
            d->last_connect_try_ms = plg_mono_ms();
            d->connect_fails++;
        }
    }

    int used_wol = 0;
    int rc = run_command_on_dev(d, &m, &used_wol, err, sizeof(err));
    plg_reply(-1, &m, rc == 0, rc == 0 ? "" : err);
}

static void tick_devices(uint64_t now) {
    for (int i = 0; i < s_ndevs; i++) {
        denon_dev_t *d = &s_devs[i];
        if (!d->report_state) {
            if (d->connecting && now >= d->connect_deadline_ms) {
                dev_abort_connect(d);
            }
            if (d->sock >= 0) {
                if (d->tx_len > 0) dev_flush_tx(d);
                if (d->sock >= 0 && now - d->last_rx_ms >= SILENCE_MS) {
                    dev_close(d, 0);
                } else if (d->sock >= 0 && d->tx_len == 0 && d->last_cmd_ms &&
                           now - d->last_cmd_ms >= CMD_ONLY_IDLE_MS) {
                    dev_close(d, 0);
                }
            }
            continue;
        }
        if (d->force_http) {
            if (now >= d->next_http_poll_ms) http_poll_state(d);
            continue;
        }
        if (d->connecting && now >= d->connect_deadline_ms) {
            dev_abort_connect(d);
            d->connect_fails++;
            d->telnet_unreachable = 1;
        }
        if (d->sock < 0 && !d->connecting) {
            uint64_t wait = (uint64_t)CONNECT_RETRY_MS << (d->connect_fails > 4 ? 4 : d->connect_fails);
            if (wait > CONNECT_BACKOFF_MAX_MS) wait = CONNECT_BACKOFF_MAX_MS;
            if (!d->last_connect_try_ms || now - d->last_connect_try_ms >= wait) {
                dev_start_connect(d, now);
            }
            if (d->telnet_unreachable && now >= d->next_http_poll_ms) {
                http_poll_state(d);
            }
        }
        if (d->sock >= 0) {
            if (d->tx_len > 0) dev_flush_tx(d);
            if (d->sock >= 0 && now - d->last_rx_ms >= SILENCE_MS) {
                printf("[-] " ID ": %s:%d silent, reconnecting\n", d->host, d->port);
                dev_close(d, 1);
            } else if (d->sock >= 0 && now - d->last_keepalive_ms >= KEEPALIVE_MS &&
                       now - d->last_rx_ms >= KEEPALIVE_MS) {
                d->last_keepalive_ms = now;
                dev_send_telnet(d, d->zone == 2 ? "Z2?" : d->zone == 3 ? "Z3?" : "PW?");
            }
        }
    }
}

static int run_discover(int wait_ms) {
    ssdp_dev_t devs[16];
    int n = discover_denon_devices(devs, 16, wait_ms);
    if (n == 0) {
        printf("[-] No Denon or Marantz AV receivers discovered.\n");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        printf("[+] %s | brand=%s | model=%s | %s (telnet:23 / http:8080)\n",
               devs[i].name, devs[i].brand, devs[i].model, devs[i].host);
    }
    return 0;
}

static int run_probe(const char *host, int port, int zone) {
    int fd = plg_tcp_connect(host, port, 1500);
    if (fd < 0) {
        printf("[-] %s:%d unreachable\n", host, port);
        return 1;
    }
    denon_dev_t d;
    memset(&d, 0, sizeof(d));
    snprintf(d.host, sizeof(d.host), "%s", host);
    d.port = port;
    d.zone = (zone >= 1 && zone <= 3) ? zone : 1;
    d.sock = fd;
    d.power = -1;
    d.muted = -1;
    d.vol_tenths = -1;
    d.max_vol_tenths = DEFAULT_MAX_VOL_TENTHS;
    dev_send_sync_queries(&d);
    uint64_t deadline = plg_mono_ms() + 1200;
    while (plg_mono_ms() < deadline) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int rem = (int)(deadline - plg_mono_ms());
        if (rem <= 0 || poll(&pfd, 1, rem) <= 0) break;
        unsigned char buf[1024];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        dev_rx_feed(&d, buf, (size_t)n);
    }
    close(fd);
    printf("[+] %s:%d zone=%d power=%s volume=%d.%d/%d.%d muted=%s input=%s\n",
           host, port, d.zone,
           d.power == 1 ? "on" : d.power == 0 ? "off" : "unknown",
           d.vol_tenths >= 0 ? d.vol_tenths / 10 : -1,
           d.vol_tenths >= 0 ? d.vol_tenths % 10 : 0,
           d.max_vol_tenths / 10, d.max_vol_tenths % 10,
           d.muted == 1 ? "on" : "off",
           d.input_code[0] ? d.input_code : "(none)");
    return 0;
}

#ifndef DENON_AVR_TEST
int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--discover") == 0) {
        int wait_ms = argc >= 3 ? atoi(argv[2]) : 2500;
        return run_discover(wait_ms > 0 ? wait_ms : 2500);
    }
    if (argc >= 3 && strcmp(argv[1], "--probe") == 0) {
        int port = argc >= 4 ? atoi(argv[3]) : DEFAULT_TELNET_PORT;
        int zone = argc >= 5 ? atoi(argv[4]) : 1;
        return run_probe(argv[2], port > 0 ? port : DEFAULT_TELNET_PORT, zone);
    }

    char sock_path[108];
    int hub_fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (hub_fd < 0) return 1;

    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);
    if (s_session == 0) s_session = 1;

    avr_inv_start(&s_inv);

    while (plg_running) {
        struct pollfd pfds[2 + MAX_DEVS];
        int pmap[2 + MAX_DEVS];
        int nfds = 0;
        pfds[nfds].fd = hub_fd;
        pfds[nfds].events = POLLIN;
        pmap[nfds] = -1;
        nfds++;
        if (s_inv.fd >= 0) {
            pfds[nfds].fd = s_inv.fd;
            pfds[nfds].events = s_inv.sent ? POLLIN : POLLOUT;
            pmap[nfds] = -2;
            nfds++;
        }
        for (int i = 0; i < s_ndevs; i++) {
            denon_dev_t *d = &s_devs[i];
            if (d->sock >= 0) {
                pfds[nfds].fd = d->sock;
                pfds[nfds].events = POLLIN | (d->tx_len > 0 ? POLLOUT : 0);
                pmap[nfds] = i;
                nfds++;
            } else if (d->connecting && d->cfd >= 0) {
                pfds[nfds].fd = d->cfd;
                pfds[nfds].events = POLLOUT;
                pmap[nfds] = i;
                nfds++;
            }
        }
        int pr = poll(pfds, (nfds_t)nfds, 100);
        uint64_t now = plg_mono_ms();
        if (pr > 0) {
            for (int k = 0; k < nfds; k++) {
                if (!pfds[k].revents) continue;
                if (pmap[k] == -1 && (pfds[k].revents & POLLIN)) {
                    char buf[4096];
                    ssize_t n = recv(hub_fd, buf, sizeof(buf) - 1, 0);
                    if (n > 0) { buf[n] = '\0'; handle_dgram(buf); }
                } else if (pmap[k] == -2 && s_inv.fd >= 0) {
                    avr_inv_step(&s_inv, pfds[k].revents);
                } else if (pmap[k] >= 0) {
                    denon_dev_t *d = &s_devs[pmap[k]];
                    if (d->connecting && pfds[k].fd == d->cfd) {
                        int err = 0;
                        socklen_t el = sizeof(err);
                        if (getsockopt(d->cfd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) {
                            d->sock = d->cfd;
                            d->cfd = -1;
                            d->connecting = 0;
                            d->connect_fails = 0;
                            d->telnet_unreachable = 0;
                            d->last_rx_ms = now;
                            d->last_keepalive_ms = now;
                            if (!d->mac_learned) { wol_learn(plg_data_dir(ID), d->host); d->mac_learned = 1; }
                            dev_send_sync_queries(d);
                        } else {
                            dev_abort_connect(d);
                            d->connect_fails++;
                            d->telnet_unreachable = 1;
                        }
                    } else if (d->sock >= 0 && pfds[k].fd == d->sock) {
                        if (pfds[k].revents & POLLIN) {
                            unsigned char rx[1024];
                            ssize_t n = recv(d->sock, rx, sizeof(rx), 0);
                            if (n > 0) {
                                d->last_rx_ms = now;
                                dev_rx_feed(d, rx, (size_t)n);
                            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                                dev_close(d, 1);
                                continue;
                            }
                        }
                        if (d->sock >= 0 && (pfds[k].revents & POLLOUT)) dev_flush_tx(d);
                        if (d->sock >= 0 && (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL))) dev_close(d, 1);
                    }
                }
            }
        } else if (s_inv.fd >= 0) {
            avr_inv_step(&s_inv, 0);
        }
        now = plg_mono_ms();
        if (s_inv.fd < 0 && now >= s_inv.next) {
            avr_inv_start(&s_inv);
        }
        tick_devices(now);
        maybe_report();
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    for (int i = 0; i < s_ndevs; i++) dev_close(&s_devs[i], 0);
    close(hub_fd);
    unlink(sock_path);
    return 0;
}
#endif
