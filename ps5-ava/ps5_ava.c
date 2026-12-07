/* PlayStation 5 AVA1 (ps5upload) plugin for Harmony-NG.
 *
 * Connects directly to ps5upload.elf on a jailbroken PS5 over TCP port 9120
 * using the AVA1 binary protocol (Noise_XX_25519_ChaChaPoly_BLAKE2b + 6-digit
 * CPace pairing via Monocypher) to launch/kill/suspend/resume games, launch
 * the browser, send toast notifications, and control Standby/Shutdown/Reboot. */
#include "ava1_client.h"
#include <ctype.h>

#define ID "ps5-ava"
#define PS5_AVA_MAX_APPS 512

typedef struct {
    char title_id[16];
    char title_name[128];
} ps5_app_entry_t;

typedef struct {
    int active;
    ava1_conn_t conn;
    uint64_t until_ms;
} ps5_pair_state_t;

static const char *g_data_dir = NULL;
static ava1_identity_t g_id;
static ava1_conn_t g_sess;
static ps5_pair_state_t g_pair;
static long g_idle_timeout_s = 300;

static ps5_app_entry_t *g_apps = NULL;
static size_t g_apps_count = 0;
static char g_apps_host[128] = "";

/* -------------------------------------------------------------------------
 * JSON & Title Helpers
 * ------------------------------------------------------------------------- */
