/* Samsung soundbar (HW-Q900T and other Tizen "NetworkAudio" bars) over the local OCF API:
 * CoAP over DTLS 1.2 with the bar's pre-shared key (ocf_dtls.h), the commands in soundbar.h.
 * One session is kept open; a read when it has been quiet for SB_IDLE_MS finds a dead session
 * before the next key press does, and reopens it.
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
#define SB_IDLE_MS 30000
#endif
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
    } else if (port < 1 || port > 65535) {
        *reason = "bad port";
    } else if (!plg_streq(m->host, s_host) || port != s_sb.port || il != s_sb.idlen || kl != s_sb.psklen
               || memcmp(id, s_sb.id, il) || memcmp(key, s_sb.psk, kl)) {
        if (plg_resolve_ipv4_text(m->host, ip) != 0) {
            *reason = "cannot resolve the host";
        } else {
            struct in_addr a;
            sb_close(&s_sb);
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

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    const char *reason = NULL;
    int rc, repeating;
    uint64_t t0;

    plg_parse(buf, &m);
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        if (m.id[0]) plg_reply(fd, &m, 0, "no host configured");
        return;
    }
    repeating = plg_streq(m.command, "VolumeUp") || plg_streq(m.command, "VolumeDown");
    if (m.is_release || (!repeating && !plg_once(&m))) return;
    if (configure(buf, &m, &reason)) {
        printf("[-] " ID ": %s\n", reason);
        plg_reply(fd, &m, 0, reason);
        return;
    }
    t0 = plg_mono_ms();
    rc = sb_command(&s_sb, m.command, m.value);
    if (rc == -2) {
        printf("[-] " ID ": unknown command '%s'\n", m.command);
        plg_reply(fd, &m, 0, "unknown command");
        return;
    }
    if (rc && !s_sb.c.up) s_retry_at = plg_mono_ms() + SB_RETRY_MS;   /* no session: idle() waits */
    if (rc) printf("[-] " ID ": %s %s:%d: %s\n", m.command, s_host, s_sb.port, ERR);
    else printf("[*] " ID ": %s (%llu ms)\n", m.command, (unsigned long long)(plg_mono_ms() - t0));
    plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : ERR);
}

/* Between keys: check a quiet session, or reopen a lost one, so the next press is quick */
static void idle(void) {
    uint64_t now = plg_mono_ms();
    int v, mute;
    if (!s_have || now < s_retry_at || (s_sb.c.up && now - s_sb.last < SB_IDLE_MS)) return;
    if (sb_read_audio(&s_sb, &v, &mute) == 0) return;
    printf("[-] " ID ": %s:%d: %s\n", s_host, s_sb.port, ERR);
    sb_close(&s_sb);
    s_retry_at = now + SB_RETRY_MS;
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    sb_init(&s_sb);
    s_sb.timeout_ms = SB_RPC_MS;
    while (plg_running) {
        int r = plg_recv(fd, buf, sizeof(buf), 1000);
        if (r < 0) break;
        if (r > 0) handle(fd, buf);
        else idle();
    }
    sb_close(&s_sb);   /* close_notify: the bar keeps a peer entry until told */
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
