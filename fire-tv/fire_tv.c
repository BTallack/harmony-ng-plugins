/* Amazon Fire TV Remote plugin for Harmony-NG.
 * Controls Fire TV OS devices over local network via DIAL (port 8009) and
 * WhisperPlay/Lightning HTTPS REST API (port 8080, BearSSL TLS).
 */
#include "plugin.h"
#include "tls.h"
#include "wol.h"

#ifndef FTV_DIAL_PORT
#define FTV_DIAL_PORT 8009
#endif

#ifndef FTV_API_PORT
#define FTV_API_PORT 8080
#endif

#define FTV_API_KEY "0987654321"
#define FTV_TIMEOUT_MS 3500

static void ftv_reply(const char *raw_buf, int ok, const char *reason) {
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

static const char *ftv_data_dir(void) {
#ifdef FTV_DATA_DIR
    mkdir(FTV_DATA_DIR, 0700);
    return FTV_DATA_DIR;
#else
    return plg_data_dir("fire-tv");
#endif
}

static void ftv_state_path(char *out, size_t sz) {
    snprintf(out, sz, "%s/state.txt", ftv_data_dir());
}

static void ftv_pin_path(const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/pin-%s", ftv_data_dir(), host);
}

static int ftv_load_token(const char *host, char *tok, size_t tok_sz) {
    tok[0] = '\0';
    if (!host || !host[0]) return -1;
    char path[256];
    ftv_state_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[512];
    size_t hlen = strlen(host);
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (strncmp(line, host, hlen) == 0 && line[hlen] == '=') {
            snprintf(tok, tok_sz, "%s", line + hlen + 1);
            fclose(f);
            return tok[0] ? 0 : -1;
        }
    }
    fclose(f);
    return -1;
}

static int ftv_save_token(const char *host, const char *tok) {
    if (!host || !host[0] || !tok || !tok[0]) return -1;
    char path[256];
    ftv_state_path(path, sizeof(path));
    char buf[4096];
    size_t off = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        char line[512];
        size_t hlen = strlen(host);
        while (fgets(line, sizeof(line), f)) {
            size_t n = strlen(line);
            while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
            if (!line[0]) continue;
            if (strncmp(line, host, hlen) == 0 && line[hlen] == '=') continue;
            if (off + strlen(line) + 2 < sizeof(buf)) {
                off += (size_t)snprintf(buf + off, sizeof(buf) - off, "%s\n", line);
            }
        }
        fclose(f);
    }
    if (off + strlen(host) + strlen(tok) + 3 < sizeof(buf)) {
        snprintf(buf + off, sizeof(buf) - off, "%s=%s\n", host, tok);
    }
    return plg_write_file(path, buf, 0600);
}

static int ftv_dial_wake(const char *host) {
    char resp[512];
    int code = plg_http(host, FTV_DIAL_PORT, "POST", "/apps/FireTVRemote", "", NULL, resp, sizeof(resp), 2000);
    if (code > 0) wol_learn(ftv_data_dir(), host);
    return (code >= 200 && code < 400) ? 0 : -1;
}

