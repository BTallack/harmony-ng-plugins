/* Samsung soundbar (HW-Q900T and other Tizen "NetworkAudio" bars) over the local OCF API:
 * CoAP over DTLS 1.2 with the bar's pre-shared key (ocf_dtls.h), the commands in soundbar.h.
 * One session is kept open. Between keys, every SB_IDLE_MS and soon after a command, the bar's
 * state is read and reported to the Hub; that also finds a dead session before the next key press
 * does, and reopens it. An input command is checked, and sent again until the bar shows it.
 *
 * The identity and PSK are the bar's OCF credentials (the ones LocalThings uses); they are
 * never logged. */
#include "plugin.h"
#include "soundbar.h"

#define ID "samsung-soundbar"
#define DEFAULT_PORT 51879
#ifndef SB_SRC_BASE
#define SB_SRC_BASE 60000   /* source port = this + the bar's last IPv4 octet (LocalThings: 61000) */
#endif
#ifndef SB_IDLE_MS
#define SB_IDLE_MS 25000   /* the Hub wants a report at least every 30 s */
#endif
#ifndef SB_SOON_MS
#define SB_SOON_MS 1500    /* a command's effect is read this long after the last one */
#endif
#define SB_SOON_VOL_MS 5000   /* later after a volume key: the next tap would wait for the read */
#define SB_LATE_MS 3000       /* a volume press that waited longer is dropped: no jump later */
#ifndef SB_INPUT_MS
#define SB_INPUT_MS 1000   /* between checks of a wanted input */
#endif
#define SB_INPUT_SETTLE_MS (2 * SB_INPUT_MS)   /* a starting bar may go back: check once more */
#define SB_INPUT_TRY_MS (15 * SB_INPUT_MS)     /* then give up */
#ifndef SB_RETRY_MS
#define SB_RETRY_MS 30000   /* the idle check's wait after it could not open a session */
#endif
#ifndef SB_RPC_MS
#define SB_RPC_MS 2500
#endif

static sb_t s_sb;
#define ERR (s_sb.c.err ? s_sb.c.err : "failed")
static char s_host[64];       /* as configured; s_sb.ip is its address */
static int s_have;            /* a usable configuration has arrived */
static uint64_t s_retry_at;
static char s_pend[4096];     /* a datagram queued_repeats() read past, handled next */
static int s_npend;

static char s_dev[64];        /* shortcut: the last commanded Hub device is the one reported, for one
                               * bar; keep a list if a Hub gets two */
static uint64_t s_session, s_seq;
static uint64_t s_due;        /* when to read the state next */
static int s_step, s_power;   /* the state is read one resource per pass, so a key waits for one */
static char s_mode[32];
static char s_want[32];       /* the input the bar should show, "" for none */
static int s_seen;            /* it showed it once */
static uint64_t s_want_at, s_want_until;

/* Takes the config fields of a datagram; a change closes the session. 0, or -1 with reason. */
static int configure(const char *buf, const plg_msg_t *m, const char **reason) {
    char ident[96], psk[160], ip[16];
    unsigned char id[64], key[32];
    size_t il, kl;
    int port = (int)plg_json_int(buf, "port", DEFAULT_PORT), rc = -1;

    plg_json_str(buf, "identity", ident, sizeof ident);
    plg_json_str(buf, "psk", psk, sizeof psk);
    il = sb_hex(ident, id, sizeof id);
    kl = sb_hex(psk, key, sizeof key);
    memset(psk, 0, sizeof psk);
    if (il != 16 || (kl != 16 && kl != 32)) {
        *reason = "set Identity (the OCF UUID) and PSK (32 or 64 hex digits)";
    } else if (strlen(m->host) >= sizeof m->host - 1) {   /* plg_parse may have cut it */
        *reason = "host name too long";
    } else if (port < 1 || port > 65535) {
        *reason = "bad port";
    } else if (!plg_streq(m->host, s_host) || port != s_sb.port || il != s_sb.idlen || kl != s_sb.psklen
               || memcmp(id, s_sb.id, il) || memcmp(key, s_sb.psk, kl)) {
        if (plg_resolve_ipv4_text(m->host, ip) != 0) {
            *reason = "cannot resolve the host";
        } else {
            struct in_addr a;
            sb_close(&s_sb);
            s_want[0] = 0;
            inet_pton(AF_INET, ip, &a);
            snprintf(s_host, sizeof s_host, "%s", m->host);
            snprintf(s_sb.ip, sizeof s_sb.ip, "%s", ip);
            s_sb.port = port;
            s_sb.src = SB_SRC_BASE + (int)(ntohl(a.s_addr) & 0xFF);
            memcpy(s_sb.id, id, il);
            memcpy(s_sb.psk, key, kl);
            s_sb.idlen = il;
            s_sb.psklen = kl;
            s_have = 1;
            s_retry_at = 0;
            rc = 0;
        }
    } else {
        rc = 0;
    }
    memset(key, 0, sizeof key);
    return rc;
}

