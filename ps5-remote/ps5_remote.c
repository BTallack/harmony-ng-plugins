/* PS5 Remote Play plugin for Harmony-NG.
 *
 * Controls PlayStation 5 consoles over the local network via Sony's Remote Play
 * protocol (discovery, LAN registration pairing, ctrl channel, Takion UDP +
 * DualSense feedback) and runs a configurable liberation navigation macro.
 *
 * Protocol specification attributed to:
 * - reactor (https://gitlab.com/psreactor/core, AGPL-3.0)
 * - chiaki / chiaki-ng (https://github.com/streetpea/chiaki-ng, AGPL-3.0)
 * Independent C implementation on BearSSL (libbearssl.so.0); no upstream code copied. */
#include "ps5_session.h"
#include <signal.h>

#ifndef PS5_WAKE_POLL_MS
#define PS5_WAKE_POLL_MS    500
#endif
#ifndef PS5_WAKE_TIMEOUT_MS
#define PS5_WAKE_TIMEOUT_MS 15000
#endif
#ifndef PS5_TAP_RELEASE_MS
#define PS5_TAP_RELEASE_MS  50
#endif
#ifndef PS5_HOLD_DEADLINE_MS
#define PS5_HOLD_DEADLINE_MS 750
#endif
#ifndef PS5_MIN_PRESS_MS
#define PS5_MIN_PRESS_MS    40
#endif
#ifndef PS5_DEFAULT_IDLE_S
#define PS5_DEFAULT_IDLE_S  300
#endif
#ifndef PS5_PROBE_TIMEOUT_MS
#define PS5_PROBE_TIMEOUT_MS 700
#endif
#ifndef PS5_PEND_MAX
#define PS5_PEND_MAX        32
#endif
#ifndef PS5_PEND_MAX_GAP_MS
#define PS5_PEND_MAX_GAP_MS 10000
#endif

typedef enum {
    PS5_PEND_NONE = 0,
    PS5_PEND_TAP,
    PS5_PEND_GO_HOME,
    PS5_PEND_POWER_OFF,
    PS5_PEND_TEXT
} ps5_pend_kind_t;

typedef struct {
    ps5_pend_kind_t kind;
    uint32_t btn;
    uint64_t gap_ms;
    char text[512];
} ps5_pending_t;

typedef struct {
    int active;
    char host[128];
    ps5_creds_t creds;
    uint64_t next_poll_ms;
    uint64_t deadline_ms;
} ps5_wake_runner_t;

static volatile sig_atomic_t g_running = 1;
static ps5_session_t g_sess;
static ps5_wake_runner_t g_wake;
static ps5_pending_t g_pend_q[PS5_PEND_MAX];
static int g_pend_head = 0;
static int g_pend_count = 0;
static uint64_t g_pend_last_ms = 0;
static uint64_t g_pend_next_ms = 0;
static plg_msg_t g_connect_reply;
static int g_sock = -1;
static uint32_t g_held_btn = 0;
static int g_held_sent = 0;
static uint64_t g_held_start_ms = 0;
static uint64_t g_held_deadline_ms = 0;
static uint32_t g_tap_btn = 0;
static uint64_t g_tap_release_ms = 0;
static long g_idle_timeout_s = PS5_DEFAULT_IDLE_S;
static int g_sess_port = PS5_SESSION_PORT;
static int g_stream_port = PS5_STREAM_PORT;
static int g_disc_port = PS5_DISCOVERY_PORT;

static void on_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static void clear_pending(void) {
    memset(g_pend_q, 0, sizeof(g_pend_q));
    g_pend_head = 0;
    g_pend_count = 0;
    g_pend_last_ms = 0;
    g_pend_next_ms = 0;
}

static void reply_connect_waiter(int sock, int ok, const char *reason) {
    if (g_connect_reply.id[0]) {
        plg_reply(sock, &g_connect_reply, ok, reason);
        memset(&g_connect_reply, 0, sizeof(g_connect_reply));
    }
}