static int ftv_https(const char *host, const char *method, const char *path,
                     const char *token, const char *body, char *resp, size_t resp_sz,
                     int reset_pin) {
    if (resp && resp_sz) resp[0] = '\0';
    int fd = plg_tcp_connect(host, FTV_API_PORT, FTV_TIMEOUT_MS);
    if (fd < 0) return -1;

    char pin_path[256];
    ftv_pin_path(host, pin_path, sizeof(pin_path));
    if (reset_pin) unlink(pin_path);

    tls_conn_t t;
    if (tls_open(&t, fd, pin_path) != 0) return -1;

    char req[1536];
    int n;
    if (body && body[0]) {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s:%d\r\n"
                     "User-Agent: Harmony-NG\r\n"
                     "X-Api-Key: %s\r\n"
                     "%s%s%s"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %u\r\n"
                     "Connection: close\r\n\r\n%s",
                     method, path, host, FTV_API_PORT, FTV_API_KEY,
                     token && token[0] ? "X-Client-Token: " : "",
                     token && token[0] ? token : "",
                     token && token[0] ? "\r\n" : "",
                     (unsigned)strlen(body), body);
    } else {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s:%d\r\n"
                     "User-Agent: Harmony-NG\r\n"
                     "X-Api-Key: %s\r\n"
                     "%s%s%s"
                     "Content-Length: 0\r\n"
                     "Connection: close\r\n\r\n",
                     method, path, host, FTV_API_PORT, FTV_API_KEY,
                     token && token[0] ? "X-Client-Token: " : "",
                     token && token[0] ? token : "",
                     token && token[0] ? "\r\n" : "");
    }
    if (n <= 0 || (size_t)n >= sizeof(req) || tls_write(&t, req, (size_t)n) != 0) {
        tls_close(&t);
        return -1;
    }

    char raw[4096];
    size_t got = 0;
    while (got + 1 < sizeof(raw)) {
        int r = br_sslio_read(&t.ioc, raw + got, sizeof(raw) - 1 - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    tls_close(&t);
    raw[got] = '\0';

    if (strncmp(raw, "HTTP/", 5) != 0) return -1;
    const char *sp = strchr(raw, ' ');
    int code = sp ? atoi(sp + 1) : -1;
    const char *b = strstr(raw, "\r\n\r\n");
    if (resp && resp_sz && b) snprintf(resp, resp_sz, "%s", b + 4);
    if (code > 0) wol_learn(ftv_data_dir(), host);
    return code;
}

static const char *ftv_resolve_app(const char *name) {
    if (plg_streq(name, "netflix")) return "com.netflix.ninja";
    if (plg_streq(name, "prime") || plg_streq(name, "primevideo")) return "com.amazon.avod";
    if (plg_streq(name, "youtube")) return "com.amazon.firetv.youtube";
    if (plg_streq(name, "disney") || plg_streq(name, "disneyplus")) return "com.disney.disneyplus";
    if (plg_streq(name, "plex")) return "com.plexapp.android";
    if (plg_streq(name, "kodi")) return "org.xbmc.kodi";
    if (plg_streq(name, "spotify")) return "com.spotify.tv.android";
    if (plg_streq(name, "twitch")) return "tv.twitch.android.app";
    if (plg_streq(name, "hulu")) return "com.hulu.plus";
    if (plg_streq(name, "max")) return "com.wbd.stream";
    return name;
}

static int ftv_map_key_path(const char *cmd, char *path, size_t path_sz) {
    struct { const char *name; const char *ep; } map[] = {
        { "Home", "/v1/FireTV?action=home" },
        { "Back", "/v1/FireTV?action=back" },
        { "Select", "/v1/FireTV?action=select" },
        { "Enter", "/v1/FireTV?action=select" },
        { "OK", "/v1/FireTV?action=select" },
        { "Up", "/v1/FireTV?action=dpad_up" },
        { "DirectionUp", "/v1/FireTV?action=dpad_up" },
        { "Down", "/v1/FireTV?action=dpad_down" },
        { "DirectionDown", "/v1/FireTV?action=dpad_down" },
        { "Left", "/v1/FireTV?action=dpad_left" },
        { "DirectionLeft", "/v1/FireTV?action=dpad_left" },
        { "Right", "/v1/FireTV?action=dpad_right" },
        { "DirectionRight", "/v1/FireTV?action=dpad_right" },
        { "Menu", "/v1/FireTV?action=menu" },
        { "PowerOff", "/v1/FireTV?action=sleep" },
        { "Sleep", "/v1/FireTV?action=sleep" },
        { "Wake", "/v1/FireTV?action=wake" },
        { "PowerToggle", "/v1/FireTV?action=sleep" },
        { "VolumeUp", "/v1/FireTV?action=volume_up" },
        { "VolumeDown", "/v1/FireTV?action=volume_down" },
        { "Mute", "/v1/FireTV?action=mute" },
        { "Play", "/v1/media?action=play" },
        { "Pause", "/v1/media?action=pause" },
        { "PlayPause", "/v1/media?action=play" },
        { "Stop", "/v1/media?action=stop" },
        { "Rewind", "/v1/media?action=rewind" },
        { "FastForward", "/v1/media?action=fast_forward" },
        { "Next", "/v1/media?action=next" },
        { "Previous", "/v1/media?action=previous" },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (plg_streq(cmd, map[i].name)) {
            snprintf(path, path_sz, "%s", map[i].ep);
            return 0;
        }
    }
    return -1;
}

static int ftv_send_with_wake(const char *host, const char *method, const char *path,
                              const char *token, const char *body, char *resp, size_t resp_sz) {
    int code = ftv_https(host, method, path, token, body, resp, resp_sz, 0);
    if (code < 0) {
        if (ftv_dial_wake(host) == 0) {
            usleep(300000);
            code = ftv_https(host, method, path, token, body, resp, resp_sz, 0);
        }
    }
    return code;
}

#ifndef FTV_NO_MAIN
static void ftv_handle_pair(int sock, const plg_msg_t *m, const char *buf) {
    if (!m->host[0]) {
        plg_status("fire-tv", 0, m->action, "error", "No Fire TV host configured", NULL);
        ftv_reply(buf, 0, "missing host");
        return;
    }
    char resp[1024];
    if (strcmp(m->action, "start_pair") == 0) {
        ftv_dial_wake(m->host);
        int code = ftv_https(m->host, "POST", "/v1/FireTV/pin/display", NULL,
                             "{\"friendlyName\":\"Harmony-NG\"}", resp, sizeof(resp), 1);
        if (code >= 200 && code < 300) {
            plg_status("fire-tv", 1, "start_pair", "pin_displayed",
                       "Enter the 4-digit PIN shown on your Fire TV", NULL);
            ftv_reply(buf, 1, NULL);
        } else {
            plg_status("fire-tv", 0, "start_pair", "error",
                       "Failed to request PIN from Fire TV", NULL);
            ftv_reply(buf, 0, "pin display failed");
        }
    } else if (strcmp(m->action, "finish_pair") == 0) {
        char pin[32];
        plg_json_str(buf, "pin", pin, sizeof(pin));
        if (!pin[0]) plg_json_str(buf, "code", pin, sizeof(pin));
        if (!pin[0]) {
            plg_status("fire-tv", 0, "finish_pair", "error", "PIN is required", NULL);
            ftv_reply(buf, 0, "missing pin");
            return;
        }
        char body[96];
        snprintf(body, sizeof(body), "{\"pin\":\"%s\"}", pin);
        int code = ftv_https(m->host, "POST", "/v1/FireTV/pin/verify", NULL,
                             body, resp, sizeof(resp), 0);
        char tok[128];
        plg_json_str(resp, "description", tok, sizeof(tok));
        if (code >= 200 && code < 300 && tok[0]) {
            ftv_save_token(m->host, tok);
            plg_status("fire-tv", 1, "finish_pair", "paired",
                       "Paired with Fire TV", NULL);
            ftv_reply(buf, 1, NULL);
        } else {
            plg_status("fire-tv", 0, "finish_pair", "error",
                       "PIN verification failed", NULL);
            ftv_reply(buf, 0, "pin verify failed");
        }
    }
}

static void ftv_handle_cmd(int sock, const plg_msg_t *m, const char *buf) {
    if (m->stale) return;
    if (!m->host[0]) {
        ftv_reply(buf, 0, "missing host");
        return;
    }

    char mac[32];
    plg_json_str(buf, "mac", mac, sizeof(mac));

    if (plg_streq(m->command, "Disconnect")) {
        if (plg_once(m)) ftv_reply(buf, 1, NULL);
        return;
    }
    if (plg_streq(m->command, "Connect")) {
        if (!plg_once(m)) return;
        int ok = ftv_dial_wake(m->host) == 0;
        ftv_reply(buf, ok, ok ? NULL : "unreachable");
        return;
    }
    if (plg_streq(m->command, "WakeOnLan")) {
        if (!plg_once(m)) return;
        int ok = wol_wake(ftv_data_dir(), m->host, mac, NULL, 0) == 0;
        ftv_reply(buf, ok, ok ? NULL : "no mac");
        return;
    }

    char tok[128];
    ftv_load_token(m->host, tok, sizeof(tok));
    char resp[512];

    if (plg_streq(m->command, "PowerOn")) {
        if (!plg_once(m)) return;
        int code = ftv_send_with_wake(m->host, "POST", "/v1/FireTV?action=wake", tok, NULL, resp, sizeof(resp));
        if (code >= 200 && code < 300) {
            ftv_reply(buf, 1, NULL);
        } else {
            int ok = wol_wake(ftv_data_dir(), m->host, mac, NULL, 0) == 0;
            ftv_reply(buf, ok, ok ? NULL : "power on failed");
        }
        return;
    }

    /* Navigation / media keys support tap, press, and repeat */
    char path[256];
    if (ftv_map_key_path(m->command, path, sizeof(path)) == 0) {
        if (m->is_release) return;
        int code = ftv_send_with_wake(m->host, "POST", path, tok, NULL, resp, sizeof(resp));
        ftv_reply(buf, code >= 200 && code < 300, code >= 200 && code < 300 ? NULL : "request failed");
        return;
    }

    if (!plg_once(m)) return;

    if (plg_prefix(m->command, "text:")) {
        char esc[512], body[600];
        plg_json_escape(m->command + 5, esc, sizeof(esc));
        snprintf(body, sizeof(body), "{\"text\":\"%s\"}", esc);
        int code = ftv_send_with_wake(m->host, "POST", "/v1/FireTV/text", tok, body, resp, sizeof(resp));
        ftv_reply(buf, code >= 200 && code < 300, code >= 200 && code < 300 ? NULL : "text failed");
        return;
    }

    if (plg_prefix(m->command, "app:") || plg_prefix(m->command, "launch:")) {
        const char *arg = strchr(m->command, ':') + 1;
        const char *pkg = ftv_resolve_app(arg);
        snprintf(path, sizeof(path), "/v1/FireTV/app/%s", pkg);
        int code = ftv_send_with_wake(m->host, "POST", path, tok, NULL, resp, sizeof(resp));
        ftv_reply(buf, code >= 200 && code < 300, code >= 200 && code < 300 ? NULL : "app launch failed");
        return;
    }

    if (plg_prefix(m->command, "channel:")) {
        const char *digits = m->command + 8;
        int all_ok = 1;
        for (const char *p = digits; *p; p++) {
            if (*p < '0' || *p > '9') continue;
            char body[32];
            snprintf(body, sizeof(body), "{\"text\":\"%c\"}", *p);
            int code = ftv_send_with_wake(m->host, "POST", "/v1/FireTV/text", tok, body, resp, sizeof(resp));
            if (code < 200 || code >= 300) all_ok = 0;
            usleep(100000);
        }
        ftv_reply(buf, all_ok, all_ok ? NULL : "channel failed");
        return;
    }

    ftv_reply(buf, 0, "unknown command");
}

int main(int argc, char **argv) {
    char sock_path[128];
    int sock = plg_open(argc, argv, "fire-tv", sock_path, sizeof(sock_path));
    if (sock < 0) return 1;

    char buf[2048];
    while (plg_running) {
        int r = plg_recv(sock, buf, sizeof(buf), 500);
        if (r < 0) break;
        if (r == 0) continue;

        plg_msg_t m;
        plg_parse(buf, &m);
        if (strcmp(m.action, "start_pair") == 0 || strcmp(m.action, "finish_pair") == 0) {
            ftv_handle_pair(sock, &m, buf);
        } else {
            ftv_handle_cmd(sock, &m, buf);
        }
    }

    close(sock);
    unlink(sock_path);
    return 0;
}
#endif
