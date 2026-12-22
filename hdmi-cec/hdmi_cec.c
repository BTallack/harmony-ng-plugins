/* hdmi-cec: TVs, receivers and players on the HDMI bus, through the Linux CEC adapter
 * (/dev/cec0: a Raspberry Pi's HDMI port, an Amlogic box, a Pulse-Eight USB adapter). For
 * harmony-ng on Linux (harmony-ng-linux): a Hub has no HDMI port.
 *
 * Each Hub device of this plugin names one device on the bus (config "target": "tv", "audio",
 * a physical address such as "2.5.0.0", or a logical address 0-14). Its commands:
 *   PowerOn       the TV: Image View On; when the TV does not answer (an LG in deep standby), the
 *                 audio system is woken instead, which wakes the TV over its own HDMI link.
 *                 Another device: the Power On key.
 *   PowerOff      Standby to the device; PowerOffAll: Standby to every device; PowerToggle: the Power key
 *   InputSelect   the TV and receiver show this device (Set Stream Path to its physical address,
 *                 also for a device that does not take part in CEC itself)
 *   InputHdmi1-9  the device's own HDMI input N (the TV's 2.0.0.0, a receiver at 2.0.0.0: 2.N.0.0)
 *   VolumeUp/Down, MuteToggle, MuteOn, MuteOff: an audio system's volume. A tap is one step:
 *                 the key stays pressed until the reported volume changes (a quick press is often
 *                 ignored). Held: the key repeats until released.
 *   Navigation, playback and number keys: User Control Pressed/Released, held while held.
 * State (stateSource "plugin"): the device's power, and an audio system's volume and mute.
 *
 * The plugin is a CEC initiator only: the kernel answers the bus's questions to it (physical
 * address, version, ...) and refuses the rest. It claims a Playback logical address named
 * "Harmony" when the adapter has none, and never makes itself the active source.
 *
 * HNG_CEC_DEVICE: the adapter (default /dev/cec0), or "unix:<path>" for the test's fake bus
 * (test_fake_cec.py: one line per message, "TX <hex> <reply opcode>", answered "ACK [<hex>]",
 * "NACK", "ABORT" or "TIMEOUT"). */
#include "plugin.h"
#include "hub_devices.h"
#include <sys/ioctl.h>
#include <linux/cec.h>

#define ID "hdmi-cec"
#define MAX_DEVS 16
#define STATE_HEARTBEAT_MS 15000 /* state reports this often */
#define STATE_AFTER_CMD_MS 1500  /* and this long after a command */
#define SCAN_MS 300000           /* the bus's devices are listed again this often */
#define RESCAN_MS 30000          /* a device not found is looked for again after this long at most */
#define RECLAIM_MS 10000         /* no logical address yet: try again */
#define VOLUME_POLLS 8           /* a volume tap waits this many audio status answers at most */

enum { TX_OK = 0, TX_NACK = 1, TX_ABORT = 2, TX_TIMEOUT = 3, TX_ERR = -1 };
#define LA_TV 0
#define LA_AUDIO 5
#define LA_BROADCAST 15
#define PA_NONE 0xFFFF

static int s_sock = -1;  /* the Hub's datagrams */
static int s_cec = -1;   /* the adapter, or the fake bus */
static int s_fake;
static uint8_t s_la = 0xF; /* ours, 0xF: none */
static uint64_t s_claim_at;

/* ---- The bus ---- */

static FILE *s_fake_in;

static int fake_open(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sun = {.sun_family = AF_UNIX};
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", path);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    s_fake_in = fdopen(dup(fd), "r");
    return fd;
}

/* One message to dest (data: opcode and operands). reply: the opcode to wait for, 0 for none;
 * its message goes to rx (rx[0] the header). TX_OK, or why not. */
