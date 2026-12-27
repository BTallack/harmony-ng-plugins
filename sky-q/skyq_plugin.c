/* Sky Q receiver (DE/UK) over the local network: keys on TCP 49160, power state from
 * http://<host>:9006/as/system/information ("activeStandby").
 *
 * PowerOn / PowerOff are discrete: the box has one power key, so it is sent only when the state
 * read first is the other one (PowerOn: activeStandby true, PowerOff: false). PowerToggle sends it
 * always. Known devices get their power reported to the Hub as state datagrams (docs/API.md
 * 13.4: "on", "off"; an unreachable box is available false, power "unknown"), one device checked
 * per STATE_EVERY_MS. Changes go out coalesced over REPORT_GAP_MS, unchanged ones as a
 * heartbeat every HEARTBEAT_MS (the Hub marks a silent reporter unknown after 90 s).
 * The background check gives way to the Hub: it is given up as soon as a datagram arrives, so an
 * offline box never holds back keys (and their repeats) for its 1.5 s timeout.
 *
 * Which devices: the Hub's device list (common/hub_devices.h, read at start and every minute)
 * names those of this plugin whose state source is the plugin, so their state is reported from
 * the start, not only after their first command. A Hub without that list (an older firmware):
 * the devices are learned from their commands. */
#include "plugin.h"
#include "hub_devices.h"
#include "skyq_protocol.h"

#define ID "sky-q"
#define KEY_MS 2000
#define STATUS_MS 1500
#define STATE_EVERY_MS 10000
#define MAX_DEVS 8
#define REPORT_GAP_MS 2000
#define HEARTBEAT_MS 25000
#define RETRY_MS 1000 /* a background check given up for a datagram: again after this */

typedef struct {
    char device_id[64];
    char host[64];
    int rest_port;
    skyq_power_t power;
    int known;
} dev_t_;

static dev_t_ s_devs[MAX_DEVS];
static int s_ndevs;
static uint64_t s_next_state_ms, s_last_report_ms;
static int s_dirty, s_reported;
static int s_next_dev;
static int s_inv_ok; /* the Hub's device list was read: it alone says which devices to report */

static dev_t_ *find_dev(const char *id) {
    for (int i = 0; i < s_ndevs; i++)
        if (strcmp(s_devs[i].device_id, id) == 0) return &s_devs[i];
    return NULL;
}

/* The device of a command, its settings as the command carries them. Not in the Hub's list (its
 * state source is not the plugin): NULL, nothing is reported for it. */
static dev_t_ *remember(const plg_msg_t *m, int rest_port) {
    if (!m->device_id[0]) return NULL;
    dev_t_ *d = find_dev(m->device_id);
    if (d) {
        if (strcmp(d->host, m->host) != 0 || d->rest_port != rest_port) d->known = 0;
        snprintf(d->host, sizeof(d->host), "%s", m->host);
        d->rest_port = rest_port;
        return d;
    }
    if (s_inv_ok || s_ndevs >= MAX_DEVS) return NULL;
    d = &s_devs[s_ndevs++];
    memset(d, 0, sizeof(*d));
    snprintf(d->device_id, sizeof(d->device_id), "%s", m->device_id);
    snprintf(d->host, sizeof(d->host), "%s", m->host);
    d->rest_port = rest_port;
    d->power = SKYQ_OFFLINE;
    return d;
}

/* Every device checked so far; an unreachable one as available false (power unknown). A device
 * not checked yet is left out: the Hub has it as unknown. */
static void report_states(int fd) {
    for (int i = 0; i < s_ndevs; i++) {
        const dev_t_ *d = &s_devs[i];
        if (d->known)
            hub_state_add(&(hub_state_t){d->device_id, d->power != SKYQ_OFFLINE, skyq_power_name(d->power), -1, -1,
                                         NULL, NULL});
    }
    hub_state_send(fd, ID);
    s_last_report_ms = plg_mono_ms();
    s_dirty = 0;
    s_reported = 1;
}