static void enqueue_pending(ps5_pend_kind_t kind, uint32_t btn, const char *text) {
    uint64_t now = plg_mono_ms();
    uint64_t gap = 0;
    if (g_pend_count > 0 && now >= g_pend_last_ms) {
        gap = now - g_pend_last_ms;
        if (gap > PS5_PEND_MAX_GAP_MS) gap = PS5_PEND_MAX_GAP_MS;
    }
    g_pend_last_ms = now;

    if (g_pend_count >= PS5_PEND_MAX) {
        /* Queue full: drop oldest item so the newest command still runs. */
        printf("[-] %s: command queue full, dropping oldest queued command\n", PS5_PLUGIN_ID);
        g_pend_head = (g_pend_head + 1) % PS5_PEND_MAX;
        g_pend_count--;
    }
    int idx = (g_pend_head + g_pend_count) % PS5_PEND_MAX;
    memset(&g_pend_q[idx], 0, sizeof(g_pend_q[idx]));
    g_pend_q[idx].kind = kind;
    g_pend_q[idx].btn = btn;
    g_pend_q[idx].gap_ms = gap;
    if (text && text[0]) {
        ps5_copy_str(g_pend_q[idx].text, sizeof(g_pend_q[idx].text), text);
    }
    g_pend_count++;
}

static void cancel_tasks(void) {
    memset(&g_wake, 0, sizeof(g_wake));
    clear_pending();
}

static void release_active_keys(void) {
    if (g_held_btn) {
        if (g_held_sent && g_sess.state == PS5_SESS_CONNECTED) {
            (void)ps5_session_set_button(&g_sess, g_held_btn, 0);
        }
        g_held_btn = 0;
        g_held_sent = 0;
        g_held_start_ms = 0;
        g_held_deadline_ms = 0;
    }
    if (g_tap_btn) {
        if (g_sess.state == PS5_SESS_CONNECTED) {
            (void)ps5_session_set_button(&g_sess, g_tap_btn, 0);
        }
        g_tap_btn = 0;
        g_tap_release_ms = 0;
    }
}

static int pair_with_pin_str(const char *host, const char *acct_str, const char *pin_str,
                             const char *login_pin, ps5_creds_t *out, char *err, size_t err_sz) {
    uint8_t acct_bytes[8];
    if (!acct_str || !acct_str[0] || ps5_parse_account_id(acct_str, acct_bytes) != 0) {
        snprintf(err, err_sz, "Missing or invalid PSN Account ID (base64, 0x-hex, or decimal)");
        return -1;
    }

    char clean_pin[16] = "";
    size_t pn = 0;
    for (const char *p = pin_str ? pin_str : ""; *p && pn + 1 < sizeof(clean_pin); p++) {
        if (*p >= '0' && *p <= '9') clean_pin[pn++] = *p;
        else if (*p != ' ' && *p != '\t' && *p != '-') { pn = 99; break; }
    }
    clean_pin[pn < sizeof(clean_pin) ? pn : 0] = '\0';
    if (pn != 8) {
        snprintf(err, err_sz, "PIN must be 8 digits from PS5 Link Device screen");
        return -1;
    }
    uint32_t pin_val = (uint32_t)strtoul(clean_pin, NULL, 10);

    if (ps5_register_console(host, g_sess_port, acct_bytes, pin_val, 8000, out, err, err_sz) != 0) {
        return -1;
    }

    char use_login[16] = "";
    if (login_pin && login_pin[0]) {
        snprintf(use_login, sizeof(use_login), "%s", login_pin);
    } else {
        ps5_creds_t prev;
        if (ps5_load_creds(host, &prev) == 0 && prev.login_pin[0]) {
            snprintf(use_login, sizeof(use_login), "%s", prev.login_pin);
        }
    }
    if (ps5_valid_login_pin(use_login)) {
        memcpy(out->login_pin, use_login, 5);
    }

    if (ps5_save_creds(host, out) != 0) {
        snprintf(err, err_sz, "Failed saving PS5 pairing credentials");
        return -1;
    }
    (void)ps5_save_account_id(host, acct_str);

    char cfg_json[256];
    snprintf(cfg_json, sizeof(cfg_json), "\"regist_key\":\"%s\",\"morning\":\"%s\"",
             out->regist_key, out->morning_hex);
    printf("[+] %s: paired with PS5 %s (%s)\n", PS5_PLUGIN_ID, host,
           out->nickname[0] ? out->nickname : "console");
    plg_status(PS5_PLUGIN_ID, 1, "finish_pair", "done", "Paired with PS5.", cfg_json);
    return 0;
}

