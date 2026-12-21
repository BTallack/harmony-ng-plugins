/* Fire TV plugin: Fire TV sticks, cubes and Fire TV Edition sets over the local service of
 * Amazon's remote app. No ADB, no developer mode.
 *  - http://<tv>:8009/apps/FireTVRemote (DIAL) starts the service and wakes a device in light
 *    standby; in deep standby only Wake-on-LAN reaches it;
 *  - https://<tv>:8080/v1/... takes the PIN pairing and the commands (self-signed certificate).
 * The certificate's key is taken only while a pairing shows its PIN, and is stored together with
 * the token. A command is never sent twice: only a connection that could not be opened is retried. */
#include "plugin.h"
#include "tls.h"
#include "wol.h"

#define ID "fire-tv"
#define TV "/v1/FireTV"
#define MEDIA "/v1/media?action="
#define SEEK(dir) "{\"direction\":\"" dir "\",\"durationInSeconds\":\"10\",\"speed\":\"1\"}"
#ifndef TV_PORT
#define TV_PORT 8080
#define DIAL_PORT 8009
#endif
#define TIMEOUT_MS 2500
#define DIAL_MS 1000
#define PIN_MS 120000
/* After a wake the service on 8080 needs 2 to 3 s */
#ifndef WAKE_WAIT_MS
#define WAKE_WAIT_MS 5000
#endif
/* After Wake-on-LAN the device boots its network: DIAL is tried this long */
#define WOL_WAIT_MS 20000

enum { ERR_NET = -1, ERR_KEY = -2, ERR_UNPAIRED = -3 };

/* repeat: a held button sends the key again (navigation only: a seek or an app start is once) */
static const struct { const char *name, *path, *body; int repeat; } keys[] = {
    {"DirectionUp", TV "?action=dpad_up", "", 1},       {"Up", TV "?action=dpad_up", "", 1},
    {"DirectionDown", TV "?action=dpad_down", "", 1},   {"Down", TV "?action=dpad_down", "", 1},
    {"DirectionLeft", TV "?action=dpad_left", "", 1},   {"Left", TV "?action=dpad_left", "", 1},
    {"DirectionRight", TV "?action=dpad_right", "", 1}, {"Right", TV "?action=dpad_right", "", 1},
    {"Select", TV "?action=select", "", 0},             {"OK", TV "?action=select", "", 0},
    {"Enter", TV "?action=select", "", 0},
    {"Home", TV "?action=home", "", 0},
    {"Menu", TV "?action=menu", "", 0},
    {"Back", TV "?action=back", "", 0},
    /* the service has one play/pause toggle, no separate play, pause or stop */
    {"PlayPause", MEDIA "play", "", 0},
    {"Play", MEDIA "play", "", 0},
    {"Pause", MEDIA "play", "", 0},
    {"SkipForward", MEDIA "scan", SEEK("forward"), 0},  {"FastForward", MEDIA "scan", SEEK("forward"), 0},
    {"SkipBack", MEDIA "scan", SEEK("backward"), 0},    {"Rewind", MEDIA "scan", SEEK("backward"), 0},
};

static const struct { const char *name, *pkg; } apps[] = {
    {"Netflix", "com.netflix.ninja"},
    {"YouTube", "com.amazon.firetv.youtube"},
    {"PrimeVideo", "com.amazon.avod"},     {"Prime", "com.amazon.avod"},
    {"DisneyPlus", "com.disney.disneyplus"}, {"Disney", "com.disney.disneyplus"},
    {"Plex", "com.plexapp.android"},
    {"Kodi", "org.xbmc.kodi"},
    {"Spotify", "com.spotify.tv.android"},
    {"Twitch", "tv.twitch.android.app"},
    {"Hulu", "com.hulu.plus"},
    {"Max", "com.wbd.stream"},
};

static tls_conn_t conn;
static const char *data_dir;
/* The pairing whose PIN is on the screen: its host, the key the TV showed, when it ends */
static struct { char host[64], key[65]; uint64_t until_ms; } s_pair;
/* After a Wake-on-LAN: DIAL is tried until the device answers */
static struct { char host[64]; uint64_t until_ms, next_ms; } s_wake;

static int ok2xx(int code) { return code >= 200 && code < 300; }

/* Starts the remote service and wakes a device in light standby. 0 when it answered. */
static int dial(const char *host) {
    int code = plg_http(host, DIAL_PORT, "POST", "/apps/FireTVRemote", NULL, "", NULL, 0, DIAL_MS);
    return code >= 200 && code < 400 ? 0 : -1;
}