static int looks_like_title_id(const char *s) {
    if (!s) return 0;
    size_t len = strlen(s);
    if (len != 9) return 0;
    for (int i = 0; i < 4; i++) {
        if (!(s[i] >= 'A' && s[i] <= 'Z') && !(s[i] >= 'a' && s[i] <= 'z')) return 0;
    }
    for (int i = 4; i < 9; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

static void normalize_title_id(const char *in, char out[16]) {
    size_t i = 0;
    for (; in[i] && i < 15; i++) {
        out[i] = (char)toupper((unsigned char)in[i]);
    }
    out[i] = '\0';
}

static void add_app_entry(const char *tid, const char *tname) {
    if (!tid || !tid[0]) return;
    char norm[16];
    normalize_title_id(tid, norm);
    for (size_t i = 0; i < g_apps_count; i++) {
        if (strcmp(g_apps[i].title_id, norm) == 0) {
            if (tname && tname[0] && strcmp(tname, norm) != 0) {
                snprintf(g_apps[i].title_name, sizeof(g_apps[i].title_name), "%s", tname);
            }
            return;
        }
    }
    if (g_apps_count >= PS5_AVA_MAX_APPS) return;
    if (!g_apps) {
        g_apps = (ps5_app_entry_t *)calloc(PS5_AVA_MAX_APPS, sizeof(ps5_app_entry_t));
        if (!g_apps) return;
    }
    snprintf(g_apps[g_apps_count].title_id, sizeof(g_apps[0].title_id), "%s", norm);
    snprintf(g_apps[g_apps_count].title_name, sizeof(g_apps[0].title_name), "%s",
             (tname && tname[0]) ? tname : norm);
    g_apps_count++;
}

/* Extracts {"title_id":"...","title_name":"..."} entries from app.list / app.db_query JSON */
static void parse_apps_json(const char *json) {
    if (!json) return;
    const char *p = json;
    while ((p = strstr(p, "{")) != NULL) {
        const char *end = strchr(p, '}');
        if (!end) break;
        size_t span = (size_t)(end - p + 1);
        if (span < 1024) {
            char obj[1024];
            memcpy(obj, p, span);
            obj[span] = '\0';
            char tid[32] = "", tname[128] = "";
            plg_json_str(obj, "title_id", tid, sizeof(tid));
            plg_json_str(obj, "title_name", tname, sizeof(tname));
            if (tid[0]) add_app_entry(tid, tname);
        }
        p = end + 1;
    }
}

static int strcasestr_match(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int lookup_app_title_id(const char *query, char out_tid[16]) {
    if (!query || !query[0]) return -1;
    if (looks_like_title_id(query)) {
        normalize_title_id(query, out_tid);
        return 0;
    }
    for (size_t i = 0; i < g_apps_count; i++) {
        if (strcasecmp(g_apps[i].title_name, query) == 0 ||
            strcasecmp(g_apps[i].title_id, query) == 0) {
            snprintf(out_tid, 16, "%s", g_apps[i].title_id);
            return 0;
        }
    }
    for (size_t i = 0; i < g_apps_count; i++) {
        if (strcasestr_match(g_apps[i].title_name, query)) {
            snprintf(out_tid, 16, "%s", g_apps[i].title_id);
            return 0;
        }
    }
    return -1;
}

static int parse_pin6(const char *pin_str, uint32_t *code_out) {
    if (!pin_str) return -1;
    char digits[8];
    size_t n = 0;
    for (const char *p = pin_str; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            if (n >= 6) return -1;
            digits[n++] = *p;
        } else if (*p != ' ' && *p != '\t' && *p != '-') {
            return -1;
        }
    }
    if (n != 6) return -1;
    digits[6] = '\0';
    *code_out = (uint32_t)strtoul(digits, NULL, 10);
    return 0;
}

/* Parses focus_app_id or first non-shell app_id from proc.focus / app.lifecycle JSON */
static unsigned int extract_focus_app_id(const char *json, const char *target_tid_or_null) {
    if (!json) return 0;
    if (!target_tid_or_null) {
        long fid = plg_json_int(json, "focus_app_id", -1);
        if (fid > 0 && fid != 7) return (unsigned int)fid;
        long big = plg_json_int(json, "big_app_id", -1);
        if (big > 0 && big != 7) return (unsigned int)big;
    }
    const char *p = json;
    unsigned int fallback = 0;
    while ((p = strstr(p, "{")) != NULL) {
        const char *end = strchr(p, '}');
        if (!end) break;
        size_t span = (size_t)(end - p + 1);
        if (span < 512) {
            char obj[512];
            memcpy(obj, p, span);
            obj[span] = '\0';
            long aid = plg_json_int(obj, "app_id", 0);
            char tid[32] = "";
            plg_json_str(obj, "title_id", tid, sizeof(tid));
            if (target_tid_or_null) {
                if (aid > 0 && tid[0] && strcasecmp(tid, target_tid_or_null) == 0) {
                    return (unsigned int)aid;
                }
            } else if (aid > 0 && aid != 7 && (!tid[0] || strncasecmp(tid, "NPXS", 4) != 0)) {
                fallback = (unsigned int)aid;
                break;
            }
        }
        p = end + 1;
    }
    return fallback;
}

/* -------------------------------------------------------------------------
 * Session & Pairing Management
 * ------------------------------------------------------------------------- */
static void pair_close(void) {
    ava1_conn_close(&g_pair.conn);
    g_pair.active = 0;
    g_pair.until_ms = 0;
}

static void sess_close(void) {
    if (g_sess.fd >= 0 && g_sess.keyed) (void)ava1_conn_send_bye(&g_sess);
    ava1_conn_close(&g_sess);
}

static int ensure_session(const char *host, int port, char *err, size_t err_sz) {
    int use_port = port > 0 ? port : AVA1_DEFAULT_PORT;
    if (g_sess.fd >= 0 && g_sess.paired &&
        plg_streq(g_sess.host, host) && g_sess.port == use_port) {
        return 0;
    }
    uint8_t expected_pub[32];
    if (ava1_peer_load(g_data_dir, host, expected_pub) != 0) {
        snprintf(err, err_sz, "Not paired with PS5 %s (run pairing first)", host);
        return -1;
    }
    sess_close();
    if (ava1_conn_handshake(&g_sess, host, use_port, &g_id, expected_pub, err, err_sz) != 0) {
        return -1;
    }
    if (!g_sess.paired) {
        sess_close();
        snprintf(err, err_sz, "PS5 %s no longer trusts this Hub; pair again", host);
        return -1;
    }
    printf("[+] %s: connected to %s:%d (%s)\n", ID, host, use_port, g_sess.peer_name);
    return 0;
}

static void refresh_apps(const char *host) {
    if (!g_sess.paired) return;
    g_apps_count = 0;
    snprintf(g_apps_host, sizeof(g_apps_host), "%s", host);

    char *resp = (char *)malloc(AVA1_CTRL_MAX);
    if (!resp) return;
    char err[256];

    /* 1. Registered / mounted apps (app.list) */
    uint32_t offset = 0;
    for (int page = 0; page < 8; page++) {
        char req[64];
        snprintf(req, sizeof(req), "{\"offset\":%u,\"limit\":256}", (unsigned)offset);
        int more = 0;
        size_t rlen = 0;
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LIST, req,
                               resp, AVA1_CTRL_MAX, &rlen, &more, err, sizeof(err)) != 0) {
            break;
        }
        size_t before = g_apps_count;
        parse_apps_json(resp);
        if (!more || g_apps_count == before) break;
        offset += 256;
    }

    /* 2. System app.db titles (app.db_query: JSON "more":true,"next":N) */
    offset = 0;
    for (int page = 0; page < 8; page++) {
        char req[64], more_str[16] = "";
        snprintf(req, sizeof(req), "{\"offset\":%u,\"limit\":256}", (unsigned)offset);
        int ext_more = 0;
        size_t rlen = 0;
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_DB_QUERY, req,
                               resp, AVA1_CTRL_MAX, &rlen, &ext_more, err, sizeof(err)) != 0) {
            break;
        }
        size_t before = g_apps_count;
        parse_apps_json(resp);
        plg_json_str(resp, "more", more_str, sizeof(more_str));
        long next_off = plg_json_int(resp, "next", -1);
        int has_more = ext_more || strcmp(more_str, "true") == 0 || strcmp(more_str, "1") == 0;
        if (!has_more) break;
        if (next_off > (long)offset) offset = (uint32_t)next_off;
        else if (g_apps_count > before) offset += 256;
        else break;
    }
    free(resp);
    printf("[+] %s: cached %zu PS5 titles from %s\n", ID, g_apps_count, host);
}