static int cec_tx_once(uint8_t dest, const uint8_t *data, int n, uint8_t reply, uint8_t rx[16], int *rx_len) {
    if (s_cec < 0 || n < 1 || n > 15) return TX_ERR;
    if (rx_len) *rx_len = 0;
    if (s_fake) {
        char line[128];
        int k = snprintf(line, sizeof(line), "TX %X%X", s_la & 0xF, dest & 0xF);
        for (int i = 0; i < n; i++) k += snprintf(line + k, sizeof(line) - (size_t)k, "%02X", data[i]);
        snprintf(line + k, sizeof(line) - (size_t)k, " %02X\n", reply);
        if (plg_send_all(s_cec, line, strlen(line)) != 0 || !fgets(line, sizeof(line), s_fake_in)) return TX_ERR;
        if (strncmp(line, "NACK", 4) == 0) return TX_NACK;
        if (strncmp(line, "ABORT", 5) == 0) return TX_ABORT;
        if (strncmp(line, "TIMEOUT", 7) == 0) return TX_TIMEOUT;
        if (strncmp(line, "ACK", 3) != 0) return TX_ERR;
        const char *h = line + 3;
        while (*h == ' ') h++;
        int len = 0;
        while (len < 16 && plg_hex_nibble(h[0]) >= 0 && plg_hex_nibble(h[1]) >= 0) {
            if (rx) rx[len] = (uint8_t)(plg_hex_nibble(h[0]) << 4 | plg_hex_nibble(h[1]));
            len++;
            h += 2;
        }
        if (reply && len < 2) return TX_TIMEOUT;
        if (rx_len) *rx_len = len;
        return TX_OK;
    }
    struct cec_msg m;
    memset(&m, 0, sizeof(m));
    m.len = (uint32_t)n + 1;
    m.msg[0] = (uint8_t)((s_la & 0xF) << 4 | (dest & 0xF));
    memcpy(m.msg + 1, data, (size_t)n);
    m.reply = reply;
    m.timeout = reply ? 1000 : 0;
    if (ioctl(s_cec, CEC_TRANSMIT, &m) != 0) return TX_ERR;
    if (!(m.tx_status & CEC_TX_STATUS_OK)) return (m.tx_status & CEC_TX_STATUS_NACK) ? TX_NACK : TX_ERR;
    if (!reply) return TX_OK;
    if (m.rx_status & CEC_RX_STATUS_FEATURE_ABORT) return TX_ABORT;
    if (!(m.rx_status & CEC_RX_STATUS_OK)) return TX_TIMEOUT;
    if (rx) memcpy(rx, m.msg, m.len > 16 ? 16 : m.len);
    if (rx_len) *rx_len = (int)m.len;
    return TX_OK;
}

/* cec_tx_once, traced to stdout when HNG_CEC_DEBUG is set */
static int cec_tx(uint8_t dest, const uint8_t *data, int n, uint8_t reply, uint8_t rx[16], int *rx_len) {
    static int debug = -1;
    if (debug < 0) debug = getenv("HNG_CEC_DEBUG") && getenv("HNG_CEC_DEBUG")[0];
    uint64_t t0 = debug ? plg_mono_ms() : 0;
    int r = cec_tx_once(dest, data, n, reply, rx, rx_len);
    if (debug)
        printf("[.] " ID ": to %u op %02X %02X -> %d in %llu ms, reply %02X\n", dest & 0xF, data[0],
               n > 1 ? data[1] : 0, r, (unsigned long long)(plg_mono_ms() - t0),
               r == TX_OK && rx && rx_len && *rx_len > 2 ? rx[2] : 0);
    return r;
}

static const char *tx_why(int r) {
    return r == TX_NACK ? "the device did not answer on HDMI-CEC" : r == TX_ABORT ? "the device refused the message"
         : r == TX_TIMEOUT ? "no answer from the device" : "the HDMI-CEC adapter is not ready";
}