/* Counts the repeats of m's key already waiting (a held key the bar answers slower than the remote
 * repeats), so one write covers them all. Stops at the key's release; keeps any other datagram
 * for the main loop. */
static int queued_repeats(int fd, const plg_msg_t *m) {
    char b[sizeof s_pend];
    plg_msg_t q;
    int n = 0;
    while (!s_npend && plg_recv(fd, b, sizeof b, 0) > 0) {
        plg_parse(b, &q);
        int same = plg_streq(q.command, m->command) && !strcmp(q.device_id, m->device_id);
        if (same && q.is_repeat && !q.id[0]) { n += !q.stale; continue; }
        if (same && q.is_release) break;
        memcpy(s_pend, b, sizeof b);
        s_npend = 1;
    }
    return n;
}

/* Notes what a command that was sent means for the wanted input */
static void note_input(const char *cmd) {
    int i;
    if (plg_streq(cmd, "PowerOff") || plg_streq(cmd, "PowerToggle")) s_want[0] = 0;
    for (i = 0; sb_fixed[i][0]; i++) {
        if (strcmp(cmd, sb_fixed[i][0]) || strcmp(sb_fixed[i][1], "input")) continue;
        snprintf(s_want, sizeof s_want, "%s", sb_fixed[i][2]);
        s_seen = 0;
        s_want_at = plg_mono_ms() + SB_INPUT_MS;
        s_want_until = plg_mono_ms() + SB_INPUT_TRY_MS;
    }
}

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    const char *reason = NULL;
    char ts[24];
    int rc, repeating, steps = 1;
    uint64_t t0;

    plg_parse(buf, &m);
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        if (m.id[0]) plg_reply(fd, &m, 0, "no host configured");
        return;
    }
    repeating = plg_streq(m.command, "VolumeUp") || plg_streq(m.command, "VolumeDown");
    if (m.is_release || (!repeating && !plg_once(&m))) return;
    plg_json_str(buf, "ts", ts, sizeof ts);
    t0 = strtoull(ts, NULL, 10);
    if (repeating && t0 && plg_mono_ms() > t0 + SB_LATE_MS) {
        printf("[-] " ID ": %s waited too long, dropped\n", m.command);
        plg_reply(fd, &m, 0, "waited too long");
        return;
    }
    if (configure(buf, &m, &reason)) {
        printf("[-] " ID ": %s\n", reason);
        plg_reply(fd, &m, 0, reason);
        return;
    }
    if (m.device_id[0]) snprintf(s_dev, sizeof s_dev, "%s", m.device_id);
    t0 = plg_mono_ms();
    if (repeating) {
        steps += queued_repeats(fd, &m);
        rc = sb_volume_step(&s_sb, plg_streq(m.command, "VolumeUp") ? steps : -steps);
    } else {
        rc = sb_command(&s_sb, m.command, m.value);
    }
    if (rc == -2) {
        printf("[-] " ID ": unknown command '%s'\n", m.command);
        plg_reply(fd, &m, 0, "unknown command");
        return;
    }
    s_step = 0;
    s_due = plg_mono_ms() + (repeating ? SB_SOON_VOL_MS : SB_SOON_MS);
    if (!rc) note_input(m.command);
    if (rc && !s_sb.c.up) s_retry_at = plg_mono_ms() + SB_RETRY_MS;   /* no session: idle() waits */
    if (rc) printf("[-] " ID ": %s %s:%d: %s\n", m.command, s_host, s_sb.port, ERR);
    else if (repeating) printf("[*] " ID ": %s x%d (%llu ms)\n", m.command, steps, (unsigned long long)(plg_mono_ms() - t0));
    else printf("[*] " ID ": %s (%llu ms)\n", m.command, (unsigned long long)(plg_mono_ms() - t0));
    plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : ERR);
}