static void do_start_pair(const char *host, int port) {
    pair_close();
    sess_close();
    if (!host || !host[0]) {
        plg_status(ID, 0, "start_pair", "error", "PS5 IP address or hostname is required.", "");
        return;
    }
    char err[256];
    int use_port = port > 0 ? port : AVA1_DEFAULT_PORT;
    if (ava1_conn_handshake(&g_pair.conn, host, use_port, &g_id, NULL, err, sizeof(err)) != 0) {
        plg_status(ID, 0, "start_pair", "error", err, "");
        return;
    }
    if (g_pair.conn.knows_you) {
        if (ava1_peer_save(g_data_dir, host, g_pair.conn.peer_pub, g_pair.conn.peer_name) != 0) {
            pair_close();
            plg_status(ID, 0, "start_pair", "error", "Failed saving PS5 peer key.", "");
            return;
        }
        g_sess = g_pair.conn;
        ava1_conn_init(&g_pair.conn);
        g_pair.active = 0;
        printf("[+] %s: already paired with %s (%s)\n", ID, host, g_sess.peer_name);
        plg_status(ID, 1, "start_pair", "done", "Already paired with PS5.", "");
        return;
    }
    g_pair.active = 1;
    g_pair.until_ms = plg_mono_ms() + AVA1_PAIR_TIMEOUT_MS;
    printf("[*] %s: pairing started with %s:%d, awaiting 6-digit CPace code\n", ID, host, use_port);
    plg_status(ID, 1, "start_pair", "pin", "Enter the 6-digit pairing code shown on your PS5.", "");
}