/* Our logical address: the one the adapter has, else a Playback one named Harmony */
static void cec_claim(void) {
    s_claim_at = plg_mono_ms();
    if (s_fake) {
        s_la = 8; /* the fake bus: Playback 2 */
        return;
    }
    struct cec_log_addrs la;
    memset(&la, 0, sizeof(la));
    if (ioctl(s_cec, CEC_ADAP_G_LOG_ADDRS, &la) != 0) return;
    if (la.num_log_addrs == 0) {
        memset(&la, 0, sizeof(la));
        la.cec_version = CEC_OP_CEC_VERSION_1_4;
        la.vendor_id = CEC_VENDOR_ID_NONE;
        la.num_log_addrs = 1;
        snprintf(la.osd_name, sizeof(la.osd_name), "Harmony");
        la.primary_device_type[0] = CEC_OP_PRIM_DEVTYPE_PLAYBACK;
        la.log_addr_type[0] = CEC_LOG_ADDR_TYPE_PLAYBACK;
        la.all_device_types[0] = CEC_OP_ALL_DEVTYPE_PLAYBACK;
        la.flags = CEC_LOG_ADDRS_FL_ALLOW_UNREG_FALLBACK;
        if (ioctl(s_cec, CEC_ADAP_S_LOG_ADDRS, &la) != 0) {
            printf("[-] " ID ": no logical address: %s\n", strerror(errno));
            return;
        }
        if (ioctl(s_cec, CEC_ADAP_G_LOG_ADDRS, &la) != 0) return;
    }
    uint8_t mine = la.log_addr[0];
    if (la.num_log_addrs && mine != CEC_LOG_ADDR_INVALID && mine != s_la)
        printf("[*] " ID ": on the bus as logical address %u\n", mine);
    s_la = la.num_log_addrs && mine != CEC_LOG_ADDR_INVALID ? mine : 0xF;
}

static int cec_open(void) {
    const char *dev = getenv("HNG_CEC_DEVICE");
    if (!dev || !dev[0]) dev = "/dev/cec0";
    s_fake = strncmp(dev, "unix:", 5) == 0;
    s_cec = s_fake ? fake_open(dev + 5) : open(dev, O_RDWR | O_CLOEXEC);
    if (s_cec < 0) {
        printf("[-] " ID ": %s: %s\n", dev, strerror(errno));
        return -1;
    }
    if (!s_fake) {
        struct cec_caps caps;
        uint32_t mode = CEC_MODE_INITIATOR | CEC_MODE_NO_FOLLOWER;
        if (ioctl(s_cec, CEC_ADAP_G_CAPS, &caps) != 0 || ioctl(s_cec, CEC_S_MODE, &mode) != 0) {
            printf("[-] " ID ": %s is not a CEC adapter: %s\n", dev, strerror(errno));
            close(s_cec);
            s_cec = -1;
            return -1;
        }
        printf("[*] " ID ": %s (%s)\n", dev, caps.driver);
    }
    cec_claim();
    return 0;
}

/* ---- Addresses ---- */

static void pa_text(uint16_t pa, char out[16]) {
    if (pa == PA_NONE) snprintf(out, 16, "f.f.f.f");
    else snprintf(out, 16, "%u.%u.%u.%u", pa >> 12, (pa >> 8) & 0xF, (pa >> 4) & 0xF, pa & 0xF);
}

/* "2.5.0.0": the physical address; PA_NONE when s is not one */
static uint16_t pa_parse(const char *s) {
    unsigned a, b, c, d;
    char tail;
    if (sscanf(s, "%x.%x.%x.%x%c", &a, &b, &c, &d, &tail) != 4 || a > 15 || b > 15 || c > 15 || d > 15) return PA_NONE;
    return (uint16_t)(a << 12 | b << 8 | c << 4 | d);
}

/* Input n (1-15) of the device at pa: the first level below it */
static uint16_t pa_child(uint16_t pa, int n) {
    if (pa == PA_NONE || n < 1 || n > 15) return PA_NONE;
    for (int shift = 12; shift >= 0; shift -= 4)
        if (((pa >> shift) & 0xF) == 0) return (uint16_t)(pa | (uint16_t)n << shift);
    return PA_NONE; /* a fourth-level device has no inputs on the bus */
}

/* What is on the bus: physical address, vendor and name of each logical address (from scan) */
typedef struct {
    int present;
    uint16_t pa;
    uint8_t type;
    char name[15];
} bus_dev_t;
static bus_dev_t s_bus[15];
static uint64_t s_scanned;

static const char *la_name(int la) {
    static const char *n[] = {"TV", "Recorder 1", "Recorder 2", "Tuner 1", "Playback 1", "Audio system", "Tuner 2",
                              "Tuner 3", "Playback 2", "Recorder 3", "Tuner 4", "Playback 3", "Backup 1", "Backup 2",
                              "Specific"};
    return la >= 0 && la < 15 ? n[la] : "?";
}