/* A connection to the service. wake: a device that does not take it is woken first. */
static int service_connect(const char *host, int wake) {
    int fd = plg_tcp_connect(host, TV_PORT, TIMEOUT_MS);
    if (fd >= 0 || !wake || dial(host) != 0) return fd;
    uint64_t until = plg_mono_ms() + WAKE_WAIT_MS;
    while ((fd = plg_tcp_connect(host, TV_PORT, TIMEOUT_MS)) < 0 && plg_running && plg_mono_ms() < until) usleep(250000);
    return fd;
}

static int read_line(char *s, size_t size) {
    for (size_t i = 0; i + 1 < size; i++) {
        if (tls_read(&conn, s + i, 1) || !s[i]) return -1;
        if (i && s[i - 1] == '\r' && s[i] == '\n') {
            s[i - 1] = 0;
            return 0;
        }
    }
    return -1;
}

/* The status code; with body also the payload (Content-Length or chunked, bounded by cap). It
 * does not wait for the TV to close the connection. */
static int read_response(char *body, size_t cap) {
    char s[1024];
    int code;
    if (read_line(s, sizeof(s)) || sscanf(s, "HTTP/1.%*d %d", &code) != 1) return ERR_NET;
    if (!body || !ok2xx(code)) return code;
    unsigned long length = cap;
    int chunked = 0;
    for (int i = 0;; i++) {
        if (i == 32 || read_line(s, sizeof(s))) return ERR_NET;
        if (!*s) break;
        if (plg_prefix(s, "Content-Length:")) length = strtoul(s + 15, NULL, 10);
        if (plg_prefix(s, "Transfer-Encoding:")) {
            if (!plg_streq(s + 18 + strspn(s + 18, " \t"), "chunked")) return ERR_NET;
            chunked = 1;
        }
    }
    size_t used = 0;
    do {
        if (chunked) {
            char *end;
            if (read_line(s, sizeof(s))) return ERR_NET;
            length = strtoul(s, &end, 16);
            if (end == s || (*end && *end != ';')) return ERR_NET;
            if (!length) break;
        }
        if (length >= cap - used || (length && tls_read(&conn, body + used, length))) return ERR_NET;
        used += length;
        if (chunked && (read_line(s, sizeof(s)) || *s)) return ERR_NET;
    } while (chunked);
    body[used] = 0;
    return code;
}

/* One request. expected: the paired key, checked before a byte of it is sent (NULL: a pairing
 * that shows its PIN takes any key). The status code or ERR_*. */
static int post(const char *host, const char *path, const char *body, const char *token,
                const char *expected, int wake, char *result, size_t cap) {
    int fd = service_connect(host, wake);
    if (fd < 0 || tls_open(&conn, fd, NULL)) return ERR_NET;
    int rc = ERR_KEY;
    if (strlen(conn.x.got) == 64 && (!expected || !strcmp(expected, conn.x.got))) {
        char wire[4096];
        /* without the charset "scan" answers "Bad arguments supplied" */
        int n = snprintf(wire, sizeof(wire),
            "POST %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n"
            "Content-Type: application/json; charset=utf-8\r\nX-Api-Key: 0987654321\r\n"
            "%s%s%sContent-Length: %u\r\n\r\n%s", path, host, TV_PORT,
            token ? "X-Client-Token: " : "", token ? token : "", token ? "\r\n" : "",
            (unsigned)strlen(body), body);
        rc = ERR_NET;
        if (n > 0 && (size_t)n < sizeof(wire) && !tls_write(&conn, wire, (size_t)n)) rc = read_response(result, cap);
        wol_learn(data_dir, host);
    }
    tls_close(&conn);
    return rc;
}