static void resolve_account_id(const char *host, const char *msg_acct, char *out, size_t out_sz) {
    out[0] = '\0';
    uint8_t dummy[8];
    if (msg_acct && msg_acct[0]) {
        snprintf(out, out_sz, "%s", msg_acct);
        if (ps5_parse_account_id(out, dummy) == 0) {
            (void)ps5_save_account_id(host, out);
        }
        return;
    }
    if (host && host[0] && ps5_lookup_hub_account_id(host, out, out_sz) == 0) {
        if (ps5_parse_account_id(out, dummy) == 0) {
            (void)ps5_save_account_id(host, out);
        }
        return;
    }
    if (host && host[0]) {
        (void)ps5_load_account_id(host, out, out_sz);
    }
}

static int resolve_creds(const char *host, const char *buf, ps5_creds_t *out, char *err, size_t err_sz) {
    char rk[32] = "", morning[48] = "", login_pin[16] = "", msg_acct[96] = "", acct[96] = "", link_pin[32] = "";
    plg_json_str(buf, "regist_key", rk, sizeof(rk));
    plg_json_str(buf, "morning", morning, sizeof(morning));
    plg_json_str(buf, "login_pin", login_pin, sizeof(login_pin));
    plg_json_str(buf, "account_id", msg_acct, sizeof(msg_acct));
    plg_json_str(buf, "link_pin", link_pin, sizeof(link_pin));

    resolve_account_id(host, msg_acct, acct, sizeof(acct));

    if (rk[0] && morning[0]) {
        return ps5_parse_creds_values(rk, morning, login_pin, out, err, err_sz);
    }

    if (host && host[0] && ps5_load_creds(host, out) == 0) {
        if (login_pin[0]) {
            if (!ps5_valid_login_pin(login_pin)) {
                snprintf(err, err_sz, "login_pin must be 4 digits");
                return -1;
            }
            memcpy(out->login_pin, login_pin, 5);
        }
        return 0;
    }

    if (host && host[0] && link_pin[0]) {
        return pair_with_pin_str(host, acct, link_pin, login_pin, out, err, err_sz);
    }

    snprintf(err, err_sz, "Not paired with PS5 (set link_pin + account_id, run pairing, or set regist_key & morning)");
    return -1;
}

static int session_is_connecting(const ps5_session_t *s) {
    return s->state >= PS5_SESS_WAIT_CTRL && s->state <= PS5_SESS_TK_STREAMINFO;
}

static int session_matches(const ps5_session_t *s, const char *host, const ps5_creds_t *creds) {
    return plg_streq(s->host, host) &&
           strcmp(s->creds.regist_key, creds->regist_key) == 0 &&
           strcmp(s->creds.morning_hex, creds->morning_hex) == 0;
}

/* Returns 1 when already connected, 0 when asynchronous handshake is in progress, -1 on error. */
static int ensure_session_async(const char *host, const ps5_creds_t *creds, char *err, size_t err_sz) {
    if (g_sess.state == PS5_SESS_CONNECTED && session_matches(&g_sess, host, creds)) {
        g_sess.creds = *creds;
        return 1;
    }
    if (session_is_connecting(&g_sess) && session_matches(&g_sess, host, creds)) {
        g_sess.creds = *creds;
        return 0;
    }
    /* A new session replaces the one a Connect may still be waiting on */
    reply_connect_waiter(g_sock, 0, "superseded");
    release_active_keys();
    clear_pending();
    if (ps5_session_open(&g_sess, host, g_sess_port, g_stream_port, creds, 4000, err, err_sz) != 0) {
        return -1;
    }
    return 0;
}