static void scan(void) {
    if (s_la == 0xF) return; /* not on the bus yet: nothing to ask with */
    s_scanned = plg_mono_ms();
    for (int la = 0; la < 15; la++) {
        bus_dev_t *b = &s_bus[la];
        memset(b, 0, sizeof(*b));
        b->pa = PA_NONE;
        if (la == s_la) continue;
        uint8_t q = 0x83, rx[16]; /* Give Physical Address -> Report Physical Address */
        int n = 0;
        if (cec_tx((uint8_t)la, &q, 1, 0x84, rx, &n) != TX_OK || n < 5) continue;
        b->present = 1;
        b->pa = (uint16_t)(rx[2] << 8 | rx[3]);
        b->type = rx[4];
        q = 0x46; /* Give OSD Name -> Set OSD Name */
        if (cec_tx((uint8_t)la, &q, 1, 0x47, rx, &n) == TX_OK && n > 2) {
            int k = 0;
            for (int i = 2; i < n && k < 14; i++) if (rx[i] >= 0x20 && rx[i] < 0x7F) b->name[k++] = (char)rx[i];
            while (k && b->name[k - 1] == ' ') k--;
            b->name[k] = '\0';
        }
    }
}

/* ---- The Hub's devices ---- */

typedef struct {
    char id[64];
    char target[32];
    int report;
} dev_cfg_t;
static dev_cfg_t s_dev[MAX_DEVS], s_found[MAX_DEVS];
static int s_ndev, s_nfound;
static inv_t s_inv = {.fd = -1};
static int s_state_on, s_dirty;
static uint64_t s_reported, s_report_at;

/* The target's logical address (-1: none on the bus) and, when need_pa (or the target is one),
 * physical address. Scans the bus only when it must: a scan asks all 15 addresses and takes seconds. */
static void resolve(const char *target, int *la, uint16_t *pa, int need_pa) {
    *la = -1;
    *pa = PA_NONE;
    char t[32];
    snprintf(t, sizeof(t), "%s", target);
    for (char *c = t; *c; c++) *c = (char)tolower((unsigned char)*c);
    if (!t[0] || !strcmp(t, "tv")) {
        *la = LA_TV;
        *pa = 0x0000;
        return;
    }
    if (!strcmp(t, "audio") || !strcmp(t, "receiver") || !strcmp(t, "avr") || !strcmp(t, "soundbar")) *la = LA_AUDIO;
    else if (strchr(t, '.')) *pa = pa_parse(t);
    else {
        char *end;
        long n = strtol(t, &end, 10);
        if (end != t && !*end && n >= 0 && n < 15) *la = (int)n;
    }
    uint64_t age = s_scanned ? plg_mono_ms() - s_scanned : UINT64_MAX;
    if (*la >= 0) {
        if (!need_pa) return;
        if (age > SCAN_MS || (!s_bus[*la].present && age > RESCAN_MS)) scan();
        *pa = s_bus[*la].present ? s_bus[*la].pa : PA_NONE;
        return;
    }
    if (*pa == PA_NONE) return;
    for (int pass = 0; pass < 2 && *la < 0; pass++) {
        if (pass || age > SCAN_MS) {
            if (pass && age <= RESCAN_MS) break;
            scan();
            age = 0;
        }
        for (int i = 0; i < 15; i++) if (s_bus[i].present && s_bus[i].pa == *pa) *la = i;
    }
}

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    if (s_nfound == MAX_DEVS) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    dev_cfg_t *d = &s_found[s_nfound];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    plg_json_str(cfg, "target", d->target, sizeof(d->target));
    plg_json_str(dev, "stateSource", v, sizeof(v));
    d->report = strcmp(v, "plugin") == 0;
    if (d->id[0]) s_nfound++;
}

static void inv_done(void) {
    if (s_nfound != s_ndev || memcmp(s_dev, s_found, sizeof(dev_cfg_t) * (size_t)s_nfound) != 0) s_dirty = 1;
    memcpy(s_dev, s_found, sizeof(s_dev));
    s_ndev = s_nfound;
}

/* ---- Commands ---- */

