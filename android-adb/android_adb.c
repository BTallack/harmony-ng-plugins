/* Android ADB over TCP plugin for Harmony-NG.
 * Controls Android TV, Google TV, Fire TV, and other Android devices over ADB (TCP port 5555)
 * using BearSSL 2048-bit RSA authentication.
 */
#include "plugin.h"
#include "wol.h"
#include "adb_proto.h"

#ifndef ADB_DEFAULT_PORT
#define ADB_DEFAULT_PORT 5555
#endif

#define ADB_CONNECT_MS 3500
#define ADB_PAIR_MS    45000

static void adb_reply(const char *raw_buf, int ok, const char *reason) {
    const char *hub_sock = getenv("HARMONY_HUB_SOCKET");
    if (!hub_sock || !hub_sock[0] || !raw_buf) return;
    char id[32];
    plg_json_str(raw_buf, "id", id, sizeof(id));
    if (!id[0]) return;
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    if (strlen(hub_sock) < sizeof(sun.sun_path)) {
        snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", hub_sock);
        char id_esc[64], rsn_esc[256], buf[384];
        plg_json_escape(id, id_esc, sizeof(id_esc));
        plg_json_escape(reason ? reason : "", rsn_esc, sizeof(rsn_esc));
        if (rsn_esc[0]) {
            snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s,\"reason\":\"%s\"}",
                     id_esc, ok ? "true" : "false", rsn_esc);
        } else {
            snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s}", id_esc, ok ? "true" : "false");
        }
        sendto(fd, buf, strlen(buf), MSG_DONTWAIT, (struct sockaddr *)&sun, sizeof(sun));
    }
    close(fd);
}

static const char *adb_data_dir(void) {
#ifdef ADB_DATA_DIR
    mkdir(ADB_DATA_DIR, 0700);
    return ADB_DATA_DIR;
#else
    return plg_data_dir("android-adb");
#endif
}

static adb_key_t g_key;
static int g_key_ready = 0;

static int g_fd = -1;
static char g_host[64] = "";
static int g_port = 0;
static uint32_t g_next_id = 1;

static void adb_close_conn(void) {
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
    g_host[0] = '\0';
    g_port = 0;
}

static int adb_ensure_key(void) {
    if (g_key_ready) return 0;
    char path[256];
    snprintf(path, sizeof(path), "%s/adbkey", adb_data_dir());
    if (adb_init_key(path, &g_key) != 0) return -1;
    g_key_ready = 1;
    return 0;
}

static int adb_connect(const char *host, int port, int timeout_ms) {
    if (g_fd >= 0 && strcmp(g_host, host) == 0 && g_port == port) return 0;
    adb_close_conn();
    if (adb_ensure_key() != 0) return -1;

    int fd = plg_tcp_connect(host, port, timeout_ms);
    if (fd < 0) return -1;

    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    const char banner[] = "host::";
    if (adb_send_msg(fd, A_CNXN, ADB_VERSION, ADB_MAXDATA, banner, sizeof(banner)) != 0) {
        close(fd);
        return -1;
    }

    int sent_sig = 0;
    int sent_pub = 0;
    unsigned char buf[4096];
    adb_hdr_t h;

    for (;;) {
        if (adb_recv_msg(fd, &h, buf, sizeof(buf)) != 0) {
            close(fd);
            return -1;
        }
        if (h.command == A_CNXN) {
            g_fd = fd;
            snprintf(g_host, sizeof(g_host), "%s", host);
            g_port = port;
            wol_learn(adb_data_dir(), host);
            return 0;
        }
        if (h.command == A_AUTH && h.arg0 == ADB_AUTH_TOKEN) {
            if (!sent_sig && h.data_length == 20) {
                unsigned char sig[ADB_RSA_BYTES];
                if (adb_sign_token(&g_key, buf, h.data_length, sig) != 0 ||
                    adb_send_msg(fd, A_AUTH, ADB_AUTH_SIGNATURE, 0, sig, sizeof(sig)) != 0) {
                    close(fd);
                    return -1;
                }
                sent_sig = 1;
            } else if (!sent_pub) {
                uint32_t plen = (uint32_t)strlen(g_key.pubkey_b64) + 1;
                if (adb_send_msg(fd, A_AUTH, ADB_AUTH_RSAPUBLICKEY, 0, g_key.pubkey_b64, plen) != 0) {
                    close(fd);
                    return -1;
                }
                sent_pub = 1;
            } else {
                close(fd);
                return -1;
            }
        }
    }
}

