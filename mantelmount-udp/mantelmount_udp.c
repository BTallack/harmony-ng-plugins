/* MantelMount MM860 plugin for Harmony-NG.
 *
 * The MM860 takes short ASCII commands over UDP port 81, each ended by a CR:
 *   MMR0..MMR9  recall Home (0) or preset M1..M9
 *   MMS1..MMS9  save the current position as preset 1..9
 *   MMJ0..MMJ4  jog: 0 stop, 1 right, 2 up, 3 left, 4 down
 *   MMQ         status query (answered with one CSV line)
 * Protocol as used by github.com/midibach/ha-mantelmount-mm860, checked against an MM860 with
 * firmware 563. The Hub's own TCP and HTTP commands cannot send UDP, hence this plugin.
 *
 * Commands: Home, M1..M9, Stop, JogUp/JogDown/JogLeft/JogRight (DirectionUp.. also work), SaveM1..SaveM9.
 * A raw MMR#, MMS# or MMJ# is accepted as well. The status query is only sent by the pairing
 * button ("Check the mount"), never as a command.
 *
 * Rules of the Hub (docs/PLUGINS.md in harmony-ng): foreground, one poll() loop, a held key is
 * released when no repeat or release arrives for PLG_HOLD_DEADLINE_MS, one-shot commands act on
 * tap or press only. Nothing is written to flash. */
#include "plugin.h"

#define ID "mantelmount-udp"
#define DEFAULT_PORT 81
#define REPLY_MS 1500
#define JOG_RESEND_MS 150   /* the mount jogs only while jog commands keep coming (as the Toolbox sends them) */
#define JOG_MAX_GAP_MS 1000 /* a longer gap between two events is a new jog */

static int s_udp = -1;
static int s_quiet; /* the jog resends are not logged */

/* The jog in progress, so that a lost key release still stops the motor */
static int s_jog_on;
static uint64_t s_jog_last, s_jog_sent;
static char s_jog_wire[8];
static uint64_t s_jog_gap; /* the longest gap between the events of this jog: its deadline follows it */
static char s_jog_host[64];
static int s_jog_port = DEFAULT_PORT;

static int mount_send(const char *host, int port, const char *wire) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    if (plg_resolve_ipv4(host, &to.sin_addr) != 0) {
        printf("[-] " ID ": cannot resolve '%s'\n", host);
        return -1;
    }
    char pkt[16];
    int n = snprintf(pkt, sizeof(pkt), "%s\r", wire);
    if (sendto(s_udp, pkt, (size_t)n, 0, (struct sockaddr *)&to, sizeof(to)) != n) {
        printf("[-] " ID ": send to %s:%d failed: %s\n", host, port, strerror(errno));
        return -1;
    }
    if (!s_quiet) printf("[*] " ID ": %s -> %s:%d\n", wire, host, port);
    return 0;
}

/* MMQ and its one-line answer (other answers that arrive meanwhile are skipped). 0 when answered. */
static int mount_query(const char *host, int port, char *reply, size_t sz) {
    char junk[256];
    while (recv(s_udp, junk, sizeof(junk), MSG_DONTWAIT) > 0) {
    }
    if (mount_send(host, port, "MMQ") != 0) return -1;
    uint64_t end = plg_mono_ms() + REPLY_MS;
    for (;;) {
        uint64_t now = plg_mono_ms();
        if (now >= end) return -1;
        struct pollfd p = { .fd = s_udp, .events = POLLIN };
        if (poll(&p, 1, (int)(end - now)) <= 0) return -1;
        ssize_t n = recv(s_udp, reply, sz - 1, 0);
        if (n <= 0) continue;
        reply[n] = '\0';
        if (strncmp(reply, "MMQ", 3) == 0) return 0;
    }
}

/* The firmware number: the 10th field of the status line */
static int firmware_of(const char *reply, char *out, size_t sz) {
    int field = 0;
    out[0] = '\0';
    for (const char *p = reply; *p; p++) {
        if (field == 9) {
            size_t i = 0;
            while (p[i] >= '0' && p[i] <= '9' && i + 1 < sz) {
                out[i] = p[i];
                i++;
            }
            out[i] = '\0';
            return i > 0;
        }
        if (*p == ',') field++;
    }
    return 0;
}

/* Plugin command to wire command (without the CR). 1 when known; *jog is set for a jog. */
static int map_command(const char *cmd, char *wire, int *jog) {
    *jog = 0;
    if (plg_streq(cmd, "Home")) { strcpy(wire, "MMR0"); return 1; }
    if (plg_streq(cmd, "Stop")) { strcpy(wire, "MMJ0"); return 1; }
    if ((cmd[0] == 'M' || cmd[0] == 'm') && cmd[1] >= '1' && cmd[1] <= '9' && !cmd[2]) {
        snprintf(wire, 8, "MMR%c", cmd[1]);
        return 1;
    }
    if (plg_prefix(cmd, "SaveM") && cmd[5] >= '1' && cmd[5] <= '9' && !cmd[6]) {
        snprintf(wire, 8, "MMS%c", cmd[5]);
        return 1;
    }
    if (plg_streq(cmd, "JogRight") || plg_streq(cmd, "DirectionRight")) { strcpy(wire, "MMJ1"); *jog = 1; return 1; }
    if (plg_streq(cmd, "JogUp") || plg_streq(cmd, "DirectionUp")) { strcpy(wire, "MMJ2"); *jog = 1; return 1; }
    if (plg_streq(cmd, "JogLeft") || plg_streq(cmd, "DirectionLeft")) { strcpy(wire, "MMJ3"); *jog = 1; return 1; }
    if (plg_streq(cmd, "JogDown") || plg_streq(cmd, "DirectionDown")) { strcpy(wire, "MMJ4"); *jog = 1; return 1; }
    /* raw MMR#, MMS# (1..9) or MMJ# (0..4): never the status query or anything longer */
    if (cmd[0] == 'M' && cmd[1] == 'M' && cmd[3] >= '0' && cmd[3] <= '9' && !cmd[4]) {
        if (cmd[2] == 'R') { strcpy(wire, cmd); return 1; }
        if (cmd[2] == 'S' && cmd[3] != '0') { strcpy(wire, cmd); return 1; }
        if (cmd[2] == 'J' && cmd[3] <= '4') { strcpy(wire, cmd); *jog = cmd[3] != '0'; return 1; }
    }
    return 0;
}