static void exec_pending_item(const ps5_pending_t *p, uint64_t now) {
    if (p->kind == PS5_PEND_TAP && p->btn) {
        (void)ps5_session_set_button(&g_sess, p->btn, 1);
        g_tap_btn = p->btn;
        g_tap_release_ms = now + PS5_TAP_RELEASE_MS;
    } else if (p->kind == PS5_PEND_GO_HOME) {
        if (ps5_session_go_home(&g_sess) != 0) {
            printf("[-] %s: GoHome failed on %s\n", PS5_PLUGIN_ID, g_sess.host);
        }
    } else if (p->kind == PS5_PEND_POWER_OFF) {
        if (ps5_session_goto_bed(&g_sess) == 0) {
            printf("[+] %s: sent goto_bed to %s\n", PS5_PLUGIN_ID, g_sess.host);
            usleep(120000);
        }
        ps5_session_close(&g_sess);
    } else if (p->kind == PS5_PEND_TEXT && p->text[0]) {
        (void)ps5_session_send_text(&g_sess, p->text, 1);
    }
}

static void schedule_next_pending(uint64_t now) {
    if (g_pend_count > 0) {
        g_pend_next_ms = now + g_pend_q[g_pend_head].gap_ms;
    } else {
        g_pend_next_ms = 0;
        g_pend_last_ms = 0;
    }
}

/* A hold that arrived while commands were queued is pressed once the queue has drained */
static void send_deferred_hold(uint64_t now) {
    if (g_sess.state != PS5_SESS_CONNECTED || !g_held_btn || g_held_sent) return;
    if (g_pend_count > 0 || g_tap_btn) return;
    if (now >= g_held_deadline_ms) {
        g_held_btn = 0;
        g_held_deadline_ms = 0;
        return;
    }
    (void)ps5_session_set_button(&g_sess, g_held_btn, 1);
    g_held_sent = 1;
    g_held_start_ms = now;
    g_sess.last_cmd_ms = now;
}

/* The queue waits while a tap or a sent hold is down */
static int pending_queue_blocked(void) {
    return g_tap_btn || (g_held_btn && g_held_sent);
}

static void step_pending_queue(void) {
    if (g_sess.state != PS5_SESS_CONNECTED) return;
    uint64_t now = plg_mono_ms();
    if (g_pend_count == 0) {
        send_deferred_hold(now);
        return;
    }
    if (pending_queue_blocked()) return;
    if (now < g_pend_next_ms) return;

    ps5_pending_t p = g_pend_q[g_pend_head];
    g_pend_head = (g_pend_head + 1) % PS5_PEND_MAX;
    g_pend_count--;
    g_sess.last_cmd_ms = now;
    exec_pending_item(&p, now);
    schedule_next_pending(now);
}

static void flush_pending_on_connect(void) {
    if (g_sess.state != PS5_SESS_CONNECTED) return;
    uint64_t now = plg_mono_ms();
    g_sess.last_cmd_ms = now;

    /* Commands queued during the handshake go first, in order; a hold waits behind them */
    if (g_pend_count == 0) {
        send_deferred_hold(now);
        return;
    }
    if (!pending_queue_blocked()) {
        ps5_pending_t p = g_pend_q[g_pend_head];
        g_pend_head = (g_pend_head + 1) % PS5_PEND_MAX;
        g_pend_count--;
        exec_pending_item(&p, now);
        schedule_next_pending(now);
    }
}

static int probe_port_open(const char *host, int port) {
    if (port <= 0) return 0;
    int fd = plg_tcp_connect(host, port, PS5_PROBE_TIMEOUT_MS);
    if (fd >= 0) {
        close(fd);
        return 1;
    }
    return 0;
}

