/* Android ADB plugin: Android TV, Google TV, Fire TV and other Android devices over ADB on TCP
 * (port 5555), with the Hub's BearSSL for the RSA authentication. One connection is kept open;
 * each command is one "shell:" stream. A command the device has taken is never sent again. */
#include "plugin.h"
#include "wol.h"
#include "adb_proto.h"

#define ID "android-adb"
#define ADB_DEFAULT_PORT 5555
/* Connect, and the device's answer that it took a command */
#ifndef REPLY_MS
#define REPLY_MS 3500
#endif
/* A command that still runs after this is stopped: the plugin has other buttons to serve */
#ifndef RUN_MS
#define RUN_MS 10000
#endif
/* The user accepts the key on the screen */
#ifndef PAIR_MS
#define PAIR_MS 45000
#endif
/* Printed after the command with its exit status */
#define EXIT_MARK "HNG_EXIT="

static const char *data_dir;
static adb_key_t g_key;
static int g_key_ready;
static int g_fd = -1;
static char g_host[64];
static int g_port;
static uint32_t g_next_id = 1;
static const char *g_err = ""; /* why the last call failed */

static int fail(const char *why) {
    g_err = why;
    return -1;
}

static void adb_close_conn(void) {
    if (g_fd >= 0) close(g_fd);
    g_fd = -1;
}

static int adb_ensure_key(void) {
    if (g_key_ready) return 0;
    char path[256];
    snprintf(path, sizeof(path), "%s/adbkey", data_dir);
    if (adb_init_key(path, &g_key) != 0) return -1;
    g_key_ready = 1;
    return 0;
}

/* 1 when fd has data (or its end) before until_ms, 0 at the deadline or when the plugin stops */
static int adb_wait(int fd, uint64_t until_ms) {
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (now >= until_ms) return 0;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, (int)(until_ms - now));
        if (r > 0) return 1;
        if (r < 0 && errno != EINTR) return 0;
    }
    return 0;
}