/* A change once REPORT_GAP_MS passed since the last report, else a heartbeat when due (also an
 * empty one once something was reported: devices taken out of the list are then unknown) */
static void flush_states(int fd) {
    uint64_t since = plg_mono_ms() - s_last_report_ms;
    if ((s_dirty && since >= REPORT_GAP_MS) || ((s_ndevs > 0 || s_reported) && since >= HEARTBEAT_MS))
        report_states(fd);
}

/* ---- The Hub's device list ---- */

static inv_t s_inv = {.fd = -1};
static dev_t_ s_found[MAX_DEVS]; /* the devices of the list being read */
static int s_nfound;

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    if (s_nfound == MAX_DEVS) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    dev_t_ *d = &s_found[s_nfound];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->device_id, sizeof(d->device_id));
    plg_json_str(cfg, "host", d->host, sizeof(d->host));
    if (!d->host[0]) plg_json_str(cfg, "ip_address", d->host, sizeof(d->host));
    if (!d->device_id[0] || !d->host[0]) return;
    d->rest_port = (int)plg_json_num(cfg, "rest_port", SKYQ_REST_PORT, 1, 65535);
    d->power = SKYQ_OFFLINE;
    s_nfound++;
}

/* The list was read: it replaces the devices; what is known of one whose settings did not change
 * is kept. A new one is checked at once. */
static void inv_done(void) {
    int changed = s_nfound != s_ndevs || !s_inv_ok;
    for (int i = 0; i < s_nfound; i++) {
        dev_t_ *f = &s_found[i], *old = find_dev(f->device_id);
        if (old && strcmp(old->host, f->host) == 0 && old->rest_port == f->rest_port) *f = *old;
        else changed = 1;
    }
    s_inv_ok = 1;
    if (!changed) return;
    memcpy(s_devs, s_found, sizeof(s_devs));
    s_ndevs = s_nfound;
    s_next_dev = 0;
    s_next_state_ms = 0;
    s_dirty = 1;
    printf("[*] " ID ": reporting the state of %d device(s)\n", s_ndevs);
}

static void set_power(int fd, dev_t_ *d, skyq_power_t p) {
    if (!d) return;
    if (!d->known || d->power != p) s_dirty = 1;
    d->power = p;
    d->known = 1;
    flush_states(fd);
}

/* Keys the box should repeat while a remote button is held */
static int repeats(int code) {
    return (code >= 16 && code <= 19) || code == 6 || code == 7 || code == 69 || code == 71;
}

static int key(const char *host, int port, int code, const char *cmd) {
    int rc = skyq_send_key(host, port, code, KEY_MS);
    printf("[%c] " ID ": %s %s (key %d)%s\n", rc == 0 ? '+' : '-', host, cmd, code, rc == 0 ? "" : " failed");
    return rc;
}