static void jog_stop(const char *host, int port) {
    mount_send(host, port, "MMJ0");
    s_jog_on = 0;
}

static void pair_check(const char *host, int port) {
    if (!host[0]) {
        plg_status(ID, 0, "start_pair", "error", "Enter the mount's IP address first", "");
        return;
    }
    char reply[256], fw[16], msg[96];
    if (mount_query(host, port, reply, sizeof(reply)) != 0) {
        plg_status(ID, 0, "start_pair", "error", "No answer from the mount (check the IP address and UDP port)", "");
        return;
    }
    if (firmware_of(reply, fw, sizeof(fw))) snprintf(msg, sizeof(msg), "Mount answered (firmware %s)", fw);
    else snprintf(msg, sizeof(msg), "Mount answered");
    plg_status(ID, 1, "start_pair", "done", msg, "");
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    int port = (int)plg_json_int(buf, "port", DEFAULT_PORT);
    if (port < 1 || port > 65535) port = DEFAULT_PORT;

    if (plg_streq(m.action, "start_pair")) {
        pair_check(m.host, port);
        return;
    }
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        printf("[-] " ID ": '%s' ignored: the device has no IP address\n", m.command);
        return;
    }

    char wire[8];
    int jog;
    if (!map_command(m.command, wire, &jog)) {
        printf("[-] " ID ": unknown command '%s'\n", m.command);
        return;
    }

    if (!jog) {
        if (!plg_once(&m)) return;
        if (strcmp(wire, "MMJ0") == 0) s_jog_on = 0;
        mount_send(m.host, port, wire);
        return;
    }

    /* A jog runs while the key is held: press starts it, repeats keep it alive, release stops it.
     * A tap (web UI, MQTT) has no release: the hold deadline stops it, a short nudge. */
    if (m.is_release) {
        jog_stop(m.host, port);
        return;
    }
    uint64_t now = plg_mono_ms();
    printf("[*] " ID ": %s %s (%llu ms after the last)\n", m.command, m.is_repeat ? "repeat" : m.is_press ? "press" : "tap",
           s_jog_on ? (unsigned long long)(now - s_jog_last) : 0ULL);
    /* A repeat, or the same jog sent again while it runs (a Hub button that sends one command per
     * repeat), keeps it running: stopping and restarting it makes the mount jerk */
    if (s_jog_on && (m.is_repeat || strcmp(wire, s_jog_wire) == 0)) {
        if (now - s_jog_last > s_jog_gap && now - s_jog_last <= JOG_MAX_GAP_MS) s_jog_gap = now - s_jog_last;
        s_jog_last = now;
        return;
    }
    if (m.is_repeat) return; /* a repeat of a jog that has stopped: not started again */
    if (mount_send(m.host, port, wire) == 0) {
        /* the same jog again soon after one that stopped: its events come that far apart */
        s_jog_gap = strcmp(wire, s_jog_wire) == 0 && s_jog_last && now - s_jog_last <= JOG_MAX_GAP_MS ? now - s_jog_last : 0;
        s_jog_on = 1;
        s_jog_sent = now;
        snprintf(s_jog_wire, sizeof(s_jog_wire), "%s", wire);
        s_jog_last = now;
        snprintf(s_jog_host, sizeof(s_jog_host), "%s", m.host);
        s_jog_port = port;
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (s_udp < 0) {
        perror("socket AF_INET");
        return 1;
    }
    char buf[4096];
    while (plg_running) {
        int r = plg_recv(fd, buf, sizeof(buf), 100); /* short: the jog deadline is checked below */
        if (r < 0) break;
        if (s_jog_on && plg_mono_ms() - s_jog_sent >= JOG_RESEND_MS) {
            s_quiet = 1;
            mount_send(s_jog_host, s_jog_port, s_jog_wire);
            s_quiet = 0;
            s_jog_sent = plg_mono_ms();
        }
        if (s_jog_on) {
            uint64_t limit = s_jog_gap * 3 / 2 > PLG_HOLD_DEADLINE_MS ? s_jog_gap * 3 / 2 : PLG_HOLD_DEADLINE_MS;
            if (plg_mono_ms() - s_jog_last > limit) jog_stop(s_jog_host, s_jog_port);
        }
        if (r > 0) handle(buf);
    }
    if (s_jog_on) jog_stop(s_jog_host, s_jog_port); /* never leave the motor running */
    close(fd);
    close(s_udp);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