/* The kept connection is of this device and not closed by it */
static int adb_conn_alive(const char *host, int port) {
    char c;
    if (g_fd < 0 || strcmp(g_host, host) != 0 || g_port != port) return 0;
    ssize_t n = recv(g_fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

/* The authentication on a new connection. The public key, which makes the device ask the user,
 * goes out only when pairing: a button press must not bring up the question. */
static int adb_handshake(int fd, int pairing) {
    const char banner[] = "host::";
    unsigned char buf[4096];
    adb_hdr_t h;
    int sent_sig = 0, sent_pub = 0;
    uint64_t until = plg_mono_ms() + REPLY_MS;
    if (adb_send_msg(fd, A_CNXN, ADB_VERSION, ADB_MAXDATA, banner, sizeof(banner)) != 0) return fail("no answer from the device");
    for (;;) {
        if (!adb_wait(fd, until)) return fail(sent_pub ? "not accepted on the device in time" : "no answer from the device");
        if (adb_recv_msg(fd, &h, buf, sizeof(buf)) != 0) return fail(sent_pub ? "refused on the device" : "no answer from the device");
        if (h.command == A_CNXN) return 0;
        if (h.command != A_AUTH || h.arg0 != ADB_AUTH_TOKEN) continue;
        if (!sent_sig) {
            unsigned char sig[ADB_RSA_BYTES];
            if (h.data_length != 20 || adb_sign_token(&g_key, buf, 20, sig) != 0 ||
                adb_send_msg(fd, A_AUTH, ADB_AUTH_SIGNATURE, 0, sig, sizeof(sig)) != 0) return fail("authentication failed");
            sent_sig = 1;
            until = plg_mono_ms() + REPLY_MS;
        } else if (!pairing) {
            return fail("not paired: pair with the device first");
        } else if (!sent_pub) {
            if (adb_send_msg(fd, A_AUTH, ADB_AUTH_RSAPUBLICKEY, 0, g_key.pubkey_b64,
                             (uint32_t)strlen(g_key.pubkey_b64) + 1) != 0) return fail("authentication failed");
            sent_pub = 1;
            until = plg_mono_ms() + PAIR_MS;
        } else {
            return fail("refused on the device");
        }
    }
}

static int adb_connect(const char *host, int port, int pairing) {
    if (!pairing && adb_conn_alive(host, port)) return 0;
    adb_close_conn();
    if (adb_ensure_key() != 0) return fail("no ADB key: could not be made or saved");
    int fd = plg_tcp_connect(host, port, REPLY_MS);
    if (fd < 0) return fail("no connection to the device");
    if (adb_handshake(fd, pairing) != 0) {
        close(fd);
        return -1;
    }
    /* A device that went away without closing: the kernel finds out, and the next command
     * opens a new connection instead of waiting on this one */
    int on = 1, idle = 15, intvl = 5, cnt = 2;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    g_fd = fd;
    snprintf(g_host, sizeof(g_host), "%s", host);
    g_port = port;
    wol_learn(data_dir, host);
    return 0;
}

/* Runs one service and waits for its end. tail: the last bytes of its output. 0 when the device
 * took it and it ended. The service goes out once, whatever happens after. */
static int adb_run(const char *host, int port, const char *service, char *tail, size_t tail_sz) {
    size_t used = 0;
    tail[0] = '\0';
    if (adb_connect(host, port, 0) != 0) return -1;
    uint32_t id = g_next_id++, remote = 0;
    if (!g_next_id) g_next_id = 1;
    int taken = 0;
    unsigned char buf[ADB_MAXDATA];
    adb_hdr_t h;
    uint64_t until = plg_mono_ms() + REPLY_MS;
    if (adb_send_msg(g_fd, A_OPEN, id, 0, service, (uint32_t)strlen(service) + 1) != 0) {
        adb_close_conn();
        return fail("connection lost");
    }
    for (;;) {
        if (!adb_wait(g_fd, until)) {
            adb_close_conn(); /* also ends the command on the device */
            return fail(taken ? "still running: stopped" : "no answer from the device");
        }
        if (adb_recv_msg(g_fd, &h, buf, sizeof(buf)) != 0) {
            adb_close_conn();
            return fail("connection lost");
        }
        if (h.arg1 != id) continue; /* the end of an earlier stream */
        if (h.command == A_OKAY && !taken) {
            taken = 1;
            remote = h.arg0;
            until = plg_mono_ms() + RUN_MS;
        } else if (h.command == A_WRTE) {
            size_t n = h.data_length, cap = tail_sz - 1;
            const unsigned char *d = buf;
            if (n > cap) {
                d += n - cap;
                n = cap;
            }
            if (used + n > cap) {
                size_t drop = used + n - cap;
                memmove(tail, tail + drop, used - drop);
                used -= drop;
            }
            memcpy(tail + used, d, n);
            used += n;
            tail[used] = '\0';
            if (adb_send_msg(g_fd, A_OKAY, id, remote, NULL, 0) != 0) {
                adb_close_conn();
                return fail("connection lost");
            }
        } else if (h.command == A_CLSE) {
            if (!taken) return fail("refused by the device");
            adb_send_msg(g_fd, A_CLSE, id, remote, NULL, 0);
            return 0;
        }
    }
}

/* The exit status printed after EXIT_MARK, 0 when there is none */
static int adb_exit_status(const char *tail) {
    const char *p = NULL;
    for (const char *q = tail; (q = strstr(q, EXIT_MARK)) != NULL; q += sizeof(EXIT_MARK) - 1) p = q;
    return p ? atoi(p + sizeof(EXIT_MARK) - 1) : 0;
}

/* The plain shell service gives no exit status: the shell prints it. On a line of its own, so a
 * command that ends in "&" stays valid. */
static int adb_shell(const char *host, int port, const char *cmd) {
    char svc[3000], tail[64];
    int n = snprintf(svc, sizeof(svc), "shell:%s\necho " EXIT_MARK "$?", cmd);
    if (n < 0 || (size_t)n >= sizeof(svc)) return fail("command too long");
    if (adb_run(host, port, svc, tail, sizeof(tail)) != 0) return -1;
    return adb_exit_status(tail) == 0 ? 0 : fail("the command failed on the device");
}

/* src in single quotes. With spaces_pct a space becomes %s, which "input text" types as a space
 * on every Android version. -1 when it does not fit. */
static int adb_shell_quote(const char *src, char *dst, size_t sz, int spaces_pct) {
    size_t o = 0;
    if (sz < 3) return -1;
    dst[o++] = '\'';
    for (const char *p = src; *p; p++) {
        if (o + 6 > sz) return -1;
        if (*p == '\'') {
            memcpy(dst + o, "'\\''", 4);
            o += 4;
        } else if (*p == ' ' && spaces_pct) {
            dst[o++] = '%';
            dst[o++] = 's';
        } else {
            dst[o++] = *p;
        }
    }
    dst[o++] = '\'';
    dst[o] = '\0';
    return 0;
}

/* repeat: a held button sends the key again */
static const struct { const char *name; int code, repeat; } keymap[] = {
    {"Home", 3, 0},          {"Back", 4, 0},           {"Menu", 82, 0},
    {"Select", 23, 0},       {"Enter", 23, 0},         {"OK", 23, 0},
    {"Up", 19, 1},           {"DirectionUp", 19, 1},
    {"Down", 20, 1},         {"DirectionDown", 20, 1},
    {"Left", 21, 1},         {"DirectionLeft", 21, 1},
    {"Right", 22, 1},        {"DirectionRight", 22, 1},
    {"VolumeUp", 24, 1},     {"VolumeDown", 25, 1},    {"Mute", 164, 0},
    {"Play", 126, 0},        {"Pause", 127, 0},        {"PlayPause", 85, 0},
    {"Stop", 86, 0},         {"Rewind", 89, 1},        {"FastForward", 90, 1},
    {"Next", 87, 0},         {"Previous", 88, 0},
    {"PowerToggle", 26, 0},  {"Wake", 224, 0},
    {"PowerOff", 223, 0},    {"Sleep", 223, 0},
};

static int adb_map_keycode(const char *cmd, int *repeat) {
    *repeat = 0;
    for (size_t i = 0; i < sizeof(keymap) / sizeof(keymap[0]); i++) {
        if (plg_streq(cmd, keymap[i].name)) {
            *repeat = keymap[i].repeat;
            return keymap[i].code;
        }
    }
    return cmd[0] >= '0' && cmd[0] <= '9' && !cmd[1] ? 7 + (cmd[0] - '0') : -1;
}

#ifndef ADB_NO_MAIN
static void adb_pair(const plg_msg_t *m, int port) {
    /* The Hub shows this while it polls for "done" or "error" */
    plg_status(ID, 1, "start_pair", "confirm_on_device",
               "Choose Always allow from this computer on the device", "");
    int ok = adb_connect(m->host, port, 1) == 0;
    char msg[160];
    snprintf(msg, sizeof(msg), "Pairing failed: %s", g_err);
    plg_status(ID, ok, "start_pair", ok ? "done" : "error", ok ? "Paired with the device" : msg, "");
}

static int adb_launch(const plg_msg_t *m, int port, const char *arg) {
    char quoted[2100], sh[2300];
    if (!arg[0] || adb_shell_quote(arg, quoted, sizeof(quoted), 0) != 0) return fail("bad app name");
    if (strstr(arg, "://")) snprintf(sh, sizeof(sh), "am start -a android.intent.action.VIEW -d %s", quoted);
    /* TV apps often have only the leanback launcher entry */
    else snprintf(sh, sizeof(sh), "monkey -p %s -c android.intent.category.LEANBACK_LAUNCHER"
                                  " -c android.intent.category.LAUNCHER 1", quoted);
    return adb_shell(m->host, port, sh);
}

static int adb_key(const plg_msg_t *m, int port, int code, int longpress) {
    char sh[64];
    snprintf(sh, sizeof(sh), "input keyevent %s%d", longpress ? "--longpress " : "", code);
    return adb_shell(m->host, port, sh);
}

static int adb_command(const plg_msg_t *m, int port, const char *mac) {
    const char *c = m->command;
    int repeat, code;
    if (plg_streq(c, "WakeOnLan")) return wol_wake(data_dir, m->host, mac, NULL, 0) == 0 ? 0 : fail("no MAC address known");
    if (plg_streq(c, "PowerOn")) {
        if (adb_key(m, port, 224, 0) == 0) return 0;
        /* on the network, but it did not take the key: a magic packet would not help */
        if (g_fd >= 0 || plg_prefix(g_err, "not paired")) return -1;
        return wol_wake(data_dir, m->host, mac, NULL, 0) == 0 ? 0 : fail("no answer from the device, and no MAC address for Wake-on-LAN");
    }
    if (plg_streq(c, "Reboot")) {
        char tail[64];
        int rc = adb_run(m->host, port, "reboot:", tail, sizeof(tail));
        /* the device goes down with the connection: that is the reboot, not a failure */
        if (rc != 0 && g_fd < 0 && plg_streq(g_err, "connection lost")) rc = 0;
        adb_close_conn();
        return rc;
    }
    if ((code = adb_map_keycode(c, &repeat)) >= 0) return adb_key(m, port, code, 0);
    if (plg_prefix(c, "longpress:")) {
        if ((code = adb_map_keycode(c + 10, &repeat)) < 0) return fail("unknown key");
        return adb_key(m, port, code, 1);
    }
    if (plg_prefix(c, "text:")) {
        char quoted[2100], sh[2200];
        if (!c[5] || adb_shell_quote(c + 5, quoted, sizeof(quoted), 1) != 0) return fail("bad text");
        snprintf(sh, sizeof(sh), "input text %s", quoted);
        return adb_shell(m->host, port, sh);
    }
    if (plg_prefix(c, "app:") || plg_prefix(c, "launch:")) return adb_launch(m, port, strchr(c, ':') + 1);
    if (plg_prefix(c, "shell:")) return adb_shell(m->host, port, c + 6);
    return fail("unknown command");
}

static void handle(int sock, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    int pairing = plg_streq(m.action, "start_pair");
    if (!plg_host_name_ok(m.host)) {
        if (pairing) plg_status(ID, 0, "start_pair", "error", "Enter the device's address (IPv4 or a host name the Hub can resolve)", "");
        else if (plg_once(&m)) plg_reply(sock, &m, 0, "no valid host configured");
        return;
    }
    int port = (int)plg_json_int(buf, "port", ADB_DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = ADB_DEFAULT_PORT;
    if (pairing) {
        adb_pair(&m, port);
        return;
    }
    int repeat;
    if (m.is_release || m.stale) return;
    if (m.is_repeat && (adb_map_keycode(m.command, &repeat) < 0 || !repeat)) return;
    char mac[32];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    int ok = adb_command(&m, port, mac) == 0;
    /* text and shell commands may hold a secret: only their kind goes to the log */
    if (!ok) printf("[-] " ID ": %.*s: %s\n", (int)strcspn(m.command, ":"), m.command, g_err);
    plg_reply(sock, &m, ok, ok ? NULL : g_err);
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int sock = plg_open(argc, argv, ID, path, sizeof(path));
    if (sock < 0) return 1;
    data_dir = plg_data_dir(ID);
    /* Slow on the Hub's CPU: made at the first start, not while a pairing waits */
    adb_ensure_key();
    while (plg_running) {
        int r = plg_recv(sock, buf, sizeof(buf), 500);
        if (r < 0) break;
        if (r > 0) handle(sock, buf);
    }
    adb_close_conn();
    close(sock);
    unlink(path);
    return 0;
}
#endif