static int adb_run_service(const char *host, int port, const char *service) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (adb_connect(host, port, ADB_CONNECT_MS) != 0) return -1;
        uint32_t local_id = g_next_id++;
        if (!g_next_id) g_next_id = 1;

        if (adb_send_msg(g_fd, A_OPEN, local_id, 0, service, (uint32_t)strlen(service) + 1) != 0) {
            adb_close_conn();
            continue;
        }

        uint32_t remote_id = 0;
        unsigned char buf[8192];
        adb_hdr_t h;
        int ok = 0;

        for (;;) {
            if (adb_recv_msg(g_fd, &h, buf, sizeof(buf)) != 0) {
                adb_close_conn();
                ok = -1;
                break;
            }
            if (h.arg1 != local_id) continue;
            if (h.command == A_OKAY) {
                remote_id = h.arg0;
                ok = 1;
            } else if (h.command == A_WRTE) {
                if (remote_id == 0) remote_id = h.arg0;
                adb_send_msg(g_fd, A_OKAY, local_id, remote_id, NULL, 0);
            } else if (h.command == A_CLSE) {
                if (remote_id != 0) {
                    adb_send_msg(g_fd, A_CLSE, local_id, remote_id, NULL, 0);
                }
                if (ok == 0) ok = 1;
                break;
            }
        }
        if (ok > 0) return 0;
    }
    return -1;
}

static int adb_shell(const char *host, int port, const char *cmd) {
    char svc[1024];
    snprintf(svc, sizeof(svc), "shell:%s", cmd);
    return adb_run_service(host, port, svc);
}

static void adb_shell_quote(const char *src, char *dst, size_t dst_sz) {
    size_t o = 0;
    if (o + 2 < dst_sz) dst[o++] = '\'';
    for (const char *p = src; *p && o + 5 < dst_sz; p++) {
        if (*p == '\'') {
            memcpy(dst + o, "'\\''", 4);
            o += 4;
        } else {
            dst[o++] = *p;
        }
    }
    if (o + 2 <= dst_sz) dst[o++] = '\'';
    dst[o] = '\0';
}

static int adb_map_keycode(const char *cmd) {
    struct { const char *name; int code; } map[] = {
        { "Home", 3 },
        { "Back", 4 },
        { "Select", 23 },
        { "Enter", 23 },
        { "OK", 23 },
        { "Up", 19 },
        { "DirectionUp", 19 },
        { "Down", 20 },
        { "DirectionDown", 20 },
        { "Left", 21 },
        { "DirectionLeft", 21 },
        { "Right", 22 },
        { "DirectionRight", 22 },
        { "Menu", 82 },
        { "VolumeUp", 24 },
        { "VolumeDown", 25 },
        { "Mute", 164 },
        { "Play", 126 },
        { "Pause", 127 },
        { "PlayPause", 85 },
        { "Stop", 86 },
        { "Rewind", 89 },
        { "FastForward", 90 },
        { "Next", 87 },
        { "Previous", 88 },
        { "PowerToggle", 26 },
        { "Wake", 224 },
        { "PowerOff", 223 },
        { "Sleep", 223 },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (plg_streq(cmd, map[i].name)) return map[i].code;
    }
    if (cmd[0] >= '0' && cmd[0] <= '9' && cmd[1] == '\0') {
        return 7 + (cmd[0] - '0');
    }
    return -1;
}

