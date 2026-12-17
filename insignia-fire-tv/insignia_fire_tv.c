/* Insignia Fire TV Edition. DIAL starts the remote service. All PIN and
 * key messages use HTTPS. Learn cold-start power separately on the Hub. */
#include "plugin.h"
#include "tls.h"

#define ID "insignia-fire-tv"
#define TV "/v1/FireTV"
#define MEDIA "/v1/media?action="
#define TIMEOUT 2500
#ifndef TV_PORT
#define TV_PORT 8080
#define DIAL_PORT 8009
#endif

static const struct { const char *name, *path, *body; } keys[] = {
    {"DirectionUp", TV "?action=dpad_up", ""},
    {"DirectionDown", TV "?action=dpad_down", ""},
    {"DirectionLeft", TV "?action=dpad_left", ""},
    {"DirectionRight", TV "?action=dpad_right", ""},
    {"Select", TV "?action=select", ""},
    {"Home", TV "?action=home", ""},
    {"Menu", TV "?action=menu", ""},
    {"Back", TV "?action=back", ""},
    {"Sleep", TV "?action=sleep", ""},
    {"PlayPause", MEDIA "play", ""},
    {"SkipForward", MEDIA "scan", "{\"direction\":\"forward\",\"durationInSeconds\":\"10\",\"speed\":\"1\"}"},
    {"SkipBack", MEDIA "scan", "{\"direction\":\"backward\",\"durationInSeconds\":\"10\",\"speed\":\"1\"}"},
    {"Netflix", TV "/app/com.netflix.ninja", ""},
    {"YouTube", TV "/app/com.amazon.firetv.youtube", ""}
};

static tls_conn_t conn;
static char pending[16], fingerprint[65];
static uint64_t deadline;
static const char *data_dir;

static int line(char *s, size_t size) {
    for (size_t i = 0; i + 1 < size; i++) {
        if (tls_read(&conn, s+i, 1) || !s[i]) return -1;
        if (i && s[i-1] == '\r' && s[i] == '\n') {
            s[i-1] = 0;
            return 0;
        }
    }
    return -1;
}

/* Only PIN verification needs the body. Bound both framing and payload. */
static int response(char *body, size_t cap) {
    char s[1024];
    int code;
    if (line(s, sizeof s) || sscanf(s, "HTTP/1.%*d %d", &code) != 1) return -1;
    if (!body || code < 200 || code >= 300) return code;
    unsigned long length = cap;
    int chunked = 0;
    for (int i = 0; ; i++) {
        if (i == 32 || line(s, sizeof s)) return -1;
        if (!*s) break;
        if (!strncasecmp(s, "Content-Length:", 15)) length = strtoul(s+15, NULL, 10);
        if (!strncasecmp(s, "Transfer-Encoding:", 18)) {
            if (strcasecmp(s+18+strspn(s+18, " \t"), "chunked")) return -1;
            chunked = 1;
        }
    }
    size_t used = 0;
    do {
        if (chunked) {
            char *end;
            if (line(s, sizeof s)) return -1;
            length = strtoul(s, &end, 16);
            if (end == s || (*end && *end != ';')) return -1;
            if (!length) break;
        }
        if (length >= cap-used || tls_read(&conn, body+used, length)) return -1;
        used += length;
        if (chunked && (line(s, sizeof s) || *s)) return -1;
    } while (chunked);
    body[used] = 0;
    return code;
}

/* Compare before writing any application bytes. A new key is accepted only
 * during explicit PIN display. Commit key and token together after verify. */
static int post(const char *host, const char *path, const char *body, const char *token,
                const char *expected, char *result, size_t cap) {
    int fd = plg_tcp_connect(host, TV_PORT, TIMEOUT);
    /* Restart an idle service only before the first application write.
     * Never retry a command after ambiguous delivery. */
    if (fd < 0 && token) {
        plg_http(host, DIAL_PORT, "POST", "/apps/FireTVRemote", NULL, "", NULL, 0, 1000);
        fd = plg_tcp_connect(host, TV_PORT, TIMEOUT);
    }
    if (fd < 0 || tls_open(&conn, fd, NULL)) return -1;
    int rc = -1;
    if (strlen(conn.x.got) == 64 && (!expected || !strcmp(expected, conn.x.got))) {
        char wire[1024];
        int n = snprintf(wire, sizeof wire,
            "POST %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n"
            "Content-Type: application/json; charset=utf-8\r\nX-Api-Key: 0987654321\r\n"
            "%s%s%sContent-Length: %u\r\n\r\n%s", path, host, TV_PORT,
            token ? "X-Client-Token: " : "", token ? token : "", token ? "\r\n" : "",
            (unsigned)strlen(body), body);
        if (n > 0 && (size_t)n < sizeof wire && !tls_write(&conn, wire, n))
            rc = response(result, cap);
    } else rc = -2;
    tls_close(&conn);
    return rc;
}