static const struct { const char *name; uint8_t key; } KEYS[] = {
    {"Select", 0x00}, {"OK", 0x00}, {"DirectionUp", 0x01}, {"DirectionDown", 0x02}, {"DirectionLeft", 0x03},
    {"DirectionRight", 0x04}, {"Home", 0x09}, {"Menu", 0x09}, {"Setup", 0x0A}, {"Back", 0x0D}, {"Exit", 0x0D},
    {"ChannelUp", 0x30}, {"ChannelDown", 0x31}, {"PrevChannel", 0x32}, {"InputNext", 0x34}, {"Info", 0x35},
    {"Guide", 0x53}, {"PageUp", 0x37}, {"PageDown", 0x38}, {"PowerToggle", 0x40}, {"VolumeUp", 0x41},
    {"VolumeDown", 0x42}, {"Mute", 0x43}, {"MuteToggle", 0x43}, {"Play", 0x44}, {"Stop", 0x45},
    {"Pause", 0x46}, {"Record", 0x47}, {"Rewind", 0x48}, {"FastForward", 0x49}, {"Eject", 0x4A},
    {"SkipForward", 0x4B}, {"Next", 0x4B}, {"SkipBack", 0x4C}, {"Previous", 0x4C}, {"PlayPause", 0x61},
    {"Red", 0x72}, {"Green", 0x73}, {"Yellow", 0x74}, {"Blue", 0x71},
};

static int key_of(const char *cmd) {
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) if (plg_streq(cmd, KEYS[i].name)) return KEYS[i].key;
    if (strlen(cmd) == 7 && plg_prefix(cmd, "Number") && cmd[6] >= '0' && cmd[6] <= '9') return 0x20 + cmd[6] - '0';
    if (strlen(cmd) == 1 && cmd[0] >= '0' && cmd[0] <= '9') return 0x20 + cmd[0] - '0';
    return -1;
}

static int key_down(int la, uint8_t key) {
    uint8_t m[2] = {0x44, key};
    return cec_tx((uint8_t)la, m, 2, 0, NULL, NULL);
}

static int key_up(int la) {
    uint8_t m = 0x45;
    return cec_tx((uint8_t)la, &m, 1, 0, NULL, NULL);
}

/* An audio system's volume (0-100, -1 unknown) and mute (-1 unknown) */
static int audio_status(int la, int *vol, int *mute) {
    uint8_t q = 0x71, rx[16];
    int n = 0, r = cec_tx((uint8_t)la, &q, 1, 0x7A, rx, &n);
    *vol = *mute = -1;
    if (r != TX_OK || n < 3) return r == TX_OK ? TX_TIMEOUT : r;
    *mute = rx[2] >> 7;
    *vol = (rx[2] & 0x7F) <= 100 ? rx[2] & 0x7F : -1;
    return TX_OK;
}

/* One step: the key stays pressed until the reported status changes */
static int volume_step(int la, uint8_t key) {
    int v0, m0, v, mu, r = audio_status(la, &v0, &m0);
    if (r != TX_OK) { /* no status to follow: a plain press */
        r = key_down(la, key);
        usleep(300000);
        key_up(la);
        return r;
    }
    /* One press, held while the status catches up: the receiver reports it late, and every
     * further press would be another step */
    r = key_down(la, key);
    for (int i = 0; r == TX_OK && i < VOLUME_POLLS; i++)
        if (audio_status(la, &v, &mu) == TX_OK && (v != v0 || mu != m0)) break;
    key_up(la);
    return r;
}

/* The held key: released when no repeat came in time */
static struct { int la; uint8_t key; uint64_t until; } s_held = {-1, 0, 0};

static void release_held(void) {
    if (s_held.la >= 0) key_up(s_held.la);
    s_held.la = -1;
}

static int set_stream_path(uint16_t pa) {
    uint8_t m[3] = {0x86, (uint8_t)(pa >> 8), (uint8_t)pa};
    return cec_tx(LA_BROADCAST, m, 3, 0, NULL, NULL);
}