static void do_finish_pair(const char *pin) {
    if (!g_pair.active || g_pair.conn.fd < 0 || plg_mono_ms() > g_pair.until_ms) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Pairing session expired; start pairing again.", "");
        return;
    }
    uint32_t code = 0;
    if (parse_pin6(pin, &code) != 0) {
        plg_status(ID, 0, "finish_pair", "error", "Pairing code must be 6 digits.", "");
        return;
    }
    char err[256];
    if (ava1_conn_pair_cpace(&g_pair.conn, code, err, sizeof(err)) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", err, "");
        return;
    }
    if (ava1_peer_save(g_data_dir, g_pair.conn.host, g_pair.conn.peer_pub, g_pair.conn.peer_name) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed saving paired PS5 identity.", "");
        return;
    }
    g_sess = g_pair.conn;
    ava1_conn_init(&g_pair.conn);
    g_pair.active = 0;
    g_pair.until_ms = 0;
    printf("[+] %s: paired with PS5 %s (%s)\n", ID, g_sess.host, g_sess.peer_name);
    plg_status(ID, 1, "finish_pair", "done", "Paired with PS5.", "");
}

/* -------------------------------------------------------------------------
 * Command Dispatch
 * ------------------------------------------------------------------------- */
static void handle_launch(const char *host, const char *target) {
    char tid[16];
    if (lookup_app_title_id(target, tid) != 0) {
        if (!plg_streq(g_apps_host, host) || g_apps_count == 0) {
            refresh_apps(host);
        }
        if (lookup_app_title_id(target, tid) != 0) {
            printf("[-] %s: app \"%s\" not found on %s\n", ID, target, host);
            return;
        }
    }
    char req[64], resp[512], err[256];
    snprintf(req, sizeof(req), "{\"title_id\":\"%s\"}", tid);
    if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LAUNCH, req,
                           resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
        printf("[-] %s: Launch %s failed: %s\n", ID, tid, err);
    } else {
        printf("[+] %s: launched %s on %s\n", ID, tid, host);
    }
}

static void handle_lifecycle(const char *host, const char *action, const char *target) {
    unsigned int app_id = 0;
    char err[256];
    if (target && target[0] && target[0] >= '0' && target[0] <= '9') {
        app_id = (unsigned int)strtoul(target, NULL, 10);
    } else {
        char tid_buf[16];
        const char *tid = NULL;
        if (target && target[0]) {
            if (lookup_app_title_id(target, tid_buf) == 0) tid = tid_buf;
            else tid = target;
        }
        char *focus_json = (char *)malloc(16384);
        if (focus_json) {
            if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_PROC_FOCUS, NULL,
                                   focus_json, 16384, NULL, NULL, err, sizeof(err)) == 0) {
                app_id = extract_focus_app_id(focus_json, tid);
            }
            if (app_id == 0 && !tid) {
                if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LIFECYCLE, "{\"action\":\"list\"}",
                                       focus_json, 16384, NULL, NULL, err, sizeof(err)) == 0) {
                    app_id = extract_focus_app_id(focus_json, NULL);
                }
            }
            free(focus_json);
        }
    }
    if (app_id == 0) {
        printf("[-] %s: no running app found for %s on %s\n", ID, action, host);
        return;
    }
    char req[96], resp[256];
    snprintf(req, sizeof(req), "{\"action\":\"%s\",\"app_id\":%u}", action, app_id);
    if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LIFECYCLE, req,
                           resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
        printf("[-] %s: %s app_id=%u failed: %s\n", ID, action, app_id, err);
    } else {
        printf("[+] %s: %s app_id=%u on %s\n", ID, action, app_id, host);
    }
}