/* PowerOn (want_on 1) / PowerOff (want_on 0): the power key only from the other state */
static void power(int fd, const plg_msg_t *m, dev_t_ *d, int port, int rest_port, int want_on) {
    skyq_power_t st = skyq_power_state(m->host, rest_port, STATUS_MS);
    set_power(fd, d, st);
    if (st == SKYQ_OFFLINE) {
        printf("[-] " ID ": %s offline, %s not sent\n", m->host, m->command);
        plg_reply(fd, m, 0, "offline");
        return;
    }
    if ((st == SKYQ_ON) == want_on) {
        printf("[*] " ID ": %s already %s\n", m->host, skyq_power_name(st));
        plg_reply(fd, m, 1, skyq_power_name(st));
        return;
    }
    int ok = key(m->host, port, 0, m->command) == 0;
    if (ok) set_power(fd, d, want_on ? SKYQ_ON : SKYQ_STANDBY);
    plg_reply(fd, m, ok, ok ? (want_on ? "on" : "off") : "no answer on the remote port");
}

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    int port = (int)plg_json_int(buf, "port", SKYQ_REMOTE_PORT);
    int rest_port = (int)plg_json_int(buf, "rest_port", SKYQ_REST_PORT);
    if (!skyq_port_ok(port)) port = SKYQ_REMOTE_PORT;
    if (!skyq_port_ok(rest_port)) rest_port = SKYQ_REST_PORT;

    if (plg_streq(m.action, "start_pair")) {
        /* the Check button: the status port, then the remote port's handshake (no key sent) */
        skyq_power_t st = m.host[0] ? skyq_power_state(m.host, rest_port, STATUS_MS) : SKYQ_OFFLINE;
        int keys = st != SKYQ_OFFLINE && skyq_probe_remote(m.host, port, KEY_MS) == 0;
        char msg[128];
        if (st == SKYQ_OFFLINE) snprintf(msg, sizeof(msg), "No answer on port %d", rest_port);
        else if (!keys) snprintf(msg, sizeof(msg), "Sky Q found (%s), but no remote on port %d", skyq_power_name(st), port);
        else snprintf(msg, sizeof(msg), "Sky Q found (%s), remote ready", skyq_power_name(st));
        plg_status(ID, keys, "start_pair", keys ? "done" : "error", msg, "");
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    dev_t_ *d = remember(&m, rest_port);

    if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "PowerOff")) {
        if (plg_once(&m)) power(fd, &m, d, port, rest_port, plg_streq(m.command, "PowerOn"));
        return;
    }
    if (plg_streq(m.command, "Status") || plg_streq(m.command, "PowerState")) {
        if (!plg_once(&m)) return;
        skyq_power_t st = skyq_power_state(m.host, rest_port, STATUS_MS);
        set_power(fd, d, st);
        printf("[*] " ID ": %s is %s\n", m.host, skyq_power_name(st));
        plg_reply(fd, &m, st != SKYQ_OFFLINE, skyq_power_name(st));
        return;
    }
    int code = skyq_key_code(m.command);
    if (code < 0) {
        printf("[-] " ID ": unknown command %s\n", m.command);
        if (plg_once(&m)) plg_reply(fd, &m, 0, "unknown command");
        return;
    }
    if (m.is_release || (m.is_repeat && !repeats(code))) return;
    int ok = key(m.host, port, code, m.command) == 0;
    /* a toggle flips a known state only; an unknown one (offline) waits for the next check */
    if (code == 0 && ok && d && d->known && d->power != SKYQ_OFFLINE)
        set_power(fd, d, d->power == SKYQ_ON ? SKYQ_STANDBY : SKYQ_ON);
    if (plg_once(&m)) plg_reply(fd, &m, ok, ok ? "" : "no answer on the remote port");
}

/* One device's power per STATE_EVERY_MS (bounded by STATUS_MS), given up for a datagram */
static void poll_state(int fd) {
    if (s_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (now < s_next_state_ms) return;
    dev_t_ *d = &s_devs[s_next_dev % s_ndevs];
    skyq_power_t st = skyq_power_state_ex(d->host, d->rest_port, STATUS_MS, fd);
    if (st == SKYQ_ABORTED) {
        s_next_state_ms = plg_mono_ms() + RETRY_MS;
        return;
    }
    s_next_dev++;
    s_next_state_ms = plg_mono_ms() + STATE_EVERY_MS / (uint64_t)s_ndevs;
    set_power(fd, d, st);
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    /* no SA_RESTART: SIGTERM ends a network wait at once (exit well under 1 s) */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = plg_on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    char buf[4096];
    while (plg_running) {
        if (s_inv.fd < 0 && plg_mono_ms() >= s_inv.next) {
            s_nfound = 0;
            inv_start(&s_inv);
        }
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}};
        int r = poll(p, 2, 500);
        if (r < 0 && errno != EINTR) break;
        if (r > 0 && (p[0].revents & POLLIN)) {
            ssize_t n;
            while (plg_running && (n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(fd, buf);
            }
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, r > 0 ? p[1].revents : 0, inv_device)) inv_done();
        if (plg_running) poll_state(fd);
        if (plg_running) flush_states(fd);
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