static int valid_token(const char *s) {
    size_t len = strlen(s);
    return len && len <= 256 && strspn(s,
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.~+/=") == len;
}

static void start(const char *host) {
    pending[0] = 0;
    plg_http(host, DIAL_PORT, "POST", "/apps/FireTVRemote", NULL, "", NULL, 0, 1000);
    int rc = post(host, TV "/pin/display", "{\"friendlyName\":\"Harmony-NG\"}", NULL, NULL, NULL, 0);
    if (rc < 200 || rc >= 300) {
        plg_status(ID, 0, "start_pair", "error", "Turn on the TV and check its IP and Fire TV remote service.", "");
        return;
    }
    strcpy(pending, host); /* validated IPv4 */
    strcpy(fingerprint, conn.x.got);
    deadline = plg_mono_ms() + 120000;
    plg_status(ID, 1, "start_pair", "pin", "Enter the four digits shown on the Fire TV.", "");
}

static void finish(const char *host, const char *msg) {
    char pin[16], body[32], reply[2048], token[258], file[224], record[324];
    const char *error = "Start pairing again on this TV.";
    if (!*pending || (*host && strcmp(host, pending)) || plg_mono_ms() >= deadline) goto fail;
    plg_json_str(msg, "pin", pin, sizeof pin);
    if (!*pin) plg_json_str(msg, "value", pin, sizeof pin);
    error = "Enter four digits including any leading zeros.";
    if (strlen(pin) != 4 || strspn(pin, "0123456789") != 4) goto fail;
    snprintf(body, sizeof body, "{\"pin\":\"%s\"}", pin);
    int rc = post(pending, TV "/pin/verify", body, NULL, fingerprint, reply, sizeof reply);
    error = "Could not verify pairing. Check the TV and start pairing again.";
    if (rc < 200 || rc >= 300) goto fail;
    /* Reject unquoted errors and incomplete or oversized credentials. */
    char *field = strstr(reply, "\"description\"");
    if (!field) goto fail;
    field += strlen("\"description\"");
    field += strspn(field, " \r\n\t");
    if (*field++ != ':') goto fail;
    field += strspn(field, " \r\n\t");
    if (*field++ != '"') goto fail;
    char *end = strchr(field, '"');
    if (!end || (size_t)(end-field) >= sizeof token) goto fail;
    *end = 0;
    strcpy(token, field);
    if (!valid_token(token) || !strcmp(token, "null")) goto fail;
    snprintf(file, sizeof file, "%s/%s.pair", data_dir, pending);
    snprintf(record, sizeof record, "%s\n%s", fingerprint, token);
    error = "Could not save pairing on the Hub.";
    if (plg_write_file(file, record, 0600)) goto fail;
    pending[0] = 0;
    plg_status(ID, 1, "finish_pair", "done", "Paired with Fire TV.", "");
    return;
fail:
    plg_status(ID, 0, "finish_pair", "error", error, "");
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (!plg_once(&m)) return;
    if (plg_streq(m.action, "finish_pair") || plg_streq(m.action, "pin")) {
        finish(m.host, buf);
        return;
    }
    int pairing = plg_streq(m.action, "start_pair") || plg_streq(m.action, "start") || plg_streq(m.command, "Pair");
    struct in_addr ip;
    if (plg_parse_ipv4(m.host, &ip)) {
        if (pairing) plg_status(ID, 0, "start_pair", "error", "Enter the TV's IPv4 address.", "");
        return;
    }
    if (pairing) {
        start(m.host);
        return;
    }
    if (!m.is_press && !plg_streq(m.action, "tap")) return;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        if (!plg_streq(m.command, keys[i].name)) continue;
        char file[224], record[324];
        snprintf(file, sizeof file, "%s/%s.pair", data_dir, m.host);
        if (plg_read_file(file, record, sizeof record) < 66 || record[64] != '\n' || !valid_token(record+65)) {
            puts("[-] " ID ": pair the TV first");
            return;
        }
        record[64] = 0;
        int rc = post(m.host, keys[i].path, keys[i].body, record+65, record, NULL, 0);
        if (rc == -2 || rc == 401 || rc == 403) puts("[-] " ID ": check TV identity and pair again");
        else if (rc < 200 || rc >= 300) printf("[-] " ID ": %s failed (%d)\n", keys[i].name, rc);
        return;
    }
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int fd = plg_open(argc, argv, ID, path, sizeof path);
    if (fd < 0) return 1;
    data_dir = plg_data_dir(ID);
    while (plg_running)
        if (plg_recv(fd, buf, sizeof buf, 500) > 0) handle(buf);
    close(fd);
    unlink(path);
    return 0;
}
