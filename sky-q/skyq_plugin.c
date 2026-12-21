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
 * offline box never holds back keys (and their repeats) for its 1.5 s timeout. */
#include "plugin.h"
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
static uint64_t s_session, s_seq, s_next_state_ms, s_last_report_ms;
static int s_dirty;
static int s_next_dev;

static dev_t_ *remember(const plg_msg_t *m, int rest_port) {
    if (!m->device_id[0]) return NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].device_id, m->device_id) == 0) {
            snprintf(s_devs[i].host, sizeof(s_devs[i].host), "%s", m->host);
            s_devs[i].rest_port = rest_port;
            return &s_devs[i];
        }
    }
    if (s_ndevs >= MAX_DEVS) return NULL;
    dev_t_ *d = &s_devs[s_ndevs++];
    memset(d, 0, sizeof(*d));
    snprintf(d->device_id, sizeof(d->device_id), "%s", m->device_id);
    snprintf(d->host, sizeof(d->host), "%s", m->host);
    d->rest_port = rest_port;
    d->power = SKYQ_OFFLINE;
    return d;
}

static void report_states(int fd) {
    char states[1536];
    size_t pos = 0;
    states[pos++] = '[';
    for (int i = 0; i < s_ndevs && pos + 180 < sizeof(states); i++) {
        if (!s_devs[i].known) continue;
        char id_esc[96];
        plg_json_escape(s_devs[i].device_id, id_esc, sizeof(id_esc));
        pos += (size_t)snprintf(states + pos, sizeof(states) - pos,
                                "%s{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\"}", pos > 1 ? "," : "",
                                id_esc, s_devs[i].power == SKYQ_OFFLINE ? "false" : "true",
                                s_devs[i].power == SKYQ_OFFLINE ? "unknown" : skyq_power_name(s_devs[i].power));
    }
    if (pos == 1) return;
    states[pos++] = ']';
    states[pos] = '\0';
    plg_state_send(fd, ID, s_session, ++s_seq, states);
    s_last_report_ms = plg_mono_ms();
    s_dirty = 0;
}

/* A change once REPORT_GAP_MS passed since the last report, else a heartbeat when due */
static void flush_states(int fd) {
    uint64_t since = plg_mono_ms() - s_last_report_ms;
    if ((s_dirty && since >= REPORT_GAP_MS) || (s_ndevs > 0 && since >= HEARTBEAT_MS)) report_states(fd);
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
    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);
    char buf[4096];
    while (plg_running) {
        int r = plg_recv(fd, buf, sizeof(buf), 500);
        if (r < 0) break;
        if (r > 0) handle(fd, buf);
        if (plg_running) poll_state(fd);
        if (plg_running) flush_states(fd);
    }
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