/* Tells the Hub the bar's state (docs/API.md 13.4); it uses it for a device whose stateSource is
 * "plugin". The input is named as its command without "Input": HDMI1, Bluetooth. Never an empty
 * list: before the first command there is no device to report, so nothing is sent. */
static void report(int fd, int available, int vol, int mute) {
    char dev[2 * sizeof s_dev], input[32] = "null", st[320];
    int i;
    if (!s_dev[0]) return;
    plg_json_escape(s_dev, dev, sizeof dev);
    for (i = 0; sb_fixed[i][0]; i++)
        if (!strcmp(sb_fixed[i][1], "input") && !strcmp(sb_fixed[i][2], s_mode))
            snprintf(input, sizeof input, "\"%s\"", sb_fixed[i][0] + strlen("Input"));
    if (available)
        snprintf(st, sizeof st, "[{\"device\":\"%s\",\"available\":true,\"power\":\"%s\",\"input\":%s,"
                 "\"volume\":%d.%02d,\"muted\":%s}]", dev, s_power ? "on" : "off", input,
                 vol / 100, vol % 100, mute ? "true" : "false");
    else
        snprintf(st, sizeof st, "[{\"device\":\"%s\",\"available\":false,\"power\":\"unknown\"}]", dev);
    plg_state_send(fd, ID, s_session, ++s_seq, st);
}

/* The bar answers an input write that comes too soon after power on, and does not switch */
static void check_input(int fd) {
    char mode[sizeof s_mode];
    uint64_t now = plg_mono_ms();
    if (now > s_want_until) {
        printf("[-] " ID ": input %s: the bar did not switch, giving up\n", s_want);
        s_want[0] = 0;
        return;
    }
    s_want_at = now + SB_INPUT_MS;
    if (sb_get_text(&s_sb, SB_MODE, "mode", mode, sizeof mode)) {   /* the bar is gone: as idle() */
        printf("[-] " ID ": input %s: %s:%d: %s\n", s_want, s_host, s_sb.port, ERR);
        s_want[0] = 0;
        s_step = 0;
        sb_close(&s_sb);
        s_due = s_retry_at = plg_mono_ms() + SB_RETRY_MS;
        report(fd, 0, 0, 0);
        return;
    }
    if (strcmp(mode, s_want)) {
        printf("[*] " ID ": input is %s, sending %s again\n", mode, s_want);
        s_seen = 0;
        sb_set(&s_sb, "input", s_want);
    } else if (s_seen) {
        s_want[0] = 0;
    } else {
        s_seen = 1;
        s_want_at = now + SB_INPUT_SETTLE_MS;
    }
}

/* Between keys: one request at most, so the next press does not wait long */
static void idle(int fd) {
    uint64_t now = plg_mono_ms();
    int vol = 0, mute = 0, rc;
    if (!s_have) return;
    if (s_want[0]) {
        if (now >= s_want_at) check_input(fd);
        return;
    }
    if (now < s_retry_at || (!s_step && now < s_due)) return;
    if (s_step == 0) rc = (s_power = sb_get_bool(&s_sb, SB_SWITCH, "value")) < 0 ? -1 : 0;
    else if (s_step == 1) rc = sb_get_text(&s_sb, SB_MODE, "mode", s_mode, sizeof s_mode);
    else rc = sb_read_audio(&s_sb, &vol, &mute);
    if (!rc && ++s_step < 3) return;
    s_step = 0;
    now = plg_mono_ms();
    s_due = now + SB_IDLE_MS;
    if (rc) {
        printf("[-] " ID ": %s:%d: %s\n", s_host, s_sb.port, ERR);
        sb_close(&s_sb);
        s_due = s_retry_at = now + SB_RETRY_MS;
        report(fd, 0, 0, 0);
    } else {
        report(fd, 1, vol, mute);
    }
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    sb_init(&s_sb);
    s_sb.timeout_ms = SB_RPC_MS;
    s_session = (uint64_t)time(NULL) * 1000 + plg_mono_ms() % 1000;   /* higher at each start */
    while (plg_running) {
        int r = s_npend ? 1 : plg_recv(fd, buf, sizeof(buf), s_step ? 0 : s_want[0] ? 200 : 1000);
        if (s_npend) { memcpy(buf, s_pend, sizeof buf); s_npend = 0; }
        if (r < 0) break;
        if (r > 0) handle(fd, buf);
        else idle(fd);
    }
    sb_close(&s_sb);   /* close_notify: the bar keeps a peer entry until told */
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