/* The command for target; NULL when done, else why not */
static const char *run(const plg_msg_t *m, const char *target) {
    int la;
    uint16_t pa;
    const char *c = m->command;
    resolve(target, &la, &pa, plg_streq(c, "InputSelect") || plg_prefix(c, "InputHdmi"));
    int r;
    if (plg_streq(c, "PowerOffAll")) {
        if (!plg_once(m)) return NULL;
        uint8_t s = 0x36;
        r = cec_tx(LA_BROADCAST, &s, 1, 0, NULL, NULL);
        return r == TX_OK ? NULL : tx_why(r);
    }
    if (plg_streq(c, "InputSelect") || (plg_prefix(c, "InputHdmi") && strlen(c) == 10)) {
        if (!plg_once(m)) return NULL;
        uint16_t to = plg_streq(c, "InputSelect") ? pa : pa_child(pa, c[9] - '0');
        if (to == PA_NONE) return pa == PA_NONE ? "the device's HDMI address is not known: set its target to a physical address such as 2.5.0.0"
                                                : "no such input";
        r = set_stream_path(to);
        return r == TX_OK ? NULL : tx_why(r);
    }
    if (la < 0) return "the device is not on the HDMI-CEC bus (its target names no device that answers)";
    if (plg_streq(c, "PowerOn")) {
        if (!plg_once(m)) return NULL;
        if (la == LA_TV) {
            uint8_t ivo = 0x04;
            r = cec_tx(LA_TV, &ivo, 1, 0, NULL, NULL);
            if (r == TX_OK) return NULL;
            printf("[*] " ID ": the TV does not answer: waking the audio system, which wakes the TV\n");
        }
        int to = la == LA_TV ? LA_AUDIO : la;
        r = key_down(to, 0x6D); /* Power On Function */
        key_up(to);
        return r == TX_OK ? NULL : tx_why(r);
    }
    if (plg_streq(c, "PowerOff")) {
        if (!plg_once(m)) return NULL;
        uint8_t s = 0x36;
        r = cec_tx((uint8_t)la, &s, 1, 0, NULL, NULL);
        return r == TX_OK ? NULL : tx_why(r);
    }
    if (plg_streq(c, "MuteOn") || plg_streq(c, "MuteOff")) {
        if (!plg_once(m)) return NULL;
        int v, mu, want = plg_streq(c, "MuteOn");
        r = audio_status(la, &v, &mu);
        if (r != TX_OK) return tx_why(r);
        if (mu == want) return NULL;
        r = volume_step(la, 0x43);
        return r == TX_OK ? NULL : tx_why(r);
    }
    int key = key_of(c);
    if (key < 0) return "unknown command";
    if (m->is_release) {
        release_held();
        return NULL;
    }
    if (m->stale) return NULL;
    int volume = key == 0x41 || key == 0x42 || key == 0x43;
    if (m->is_tap && volume) r = volume_step(la, (uint8_t)key);
    else if (m->is_tap) {
        r = key_down(la, (uint8_t)key);
        key_up(la);
    } else { /* press or repeat: down until the release */
        if (s_held.la >= 0 && (s_held.la != la || s_held.key != key)) release_held();
        r = key_down(la, (uint8_t)key);
        s_held.la = la;
        s_held.key = (uint8_t)key;
        s_held.until = plg_mono_ms() + PLG_HOLD_DEADLINE_MS;
    }
    return r == TX_OK ? NULL : tx_why(r);
}

/* The Check button: what is on the bus, for the device's target field */
static void check_bus(void) {
    if (s_la == 0xF) cec_claim();
    if (s_cec < 0 || s_la == 0xF) {
        plg_status(ID, 0, "start_pair", "error", s_cec < 0 ? "No HDMI-CEC adapter (/dev/cec0): is the HDMI cable in?"
                                                           : "The HDMI-CEC adapter has no address on the bus yet: is the TV or receiver on?", "");
        return;
    }
    scan();
    char msg[480] = "", pa[16];
    size_t k = 0;
    for (int la = 0; la < 15; la++) {
        if (!s_bus[la].present) continue;
        pa_text(s_bus[la].pa, pa);
        k += (size_t)snprintf(msg + k, sizeof(msg) - k, "%s%s %s%s%s%s", k ? "; " : "", pa, la_name(la),
                              s_bus[la].name[0] ? " (" : "", s_bus[la].name, s_bus[la].name[0] ? ")" : "");
        if (k >= sizeof(msg)) break;
    }
    plg_status(ID, k > 0, "start_pair", k ? "done" : "error",
               k ? msg : "No other device answers on HDMI-CEC: turn on HDMI control (CEC) in the TV's and receiver's settings", "");
    printf("[*] " ID ": on the bus: %s\n", k ? msg : "nothing");
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        check_bus();
        return;
    }
    if (s_la == 0xF && plg_mono_ms() - s_claim_at > 1000) cec_claim();
    char target[32];
    plg_json_str(buf, "target", target, sizeof(target));
    const char *why = s_cec < 0 ? "no HDMI-CEC adapter (/dev/cec0)" : run(&m, target);
    if (why && plg_once(&m)) printf("[-] " ID ": %s refused: %s\n", m.command, why);
    if (plg_once(&m)) plg_reply(s_sock, &m, !why, why);
    if (!why) s_report_at = plg_mono_ms() + STATE_AFTER_CMD_MS;
}