static void start_power_on(const char *host, const ps5_creds_t *creds) {
    cancel_tasks();
    ps5_disc_info_t info;
    ps5_disc_state_t st = ps5_discover(host, g_disc_port, 350, &info);
    if (st == PS5_DISC_AWAKE) {
        printf("[+] %s: PS5 %s is already awake\n", PS5_PLUGIN_ID, host);
        char err[256];
        if (ensure_session_async(host, creds, err, sizeof(err)) < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        }
        return;
    }

    if (ps5_send_wake(host, g_disc_port, creds->regist_key) != 0) {
        printf("[-] %s: failed sending WAKEUP packets to %s:%d\n", PS5_PLUGIN_ID, host, g_disc_port);
        return;
    }
    printf("[*] %s: sent WAKEUP packets to %s:%d\n", PS5_PLUGIN_ID, host, g_disc_port);

    uint64_t now = plg_mono_ms();
    g_wake.active = 1;
    snprintf(g_wake.host, sizeof(g_wake.host), "%s", host);
    g_wake.creds = *creds;
    g_wake.next_poll_ms = now + PS5_WAKE_POLL_MS;
    g_wake.deadline_ms = now + PS5_WAKE_TIMEOUT_MS;
}

static void step_wake_runner(void) {
    if (!g_wake.active) return;
    uint64_t now = plg_mono_ms();
    if (now < g_wake.next_poll_ms) return;

    ps5_disc_info_t info;
    ps5_disc_state_t st = ps5_discover(g_wake.host, g_disc_port, 250, &info);
    if (st == PS5_DISC_AWAKE) {
        ps5_wake_runner_t w = g_wake;
        memset(&g_wake, 0, sizeof(g_wake));
        printf("[+] %s: PS5 %s woke up\n", PS5_PLUGIN_ID, w.host);
        char err[256];
        if (ensure_session_async(w.host, &w.creds, err, sizeof(err)) < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        }
        return;
    }

    if (now >= g_wake.deadline_ms) {
        printf("[-] %s: PS5 %s did not wake within %d ms\n", PS5_PLUGIN_ID, g_wake.host, PS5_WAKE_TIMEOUT_MS);
        memset(&g_wake, 0, sizeof(g_wake));
        return;
    }
    g_wake.next_poll_ms = plg_mono_ms() + PS5_WAKE_POLL_MS;
}

static void handle_pair(const char *buf, const plg_msg_t *m) {
    if (!m->host[0]) {
        plg_status(PS5_PLUGIN_ID, 0, m->action, "error", "PS5 IP address or hostname is required.", "");
        return;
    }
    char msg_acct[96] = "", acct_str[96] = "";
    plg_json_str(buf, "account_id", msg_acct, sizeof(msg_acct));
    resolve_account_id(m->host, msg_acct, acct_str, sizeof(acct_str));

    if (strcmp(m->action, "start_pair") == 0) {
        uint8_t dummy[8];
        int acct_ok = acct_str[0] && ps5_parse_account_id(acct_str, dummy) == 0;
        const char *prompt = acct_ok
            ? "On PS5 open Settings > System > Remote Play > Link Device and enter the 8-digit PIN."
            : "On PS5 open Settings > System > Remote Play > Link Device and enter <PSN Account ID>:<8-digit PIN> (or set a valid PSN Account ID in device settings first).";
        plg_status(PS5_PLUGIN_ID, 1, "start_pair", "pin", prompt, "");
        return;
    }

    char pin_input[96] = "";
    plg_json_str(buf, "pin", pin_input, sizeof(pin_input));
    if (!pin_input[0]) {
        plg_status(PS5_PLUGIN_ID, 0, "finish_pair", "error", "PIN is required.", "");
        return;
    }

    const char *pin_str = pin_input;
    char *colon = strchr(pin_input, ':');
    if (colon) {
        *colon = '\0';
        snprintf(acct_str, sizeof(acct_str), "%s", pin_input);
        pin_str = colon + 1;
    }

    ps5_creds_t creds;
    char login_pin[16] = "", err[256] = "";
    plg_json_str(buf, "login_pin", login_pin, sizeof(login_pin));
    if (pair_with_pin_str(m->host, acct_str, pin_str, login_pin, &creds, err, sizeof(err)) != 0) {
        plg_status(PS5_PLUGIN_ID, 0, "finish_pair", "error", err, "");
    }
}