#ifndef ADB_NO_MAIN
static void adb_handle_pair(int sock, const plg_msg_t *m, const char *buf) {
    if (!m->host[0]) {
        plg_status("android-adb", 0, m->action, "error", "No device host configured", NULL);
        adb_reply(buf, 0, "missing host");
        return;
    }
    int port = (int)plg_json_int(buf, "port", ADB_DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = ADB_DEFAULT_PORT;

    adb_close_conn();
    plg_status("android-adb", 1, m->action, "waiting",
               "Waiting for 'Allow USB debugging?' confirmation on device", NULL);
    if (adb_connect(m->host, port, ADB_PAIR_MS) == 0) {
        plg_status("android-adb", 1, m->action, "paired", "ADB pairing succeeded", NULL);
        adb_reply(buf, 1, NULL);
    } else {
        plg_status("android-adb", 0, m->action, "error", "ADB pairing failed or timed out", NULL);
        adb_reply(buf, 0, "pair failed");
    }
}

static void adb_handle_cmd(int sock, const plg_msg_t *m, const char *buf) {
    if (m->stale) return;
    if (!m->host[0]) {
        adb_reply(buf, 0, "missing host");
        return;
    }
    int port = (int)plg_json_int(buf, "port", ADB_DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = ADB_DEFAULT_PORT;
    char mac[32];
    plg_json_str(buf, "mac", mac, sizeof(mac));

    if (plg_streq(m->command, "Disconnect")) {
        if (plg_once(m)) {
            adb_close_conn();
            adb_reply(buf, 1, NULL);
        }
        return;
    }
    if (plg_streq(m->command, "Connect")) {
        if (!plg_once(m)) return;
        int ok = adb_connect(m->host, port, ADB_CONNECT_MS) == 0;
        adb_reply(buf, ok, ok ? NULL : "connect failed");
        return;
    }
    if (plg_streq(m->command, "WakeOnLan")) {
        if (!plg_once(m)) return;
        int ok = wol_wake(adb_data_dir(), m->host, mac, NULL, 0) == 0;
        adb_reply(buf, ok, ok ? NULL : "no mac");
        return;
    }
    if (plg_streq(m->command, "PowerOn")) {
        if (!plg_once(m)) return;
        if (adb_shell(m->host, port, "input keyevent 224") == 0) {
            adb_reply(buf, 1, NULL);
        } else {
            int ok = wol_wake(adb_data_dir(), m->host, mac, NULL, 0) == 0;
            adb_reply(buf, ok, ok ? NULL : "power on failed");
        }
        return;
    }
    if (plg_streq(m->command, "Reboot")) {
        if (!plg_once(m)) return;
        int ok = adb_run_service(m->host, port, "reboot:") == 0;
        adb_close_conn();
        adb_reply(buf, ok, ok ? NULL : "reboot failed");
        return;
    }

    int kc = adb_map_keycode(m->command);
    if (kc >= 0) {
        if (m->is_release) return;
        char sh[64];
        snprintf(sh, sizeof(sh), "input keyevent %s%d", m->is_press ? "--longpress " : "", kc);
        int ok = adb_shell(m->host, port, sh) == 0;
        adb_reply(buf, ok, ok ? NULL : "keyevent failed");
        return;
    }

    if (!plg_once(m)) return;

    if (plg_prefix(m->command, "text:")) {
        char quoted[768], sh[900];
        adb_shell_quote(m->command + 5, quoted, sizeof(quoted));
        snprintf(sh, sizeof(sh), "input text %s", quoted);
        int ok = adb_shell(m->host, port, sh) == 0;
        adb_reply(buf, ok, ok ? NULL : "text failed");
        return;
    }

    if (plg_prefix(m->command, "app:") || plg_prefix(m->command, "launch:")) {
        const char *arg = strchr(m->command, ':') + 1;
        char quoted[768], sh[960];
        adb_shell_quote(arg, quoted, sizeof(quoted));
        if (strstr(arg, "://")) {
            snprintf(sh, sizeof(sh), "am start -a android.intent.action.VIEW -d %s", quoted);
        } else {
            snprintf(sh, sizeof(sh), "monkey -p %s -c android.intent.category.LAUNCHER 1", quoted);
        }
        int ok = adb_shell(m->host, port, sh) == 0;
        adb_reply(buf, ok, ok ? NULL : "app launch failed");
        return;
    }

    if (plg_prefix(m->command, "shell:")) {
        int ok = adb_shell(m->host, port, m->command + 6) == 0;
        adb_reply(buf, ok, ok ? NULL : "shell failed");
        return;
    }

    adb_reply(buf, 0, "unknown command");
}

int main(int argc, char **argv) {
    char sock_path[128];
    int sock = plg_open(argc, argv, "android-adb", sock_path, sizeof(sock_path));
    if (sock < 0) return 1;

    char buf[2048];
    while (plg_running) {
        int r = plg_recv(sock, buf, sizeof(buf), 500);
        if (r < 0) break;
        if (r == 0) continue;

        plg_msg_t m;
        plg_parse(buf, &m);
        if (strcmp(m.action, "start_pair") == 0 || strcmp(m.action, "finish_pair") == 0) {
            adb_handle_pair(sock, &m, buf);
        } else {
            adb_handle_cmd(sock, &m, buf);
        }
    }

    adb_close_conn();
    close(sock);
    unlink(sock_path);
    return 0;
}
#endif