static int valid_token(const char *s) {
    size_t len = strlen(s);
    return len && len <= 256 && strcmp(s, "null") && strspn(s,
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.~+/=") == len;
}

/* <data dir>/<host>.pair: the key's SHA-256 (hex), then the token */
static void pair_path(const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s.pair", data_dir, host);
}

static int command_post(const char *host, const char *path, const char *body, int wake) {
    char file[240], record[324];
    pair_path(host, file, sizeof(file));
    if (plg_read_file(file, record, sizeof(record)) < 66 || record[64] != '\n' || !valid_token(record + 65)) return ERR_UNPAIRED;
    record[64] = 0;
    return post(host, path, body, record + 65, record, wake, NULL, 0);
}

/* The TV's answer as the reply to the Hub */
static void answer(int sock, const plg_msg_t *m, int rc) {
    const char *why = NULL;
    char text[48];
    if (rc == ERR_UNPAIRED) why = "not paired: pair with the Fire TV first";
    else if (rc == ERR_KEY || rc == 401 || rc == 403) why = "the Fire TV does not accept this pairing: pair again";
    else if (rc < 0) why = "no answer from the Fire TV";
    else if (!ok2xx(rc)) {
        snprintf(text, sizeof(text), "the Fire TV answered %d", rc);
        why = text;
    }
    if (why) printf("[-] " ID ": %s: %s\n", plg_prefix(m->command, "text:") ? "text" : m->command, why);
    plg_reply(sock, m, !why, why);
}

static void pair_start(const char *host) {
    s_pair.host[0] = 0;
    dial(host);
    int rc = post(host, TV "/pin/display", "{\"friendlyName\":\"Harmony-NG\"}", NULL, NULL, 1, NULL, 0);
    if (!ok2xx(rc)) {
        plg_status(ID, 0, "start_pair", "error", "No PIN from the Fire TV: turn it on and check its address", "");
        return;
    }
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    snprintf(s_pair.key, sizeof(s_pair.key), "%s", conn.x.got);
    s_pair.until_ms = plg_mono_ms() + PIN_MS;
    plg_status(ID, 1, "start_pair", "pin", "Enter the 4-digit PIN shown on the Fire TV", "");
}

/* The string value of "description" (the token), refused when it is cut or not a token */
static int token_of(char *reply, char *token, size_t sz) {
    char *p = strstr(reply, "\"description\"");
    if (!p) return -1;
    p += strlen("\"description\"");
    p += strspn(p, " \r\n\t");
    if (*p++ != ':') return -1;
    p += strspn(p, " \r\n\t");
    if (*p++ != '"') return -1;
    char *end = strchr(p, '"');
    if (!end || (size_t)(end - p) >= sz) return -1;
    *end = 0;
    strcpy(token, p);
    return valid_token(token) ? 0 : -1;
}

/* NULL when paired, else what went wrong. A wrong PIN keeps the pairing open for another try. */
static const char *pair_finish(const char *host, const char *msg) {
    char pin[16], body[32], reply[2048], token[258], file[240], record[324];
    if (!s_pair.host[0] || (*host && strcmp(host, s_pair.host)) || plg_mono_ms() >= s_pair.until_ms)
        return "Start pairing again on this Fire TV";
    plg_json_str(msg, "pin", pin, sizeof(pin));
    if (strlen(pin) != 4 || strspn(pin, "0123456789") != 4) return "Enter the four digits, leading zeros included";
    snprintf(body, sizeof(body), "{\"pin\":\"%s\"}", pin);
    int rc = post(s_pair.host, TV "/pin/verify", body, NULL, s_pair.key, 0, reply, sizeof(reply));
    if (rc == ERR_KEY) return "The Fire TV shows another key: start pairing again";
    if (rc < 0) return "No answer from the Fire TV";
    if (!ok2xx(rc) || token_of(reply, token, sizeof(token)) != 0) return "The Fire TV did not accept the PIN";
    pair_path(s_pair.host, file, sizeof(file));
    snprintf(record, sizeof(record), "%s\n%s", s_pair.key, token);
    if (plg_write_file(file, record, 0600)) return "Could not save the pairing on the Hub";
    s_pair.host[0] = 0;
    return NULL;
}

/* DIAL wakes light standby; with no answer Wake-on-LAN, then DIAL again from the main loop */
static void power_on(int sock, const plg_msg_t *m, const char *mac) {
    if (dial(m->host) == 0) {
        wol_learn(data_dir, m->host);
        plg_reply(sock, m, 1, NULL);
        return;
    }
    if (wol_wake(data_dir, m->host, mac, NULL, 0) != 0) {
        plg_reply(sock, m, 0, "no answer from the Fire TV, and no MAC address for Wake-on-LAN");
        return;
    }
    snprintf(s_wake.host, sizeof(s_wake.host), "%s", m->host);
    s_wake.until_ms = plg_mono_ms() + WOL_WAIT_MS;
    s_wake.next_ms = plg_mono_ms() + 1000;
    plg_reply(sock, m, 1, NULL);
}

static void wake_step(void) {
    uint64_t now = plg_mono_ms();
    if (!s_wake.host[0] || now < s_wake.next_ms) return;
    if (dial(s_wake.host) == 0 || now >= s_wake.until_ms) s_wake.host[0] = 0;
    s_wake.next_ms = plg_mono_ms() + 1000;
}

/* "sleep" for a device that is on. One that does not take a connection sleeps already: it is
 * not woken for this. */
static void power_off(int sock, const plg_msg_t *m, const char *mac, int toggle) {
    s_wake.host[0] = 0;
    int fd = plg_tcp_connect(m->host, TV_PORT, TIMEOUT_MS);
    if (fd < 0) {
        if (toggle) power_on(sock, m, mac);
        else plg_reply(sock, m, 1, NULL);
        return;
    }
    close(fd);
    answer(sock, m, command_post(m->host, TV "?action=sleep", "", 0));
}

/* Current Fire OS types on /keyboard (and answers 200 on /text without typing); older firmware
 * has only /text and refuses /keyboard */
static int send_text(const char *host, const char *text) {
    char esc[3100], body[3200];
    plg_json_escape(text, esc, sizeof(esc));
    snprintf(body, sizeof(body), "{\"text\":\"%s\"}", esc);
    int rc = command_post(host, TV "/keyboard", body, 1);
    if (rc >= 400 && rc != 401 && rc != 403) rc = command_post(host, TV "/text", body, 0);
    return rc;
}

static const char *app_package(const char *name) {
    for (size_t i = 0; i < sizeof(apps) / sizeof(apps[0]); i++)
        if (plg_streq(name, apps[i].name)) return apps[i].pkg;
    return NULL;
}

static void handle(int sock, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    int starting = plg_streq(m.action, "start_pair");
    if (plg_streq(m.action, "finish_pair")) {
        const char *err = pair_finish(m.host, buf);
        plg_status(ID, !err, "finish_pair", err ? "error" : "done", err ? err : "Paired with the Fire TV", "");
        return;
    }
    /* also what makes the host safe in a file name and a header */
    if (!plg_host_name_ok(m.host)) {
        if (starting) plg_status(ID, 0, "start_pair", "error", "Enter the Fire TV's address (IPv4 or a host name the Hub can resolve)", "");
        else if (plg_once(&m)) plg_reply(sock, &m, 0, "no valid host configured");
        return;
    }
    if (starting) {
        pair_start(m.host);
        return;
    }
    if (m.is_release || m.stale) return;

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!plg_streq(m.command, keys[i].name)) continue;
        if (m.is_repeat && !keys[i].repeat) return;
        answer(sock, &m, command_post(m.host, keys[i].path, keys[i].body, !m.is_repeat));
        return;
    }
    if (!plg_once(&m)) return;

    char mac[32];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "Wake")) {
        power_on(sock, &m, mac);
    } else if (plg_streq(m.command, "PowerOff") || plg_streq(m.command, "Sleep")) {
        power_off(sock, &m, mac, 0);
    } else if (plg_streq(m.command, "PowerToggle")) {
        power_off(sock, &m, mac, 1);
    } else if (plg_streq(m.command, "WakeOnLan")) {
        int ok = wol_wake(data_dir, m.host, mac, NULL, 0) == 0;
        plg_reply(sock, &m, ok, ok ? NULL : "no MAC address known");
    } else if (plg_prefix(m.command, "text:")) {
        answer(sock, &m, send_text(m.host, m.command + 5));
    } else {
        int named = plg_prefix(m.command, "app:") || plg_prefix(m.command, "launch:");
        const char *arg = named ? strchr(m.command, ':') + 1 : m.command;
        const char *pkg = app_package(arg);
        if (!pkg && named) pkg = arg;
        if (!pkg || !*pkg || strspn(pkg, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._") != strlen(pkg)) {
            printf("[-] " ID ": unknown command '%s'\n", m.command);
            plg_reply(sock, &m, 0, named ? "not an app name or package" : "unknown command");
            return;
        }
        char path[560];
        snprintf(path, sizeof(path), TV "/app/%s", pkg);
        answer(sock, &m, command_post(m.host, path, "", 1));
    }
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int sock = plg_open(argc, argv, ID, path, sizeof(path));
    if (sock < 0) return 1;
    data_dir = plg_data_dir(ID);
    while (plg_running) {
        int r = plg_recv(sock, buf, sizeof(buf), 500);
        if (r < 0) break;
        if (r > 0) handle(sock, buf);
        wake_step();
    }
    close(sock);
    unlink(path);
    return 0;
}