static void handle_command(int sock, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.command[0] || m.stale) return;

    if (plg_streq(m.command, "pair")) {
        handle_pair(buf, &m);
        return;
    }
    if (!m.host[0]) {
        printf("[-] %s: command \"%s\" missing host\n", PS5_PLUGIN_ID, m.command);
        if (plg_streq(m.command, "Connect")) {
            plg_reply(sock, &m, 0, "missing host");
        }
        return;
    }

    long idle_s = plg_json_int(buf, "idle_timeout_s", PS5_DEFAULT_IDLE_S);
    g_idle_timeout_s = idle_s < 0 ? 0 : idle_s;
    long probe_port = plg_json_int(buf, "probe_port", 9021);

    if (plg_streq(m.command, "PortCheck")) {
        if (!plg_once(&m)) return;
        if (probe_port > 0 && probe_port_open(m.host, (int)probe_port)) {
            printf("[+] %s: port %ld already open on %s (skipping sequence)\n",
                   PS5_PLUGIN_ID, probe_port, m.host);
            plg_reply(sock, &m, 0, "already_liberated");
        } else {
            plg_reply(sock, &m, 1, NULL);
        }
        return;
    }

    if (plg_streq(m.command, "Liberate")) {
        if (plg_once(&m)) {
            printf("[*] %s: Liberate is now a Hub device sequence; add PortCheck and Liberate (or LiberateMedia2) from optional_commands\n",
                   PS5_PLUGIN_ID);
        }
        return;
    }

    if (plg_streq(m.command, "Disconnect")) {
        reply_connect_waiter(sock, 0, "disconnected");
        cancel_tasks();
        release_active_keys();
        ps5_session_close(&g_sess);
        return;
    }

    ps5_creds_t creds;
    char err[256];
    if (resolve_creds(m.host, buf, &creds, err, sizeof(err)) != 0) {
        printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        if (plg_streq(m.command, "Connect")) {
            plg_reply(sock, &m, 0, err);
        }
        return;
    }

    if (plg_streq(m.command, "Connect")) {
        if (!plg_once(&m)) return;
        /* Keep the command queue: Connect in the middle of a sequence must not drop its steps */
        memset(&g_wake, 0, sizeof(g_wake));
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            plg_reply(sock, &m, 0, err);
        } else if (sret > 0) {
            plg_reply(sock, &m, 1, NULL);
        } else {
            reply_connect_waiter(sock, 0, "superseded");
            if (m.id[0]) g_connect_reply = m;
        }
        return;
    }

    if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "Wake")) {
        if (plg_once(&m)) {
            reply_connect_waiter(sock, 0, "cancelled");
            start_power_on(m.host, &creds);
        }
        return;
    }

    if (plg_streq(m.command, "PowerOff") || plg_streq(m.command, "Rest") || plg_streq(m.command, "Standby")) {
        if (!plg_once(&m)) return;
        reply_connect_waiter(sock, 0, "cancelled");
        cancel_tasks();
        release_active_keys();
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: PowerOff connect failed: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0) {
            enqueue_pending(PS5_PEND_POWER_OFF, 0, NULL);
            return;
        }
        if (ps5_session_goto_bed(&g_sess) == 0) {
            printf("[+] %s: sent goto_bed to %s\n", PS5_PLUGIN_ID, m.host);
            usleep(120000);
        }
        ps5_session_close(&g_sess);
        return;
    }

    if (plg_streq(m.command, "PowerToggle")) {
        if (!plg_once(&m)) return;
        reply_connect_waiter(sock, 0, "cancelled");
        ps5_disc_info_t info;
        if (ps5_discover(m.host, g_disc_port, 350, &info) == PS5_DISC_AWAKE) {
            cancel_tasks();
            release_active_keys();
            int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
            if (sret == 0) {
                enqueue_pending(PS5_PEND_POWER_OFF, 0, NULL);
            } else if (sret > 0) {
                (void)ps5_session_goto_bed(&g_sess);
                usleep(120000);
                ps5_session_close(&g_sess);
            }
        } else {
            start_power_on(m.host, &creds);
        }
        return;
    }

    if (plg_streq(m.command, "GoHome") || plg_streq(m.command, "Home")) {
        if (!plg_once(&m)) return;
        memset(&g_wake, 0, sizeof(g_wake));
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0 || g_pend_count > 0) {
            enqueue_pending(PS5_PEND_GO_HOME, 0, NULL);
            return;
        }
        if (ps5_session_go_home(&g_sess) != 0) {
            printf("[-] %s: GoHome failed on %s\n", PS5_PLUGIN_ID, m.host);
        }
        return;
    }

    if (plg_prefix(m.command, "text:")) {
        if (!plg_once(&m)) return;
        memset(&g_wake, 0, sizeof(g_wake));
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0 || g_pend_count > 0) {
            enqueue_pending(PS5_PEND_TEXT, 0, m.command + 5);
            return;
        }
        (void)ps5_session_send_text(&g_sess, m.command + 5, 1);
        return;
    }

    uint32_t btn = ps5_parse_button(m.command);
    if (!btn) {
        printf("[-] %s: unknown command \"%s\"\n", PS5_PLUGIN_ID, m.command);
        return;
    }

    if (m.is_release && g_sess.state != PS5_SESS_CONNECTED && !session_is_connecting(&g_sess)) {
        if (g_held_btn == btn) {
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = 0;
        }
        return;
    }

    int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
    if (sret < 0) {
        printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        return;
    }

    uint64_t now = plg_mono_ms();
    if (sret == 0) {
        /* Handshake in progress: track press/hold/release or queue a crisp tap once ready. */
        if (m.is_press) {
            g_held_btn = btn;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
        } else if (m.is_repeat) {
            if (g_held_btn == btn) {
                g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
            } else {
                g_held_btn = btn;
                g_held_sent = 0;
                g_held_start_ms = 0;
                g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
            }
        } else if (m.is_release) {
            if (g_held_btn == btn) {
                g_held_btn = 0;
                g_held_sent = 0;
                g_held_deadline_ms = 0;
                enqueue_pending(PS5_PEND_TAP, btn, NULL);
            }
        } else {
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_deadline_ms = 0;
            enqueue_pending(PS5_PEND_TAP, btn, NULL);
        }
        return;
    }

    g_sess.last_cmd_ms = now;
    if ((m.is_press || m.is_repeat) && g_pend_count > 0) {
        /* Commands are still queued: the hold waits for them (send_deferred_hold) */
        if (g_held_btn != btn) {
            if (g_held_btn && g_held_sent) (void)ps5_session_set_button(&g_sess, g_held_btn, 0);
            g_held_btn = btn;
            g_held_sent = 0;
            g_held_start_ms = 0;
        }
        g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
    } else if (m.is_release && g_held_btn == btn && !g_held_sent) {
        /* Released before the queue drained: it becomes a tap behind the queued commands */
        g_held_btn = 0;
        g_held_deadline_ms = 0;
        enqueue_pending(PS5_PEND_TAP, btn, NULL);
    } else if (m.is_press) {
        release_active_keys();
        (void)ps5_session_set_button(&g_sess, btn, 1);
        g_held_btn = btn;
        g_held_sent = 1;
        g_held_start_ms = now;
        g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
    } else if (m.is_repeat) {
        if (g_held_btn == btn) {
            g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
        } else {
            release_active_keys();
            (void)ps5_session_set_button(&g_sess, btn, 1);
            g_held_btn = btn;
            g_held_sent = 1;
            g_held_start_ms = now;
            g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
        }
    } else if (m.is_release) {
        if (g_held_btn == btn) {
            uint64_t held_ms = (g_held_start_ms && now >= g_held_start_ms) ? (now - g_held_start_ms) : PS5_MIN_PRESS_MS;
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_deadline_ms = 0;
            if (held_ms < PS5_MIN_PRESS_MS) {
                g_tap_btn = btn;
                g_tap_release_ms = g_held_start_ms + PS5_MIN_PRESS_MS;
            } else {
                (void)ps5_session_set_button(&g_sess, btn, 0);
            }
            g_held_start_ms = 0;
        }
    } else if (g_pend_count > 0) {
        enqueue_pending(PS5_PEND_TAP, btn, NULL);
    } else {
        /* Tap: release any prior tap/hold, press now, schedule release in PS5_TAP_RELEASE_MS */
        release_active_keys();
        (void)ps5_session_set_button(&g_sess, btn, 1);
        g_tap_btn = btn;
        g_tap_release_ms = now + PS5_TAP_RELEASE_MS;
    }
}