/* ---- State reports ---- */

static void state_report(int fd) {
    for (int i = 0; i < s_ndev; i++) {
        const dev_cfg_t *d = &s_dev[i];
        if (!d->report) continue;
        int la, vol = -1, mute = -1, avail = 0;
        uint16_t pa;
        const char *power = "off";
        resolve(d->target, &la, &pa, 0);
        if (la >= 0) {
            uint8_t q = 0x8F, rx[16]; /* Give Device Power Status -> Report Power Status */
            int n = 0, r = cec_tx((uint8_t)la, &q, 1, 0x90, rx, &n);
            if (r == TX_OK && n >= 3) {
                avail = 1;
                power = rx[2] == 0 || rx[2] == 2 ? "on" : "off"; /* on, standby, to on, to standby */
            } else if (r == TX_NACK) {
                avail = 1; /* a TV in deep standby stops answering */
            }
            if (avail && la == LA_AUDIO && !strcmp(power, "on")) audio_status(la, &vol, &mute);
        }
        hub_state_add(&(hub_state_t){d->id, avail, power, vol, mute, NULL, NULL});
    }
    s_reported = plg_mono_ms();
    s_report_at = 0;
    s_dirty = 0;
    hub_state_send(fd, ID);
}

/* ---- Main loop ---- */

static void sooner(int *timeout, uint64_t at, uint64_t now) {
    int left = at > now ? (int)(at - now) : 0;
    if (*timeout < 0 || left < *timeout) *timeout = left;
}

static int work(int fd) {
    uint64_t now = plg_mono_ms();
    if (s_held.la >= 0 && now >= s_held.until) release_held();
    if (s_inv.fd < 0 && now >= s_inv.next) {
        s_nfound = 0;
        inv_start(&s_inv);
    }
    if (s_cec >= 0 && s_la == 0xF && now - s_claim_at > RECLAIM_MS) cec_claim();
    int timeout = -1;
    now = plg_mono_ms();
    sooner(&timeout, s_inv.fd >= 0 ? s_inv.deadline : s_inv.next, now);
    int reports = 0;
    for (int i = 0; i < s_ndev; i++) reports |= s_dev[i].report;
    static int reported_some;
    if (s_state_on && s_cec >= 0 && (reports || reported_some)) {
        uint64_t at = s_report_at ? s_report_at : s_reported + (s_dirty ? 0 : STATE_HEARTBEAT_MS);
        if (!s_reported || now >= at) {
            state_report(fd);
            reported_some = reports;
            at = plg_mono_ms() + STATE_HEARTBEAT_MS;
        }
        sooner(&timeout, at, plg_mono_ms());
    }
    if (s_held.la >= 0) sooner(&timeout, s_held.until, now);
    if (s_cec >= 0 && s_la == 0xF) sooner(&timeout, s_claim_at + RECLAIM_MS, now);
    return timeout;
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_sock = fd;
    const char *hub = getenv("HARMONY_HUB_SOCKET");
    s_state_on = hub && hub[0];
    cec_open(); /* without an adapter the commands say so; it is opened again on a restart */
    static char buf[8192];
    while (plg_running) {
        int timeout = work(fd);
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}};
        int r = poll(p, 2, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (p[0].revents & POLLIN) {
            ssize_t n;
            while ((n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(buf);
            }
        }
        if (p[1].fd >= 0 && s_inv.fd == p[1].fd && inv_step(&s_inv, p[1].revents, inv_device)) inv_done();
    }
    release_held();
    if (s_inv.fd >= 0) close(s_inv.fd);
    if (s_cec >= 0) close(s_cec);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