static void handle_command(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (m.stale) return;

    int cfg_port = (int)plg_json_int(buf, "port", AVA1_DEFAULT_PORT);
    long idle_s = plg_json_int(buf, "idle_timeout_s", 300);
    g_idle_timeout_s = idle_s < 0 ? 0 : idle_s;

    if (plg_streq(m.action, "finish_pair") || plg_streq(m.action, "pin")) {
        char pin[32] = "";
        plg_json_str(buf, "pin", pin, sizeof(pin));
        if (!pin[0]) plg_json_str(buf, "value", pin, sizeof(pin));
        do_finish_pair(pin);
        return;
    }
    if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "start") ||
        plg_streq(m.command, "Pair")) {
        do_start_pair(m.host, cfg_port);
        return;
    }

    if (!m.command[0] || !plg_once(&m)) return;
    if (!m.host[0]) {
        printf("[-] %s: command \"%s\" missing host\n", ID, m.command);
        return;
    }

    if (plg_streq(m.command, "Disconnect")) {
        sess_close();
        return;
    }

    char err[256];
    if (ensure_session(m.host, cfg_port, err, sizeof(err)) != 0) {
        printf("[-] %s: %s\n", ID, err);
        return;
    }

    if (plg_streq(m.command, "Connect")) return;

    if (plg_streq(m.command, "PowerOff") || plg_streq(m.command, "Shutdown")) {
        char resp[256];
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"shutdown\"}",
                               resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
            printf("[-] %s: Shutdown failed: %s\n", ID, err);
        } else {
            printf("[+] %s: sent shutdown to %s\n", ID, m.host);
        }
        sess_close();
        return;
    }

    if (plg_streq(m.command, "Standby") || plg_streq(m.command, "Rest")) {
        char resp[256];
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"standby\"}",
                               resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
            printf("[-] %s: Standby failed: %s\n", ID, err);
        } else {
            printf("[+] %s: sent standby to %s\n", ID, m.host);
        }
        sess_close();
        return;
    }

    if (plg_streq(m.command, "Reboot")) {
        char resp[256];
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"reboot\"}",
                               resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
            printf("[-] %s: Reboot failed: %s\n", ID, err);
        } else {
            printf("[+] %s: sent reboot to %s\n", ID, m.host);
        }
        sess_close();
        return;
    }

    if (plg_streq(m.command, "PowerTick")) {
        char resp[256];
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"tick\"}",
                               resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
            printf("[-] %s: PowerTick failed: %s\n", ID, err);
        }
        return;
    }

    if (plg_streq(m.command, "Browser")) {
        char resp[256];
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LAUNCH_BROWSER, NULL,
                               resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
            printf("[-] %s: Browser failed: %s\n", ID, err);
        } else {
            printf("[+] %s: launched browser on %s\n", ID, m.host);
        }
        return;
    }

    if (plg_streq(m.command, "RefreshApps")) {
        refresh_apps(m.host);
        return;
    }

    if (plg_streq(m.command, "Status")) {
        uint8_t info_buf[512];
        size_t info_len = 0;
        if (ava1_conn_rpc_raw(&g_sess, AVA1_METHOD_NODE_INFO, NULL, 0,
                              info_buf, sizeof(info_buf), &info_len, err, sizeof(err)) == 0) {
            ava1_node_info_t ni;
            if (ava1_node_info_decode(info_buf, info_len, &ni) == 0) {
                printf("[+] %s: %.*s on %.*s (%.*s)\n", ID,
                       (int)ni.version_len, (const char *)ni.version,
                       (int)ni.platform_len, (const char *)ni.platform,
                       (int)ni.name_len, (const char *)ni.name);
            }
        } else {
            printf("[-] %s: Status failed: %s\n", ID, err);
        }
        return;
    }

    if (plg_streq(m.command, "PayloadShutdown")) {
        if (ava1_conn_rpc_raw(&g_sess, AVA1_METHOD_NODE_SHUTDOWN, NULL, 0,
                              NULL, 0, NULL, err, sizeof(err)) != 0) {
            printf("[-] %s: PayloadShutdown failed: %s\n", ID, err);
        } else {
            printf("[+] %s: shut down ps5upload payload on %s\n", ID, m.host);
        }
        sess_close();
        return;
    }

    if (plg_streq(m.command, "KillCurrent")) {
        handle_lifecycle(m.host, "kill", NULL);
        return;
    }
    if (plg_streq(m.command, "SuspendCurrent")) {
        handle_lifecycle(m.host, "suspend", NULL);
        return;
    }
    if (plg_streq(m.command, "ResumeCurrent")) {
        handle_lifecycle(m.host, "resume", NULL);
        return;
    }

    if (plg_prefix(m.command, "launch:")) {
        handle_launch(m.host, m.command + 7);
        return;
    }
    if (plg_prefix(m.command, "app:")) {
        handle_launch(m.host, m.command + 4);
        return;
    }
    if (looks_like_title_id(m.command)) {
        handle_launch(m.host, m.command);
        return;
    }

    if (plg_prefix(m.command, "kill:")) {
        handle_lifecycle(m.host, "kill", m.command + 5);
        return;
    }
    if (plg_prefix(m.command, "suspend:")) {
        handle_lifecycle(m.host, "suspend", m.command + 8);
        return;
    }
    if (plg_prefix(m.command, "resume:")) {
        handle_lifecycle(m.host, "resume", m.command + 7);
        return;
    }

    if (plg_prefix(m.command, "toast:")) {
        char esc[1024], req[1280], resp[256];
        plg_json_escape(m.command + 6, esc, sizeof(esc));
        snprintf(req, sizeof(req),
                 "{\"messageType\":0,\"summary\":\"Harmony-NG\",\"messageBody\":\"%s\","
                 "\"imageUri\":\"\",\"actionUrl\":\"\",\"useIconImageUri\":false}",
                 esc);
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_TOAST_SEND, req,
                               resp, sizeof(resp), NULL, NULL, err, sizeof(err)) != 0) {
            printf("[-] %s: Toast failed: %s\n", ID, err);
        } else {
            printf("[+] %s: sent toast to %s\n", ID, m.host);
        }
        return;
    }

    printf("[-] %s: unknown command \"%s\"\n", ID, m.command);
}