static int next_loop_timeout_ms(void) {
    int timeout = 500;
    uint64_t now = plg_mono_ms();

    int st = ps5_session_next_timeout_ms(&g_sess);
    if (st >= 0 && st < timeout) timeout = st;

    if (g_held_btn) {
        int rem = g_held_deadline_ms > now ? (int)(g_held_deadline_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_tap_btn) {
        int rem = g_tap_release_ms > now ? (int)(g_tap_release_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_wake.active) {
        int rem = g_wake.next_poll_ms > now ? (int)(g_wake.next_poll_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_sess.state == PS5_SESS_CONNECTED && g_pend_count > 0 && !pending_queue_blocked()) {
        int rem = g_pend_next_ms > now ? (int)(g_pend_next_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    return timeout < 0 ? 0 : timeout;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    ps5_session_init(&g_sess);
    char sock_path[256];
    int sock = plg_open(argc, argv, PS5_PLUGIN_ID, sock_path, sizeof(sock_path));
    g_sock = sock;
    if (sock < 0) return 1;

    char buf[2048];
    while (g_running) {
        struct pollfd pfds[3];
        int nfds = 0;
        int sock_i = nfds;
        pfds[nfds++] = (struct pollfd){ .fd = sock, .events = POLLIN };
        int ctrl_i = -1, udp_i = -1;
        if (g_sess.ctrl_fd >= 0) { ctrl_i = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_sess.ctrl_fd, .events = POLLIN }; }
        if (g_sess.udp_fd >= 0)  { udp_i  = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_sess.udp_fd,  .events = POLLIN }; }

        int wait_ms = next_loop_timeout_ms();
        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pr > 0 && (pfds[sock_i].revents & POLLIN)) {
            for (int iter = 0; iter < 32 && g_running; iter++) {
                ssize_t rn = recv(sock, buf, sizeof(buf) - 1, MSG_DONTWAIT);
                if (rn < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                buf[rn] = '\0';
                handle_command(sock, buf);
            }
        }
        (void)ctrl_i;
        (void)udp_i;

        ps5_sess_state_t prev_state = g_sess.state;
        ps5_session_pump(&g_sess);
        if (prev_state != PS5_SESS_CONNECTED && g_sess.state == PS5_SESS_CONNECTED) {
            printf("[+] %s: Remote Play session connected to %s\n", PS5_PLUGIN_ID, g_sess.host);
            reply_connect_waiter(sock, 1, NULL);
            flush_pending_on_connect();
        }
        if (g_sess.state == PS5_SESS_ERROR) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, g_sess.last_err);
            reply_connect_waiter(sock, 0, g_sess.last_err[0] ? g_sess.last_err : "connect_failed");
            cancel_tasks();
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = 0;
            g_tap_btn = 0;
            ps5_session_close(&g_sess);
        }

        uint64_t now = plg_mono_ms();
        if (g_tap_btn && now >= g_tap_release_ms) {
            if (g_sess.state == PS5_SESS_CONNECTED) {
                (void)ps5_session_set_button(&g_sess, g_tap_btn, 0);
            }
            g_tap_btn = 0;
            g_tap_release_ms = 0;
        }
        if (g_held_btn && now >= g_held_deadline_ms) {
            if (g_held_sent && g_sess.state == PS5_SESS_CONNECTED) {
                (void)ps5_session_set_button(&g_sess, g_held_btn, 0);
            }
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = 0;
        }

        step_pending_queue();
        step_wake_runner();

        if (g_idle_timeout_s > 0 && g_sess.state == PS5_SESS_CONNECTED &&
            !g_held_btn && !g_tap_btn && !g_pend_count && !g_wake.active &&
            now >= g_sess.last_cmd_ms + (uint64_t)g_idle_timeout_s * 1000ULL) {
            printf("[*] %s: closing idle session to %s\n", PS5_PLUGIN_ID, g_sess.host);
            ps5_session_close(&g_sess);
        }
    }

    release_active_keys();
    ps5_session_close(&g_sess);
    unlink(sock_path);
    return 0;
}