static void maintain_conn(ava1_conn_t *c, uint64_t now, int is_pair) {
    if (c->fd < 0) return;
    if (now - c->last_rx_ms > AVA1_DEAD_AFTER_MS) {
        printf("[-] %s: connection to %s timed out\n", ID, c->host);
        if (is_pair) pair_close();
        else sess_close();
        return;
    }
    if (now - c->last_ping_ms >= AVA1_PING_INTERVAL_MS) {
        if (ava1_conn_send_ping(c) != 0) {
            if (is_pair) pair_close();
            else sess_close();
            return;
        }
    }
    if (!is_pair && g_idle_timeout_s > 0 &&
        now - c->last_cmd_ms > (uint64_t)g_idle_timeout_s * 1000ULL) {
        printf("[*] %s: closing idle session to %s\n", ID, c->host);
        sess_close();
    }
}

int main(int argc, char **argv) {
    char sock_path[128];
    int sfd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (sfd < 0) return 1;

    g_data_dir = plg_data_dir(ID);
    ava1_conn_init(&g_sess);
    ava1_conn_init(&g_pair.conn);
    if (ava1_load_or_create_identity(g_data_dir, &g_id) != 0) {
        fprintf(stderr, "[-] %s: failed initializing X25519 identity\n", ID);
        close(sfd);
        unlink(sock_path);
        return 1;
    }

    char buf[2048];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (g_pair.active && now > g_pair.until_ms) pair_close();
        if (g_pair.active) maintain_conn(&g_pair.conn, now, 1);
        if (g_sess.fd >= 0) maintain_conn(&g_sess, now, 0);

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = sfd;
        pfds[0].events = POLLIN;
        int tcp_is_pair = 0;
        if (g_pair.active && g_pair.conn.fd >= 0) {
            pfds[1].fd = g_pair.conn.fd;
            pfds[1].events = POLLIN;
            nfds = 2;
            tcp_is_pair = 1;
        } else if (g_sess.fd >= 0) {
            pfds[1].fd = g_sess.fd;
            pfds[1].events = POLLIN;
            nfds = 2;
        }

        int pr = poll(pfds, nfds, nfds > 1 ? 500 : 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nfds > 1 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
            ava1_conn_t *c = tcp_is_pair ? &g_pair.conn : &g_sess;
            if (ava1_conn_poll_rx(c) != 0) {
                if (tcp_is_pair) pair_close();
                else sess_close();
            }
        }
        if (pfds[0].revents & POLLIN) {
            ssize_t n = recv(sfd, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                buf[n] = '\0';
                handle_command(buf);
            }
        }
    }

    pair_close();
    sess_close();
    free(g_apps);
    crypto_wipe(&g_id, sizeof(g_id));
    close(sfd);
    unlink(sock_path);
    return 0;
}
