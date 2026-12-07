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
#ifndef PS5_INTER_REPEAT_MS
#define PS5_INTER_REPEAT_MS 150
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
    char text[512];
} ps5_pending_t;

typedef struct {
    int active;
    int settling;
    uint64_t deadline_ms;
    ps5_macro_step_t steps[PS5_MACRO_MAX_STEPS];
    size_t count;
    size_t idx;
    uint8_t rep_idx;
    int sub_state; /* 0=start step, 1=holding btn, 2=inter-repeat gap, 3=post-step wait */
    int probe_port;
    char host[128];
    ps5_creds_t creds;
} ps5_macro_runner_t;

typedef struct {
    int active;
    int and_liberate;
    long settle_wait_s;
    long idle_timeout_s;
    int probe_port;
    char host[128];
    char macro_spec[512];
    ps5_creds_t creds;
    uint64_t next_poll_ms;
    uint64_t deadline_ms;
} ps5_wake_runner_t;

static volatile sig_atomic_t g_running = 1;
static ps5_session_t g_sess;
static ps5_macro_runner_t g_macro;
static ps5_wake_runner_t g_wake;
static ps5_pending_t g_pending;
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
    memset(&g_pending, 0, sizeof(g_pending));
}

static void cancel_tasks(void) {
    memset(&g_macro, 0, sizeof(g_macro));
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
    release_active_keys();
    clear_pending();
    if (ps5_session_open(&g_sess, host, g_sess_port, g_stream_port, creds, 4000, err, err_sz) != 0) {
        return -1;
    }
    return 0;
}

static void flush_pending_on_connect(void) {
    if (g_sess.state != PS5_SESS_CONNECTED) return;
    uint64_t now = plg_mono_ms();
    g_sess.last_cmd_ms = now;

    if (g_held_btn && !g_held_sent) {
        if (now < g_held_deadline_ms) {
            (void)ps5_session_set_button(&g_sess, g_held_btn, 1);
            g_held_sent = 1;
            g_held_start_ms = now;
        } else {
            g_held_btn = 0;
            g_held_deadline_ms = 0;
        }
    }

    ps5_pending_t p = g_pending;
    clear_pending();
    if (p.kind == PS5_PEND_TAP && p.btn) {
        (void)ps5_session_set_button(&g_sess, p.btn, 1);
        g_tap_btn = p.btn;
        g_tap_release_ms = plg_mono_ms() + PS5_TAP_RELEASE_MS;
    } else if (p.kind == PS5_PEND_GO_HOME) {
        if (ps5_session_go_home(&g_sess) != 0) {
            printf("[-] %s: GoHome failed on %s\n", PS5_PLUGIN_ID, g_sess.host);
        }
    } else if (p.kind == PS5_PEND_POWER_OFF) {
        if (ps5_session_goto_bed(&g_sess) == 0) {
            printf("[+] %s: sent goto_bed to %s\n", PS5_PLUGIN_ID, g_sess.host);
            usleep(120000);
        }
        ps5_session_close(&g_sess);
    } else if (p.kind == PS5_PEND_TEXT && p.text[0]) {
        (void)ps5_session_send_text(&g_sess, p.text, 1);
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

static int begin_macro_run(const char *host, const ps5_creds_t *creds, const char *spec,
                           int probe_port, int skip_probe_if_zero, long settle_wait_s) {
    memset(&g_macro, 0, sizeof(g_macro));
    const char *use_spec = (spec && spec[0]) ? spec : PS5_DEFAULT_MACRO;
    if (ps5_parse_macro(use_spec, g_macro.steps, PS5_MACRO_MAX_STEPS, &g_macro.count) != 0) {
        printf("[-] %s: invalid liberation_macro syntax\n", PS5_PLUGIN_ID);
        return -1;
    }
    snprintf(g_macro.host, sizeof(g_macro.host), "%s", host);
    g_macro.creds = *creds;
    g_macro.probe_port = skip_probe_if_zero ? probe_port : probe_port;
    g_macro.active = 1;

    if (settle_wait_s > 0) {
        g_macro.settling = 1;
        g_macro.deadline_ms = plg_mono_ms() + (uint64_t)settle_wait_s * 1000ULL;
        printf("[*] %s: waiting %ld s before liberation check on %s\n", PS5_PLUGIN_ID, settle_wait_s, host);
        return 0;
    }

    if (g_macro.probe_port > 0 && probe_port_open(host, g_macro.probe_port)) {
        printf("[+] %s: liberate skipped (port %d already open on %s)\n",
               PS5_PLUGIN_ID, g_macro.probe_port, host);
        memset(&g_macro, 0, sizeof(g_macro));
        return 0;
    }

    char err[256];
    if (ensure_session_async(host, creds, err, sizeof(err)) < 0) {
        printf("[-] %s: liberate failed: %s\n", PS5_PLUGIN_ID, err);
        memset(&g_macro, 0, sizeof(g_macro));
        return -1;
    }
    return 0;
}

static void step_macro_runner(void) {
    if (!g_macro.active) return;
    uint64_t now = plg_mono_ms();

    if (g_macro.settling) {
        if (now < g_macro.deadline_ms) return;
        g_macro.settling = 0;
        if (g_macro.probe_port > 0 && probe_port_open(g_macro.host, g_macro.probe_port)) {
            printf("[+] %s: liberate skipped (port %d open on %s)\n",
                   PS5_PLUGIN_ID, g_macro.probe_port, g_macro.host);
            memset(&g_macro, 0, sizeof(g_macro));
            return;
        }
        char err[256];
        if (ensure_session_async(g_macro.host, &g_macro.creds, err, sizeof(err)) < 0) {
            printf("[-] %s: liberate failed: %s\n", PS5_PLUGIN_ID, err);
            memset(&g_macro, 0, sizeof(g_macro));
            return;
        }
    }

    if (session_is_connecting(&g_sess)) return;
    if (g_sess.state != PS5_SESS_CONNECTED) {
        printf("[-] %s: session dropped during liberation macro\n", PS5_PLUGIN_ID);
        memset(&g_macro, 0, sizeof(g_macro));
        return;
    }

    while (g_macro.active && g_macro.idx < g_macro.count) {
        now = plg_mono_ms();
        const ps5_macro_step_t *st = &g_macro.steps[g_macro.idx];
        if (g_macro.sub_state == 0) {
            if (st->kind == PS5_STEP_HOME) {
                (void)ps5_session_go_home(&g_sess);
                g_macro.sub_state = 3;
                g_macro.deadline_ms = now + st->wait_ms;
            } else if (st->kind == PS5_STEP_WAIT) {
                g_macro.sub_state = 3;
                g_macro.deadline_ms = now + st->wait_ms;
            } else {
                (void)ps5_session_set_button(&g_sess, st->btn, 1);
                g_macro.sub_state = 1;
                g_macro.deadline_ms = now + st->hold_ms;
            }
            if (now < g_macro.deadline_ms) break;
        } else if (g_macro.sub_state == 1) {
            if (now < g_macro.deadline_ms) break;
            (void)ps5_session_set_button(&g_sess, st->btn, 0);
            g_macro.rep_idx++;
            if (g_macro.rep_idx < st->repeat) {
                g_macro.sub_state = 2;
                g_macro.deadline_ms = now + PS5_INTER_REPEAT_MS;
            } else {
                g_macro.sub_state = 3;
                g_macro.deadline_ms = now + st->wait_ms;
            }
            if (now < g_macro.deadline_ms) break;
        } else if (g_macro.sub_state == 2) {
            if (now < g_macro.deadline_ms) break;
            (void)ps5_session_set_button(&g_sess, st->btn, 1);
            g_macro.sub_state = 1;
            g_macro.deadline_ms = now + st->hold_ms;
            if (now < g_macro.deadline_ms) break;
        } else {
            if (now < g_macro.deadline_ms) break;
            g_macro.idx++;
            g_macro.rep_idx = 0;
            g_macro.sub_state = 0;
        }
    }

    if (g_macro.active && g_macro.idx >= g_macro.count) {
        printf("[+] %s: liberation macro finished on %s\n", PS5_PLUGIN_ID, g_macro.host);
        memset(&g_macro, 0, sizeof(g_macro));
    }
}

static void start_power_on(const char *host, const ps5_creds_t *creds, int and_liberate,
                           const char *macro_spec, int probe_port, long settle_wait_s) {
    cancel_tasks();
    ps5_disc_info_t info;
    ps5_disc_state_t st = ps5_discover(host, g_disc_port, 350, &info);
    if (st == PS5_DISC_AWAKE) {
        printf("[+] %s: PS5 %s is already awake\n", PS5_PLUGIN_ID, host);
        if (and_liberate) {
            (void)begin_macro_run(host, creds, macro_spec, probe_port, 1, 0);
        } else {
            char err[256];
            if (ensure_session_async(host, creds, err, sizeof(err)) < 0) {
                printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            }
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
    g_wake.and_liberate = and_liberate;
    g_wake.settle_wait_s = settle_wait_s < 0 ? 0 : settle_wait_s;
    g_wake.probe_port = probe_port;
    snprintf(g_wake.host, sizeof(g_wake.host), "%s", host);
    snprintf(g_wake.macro_spec, sizeof(g_wake.macro_spec), "%s", macro_spec ? macro_spec : "");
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
        if (w.and_liberate) {
            (void)begin_macro_run(w.host, &w.creds, w.macro_spec, w.probe_port, 1, w.settle_wait_s);
        } else {
            char err[256];
            if (ensure_session_async(w.host, &w.creds, err, sizeof(err)) < 0) {
                printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            }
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

static void handle_command(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.command[0] || m.stale) return;

    if (plg_streq(m.command, "pair")) {
        handle_pair(buf, &m);
        return;
    }
    if (!m.host[0]) {
        printf("[-] %s: command \"%s\" missing host\n", PS5_PLUGIN_ID, m.command);
        return;
    }

    long idle_s = plg_json_int(buf, "idle_timeout_s", PS5_DEFAULT_IDLE_S);
    g_idle_timeout_s = idle_s < 0 ? 0 : idle_s;
    long probe_port = plg_json_int(buf, "probe_port", 9021);
    long settle_wait_s = plg_json_int(buf, "settle_wait_s", 20);
    char macro_spec[512] = "";
    plg_json_str(buf, "liberation_macro", macro_spec, sizeof(macro_spec));

    if (plg_streq(m.command, "Disconnect")) {
        cancel_tasks();
        release_active_keys();
        ps5_session_close(&g_sess);
        return;
    }

    ps5_creds_t creds;
    char err[256];
    if (resolve_creds(m.host, buf, &creds, err, sizeof(err)) != 0) {
        printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        return;
    }

    if (plg_streq(m.command, "Connect")) {
        if (!plg_once(&m)) return;
        cancel_tasks();
        if (ensure_session_async(m.host, &creds, err, sizeof(err)) < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        }
        return;
    }

    if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "Wake")) {
        if (plg_once(&m)) start_power_on(m.host, &creds, 0, NULL, (int)probe_port, settle_wait_s);
        return;
    }

    if (plg_streq(m.command, "PowerOnAndLiberate")) {
        if (plg_once(&m)) start_power_on(m.host, &creds, 1, macro_spec, (int)probe_port, settle_wait_s);
        return;
    }

    if (plg_streq(m.command, "PowerOff") || plg_streq(m.command, "Rest") || plg_streq(m.command, "Standby")) {
        if (!plg_once(&m)) return;
        cancel_tasks();
        release_active_keys();
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: PowerOff connect failed: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0) {
            g_pending.kind = PS5_PEND_POWER_OFF;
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
        ps5_disc_info_t info;
        if (ps5_discover(m.host, g_disc_port, 350, &info) == PS5_DISC_AWAKE) {
            cancel_tasks();
            release_active_keys();
            int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
            if (sret == 0) {
                g_pending.kind = PS5_PEND_POWER_OFF;
            } else if (sret > 0) {
                (void)ps5_session_goto_bed(&g_sess);
                usleep(120000);
                ps5_session_close(&g_sess);
            }
        } else {
            start_power_on(m.host, &creds, 0, NULL, (int)probe_port, settle_wait_s);
        }
        return;
    }

    if (plg_streq(m.command, "Liberate")) {
        if (plg_once(&m)) {
            cancel_tasks();
            release_active_keys();
            (void)begin_macro_run(m.host, &creds, macro_spec, (int)probe_port, 1, 0);
        }
        return;
    }

    if (plg_streq(m.command, "Home") || plg_streq(m.command, "GoHome")) {
        if (!plg_once(&m)) return;
        cancel_tasks();
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0) {
            g_pending.kind = PS5_PEND_GO_HOME;
            return;
        }
        if (ps5_session_go_home(&g_sess) != 0) {
            printf("[-] %s: GoHome failed on %s\n", PS5_PLUGIN_ID, m.host);
        }
        return;
    }

    if (plg_prefix(m.command, "text:")) {
        if (!plg_once(&m)) return;
        cancel_tasks();
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0) {
            g_pending.kind = PS5_PEND_TEXT;
            ps5_copy_str(g_pending.text, sizeof(g_pending.text), m.command + 5);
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
            clear_pending();
            g_held_btn = btn;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
        } else if (m.is_repeat) {
            if (g_held_btn == btn) {
                g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
            } else {
                clear_pending();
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
                g_pending.kind = PS5_PEND_TAP;
                g_pending.btn = btn;
            }
        } else {
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_deadline_ms = 0;
            g_pending.kind = PS5_PEND_TAP;
            g_pending.btn = btn;
        }
        return;
    }

    g_sess.last_cmd_ms = now;
    if (m.is_press) {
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
    if (g_macro.active) {
        int rem = g_macro.deadline_ms > now ? (int)(g_macro.deadline_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_wake.active) {
        int rem = g_wake.next_poll_ms > now ? (int)(g_wake.next_poll_ms - now) : 0;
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
                handle_command(buf);
            }
        }
        (void)ctrl_i;
        (void)udp_i;

        ps5_sess_state_t prev_state = g_sess.state;
        ps5_session_pump(&g_sess);
        if (prev_state != PS5_SESS_CONNECTED && g_sess.state == PS5_SESS_CONNECTED) {
            printf("[+] %s: Remote Play session connected to %s\n", PS5_PLUGIN_ID, g_sess.host);
            flush_pending_on_connect();
        }
        if (g_sess.state == PS5_SESS_ERROR) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, g_sess.last_err);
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

        step_wake_runner();
        step_macro_runner();

        if (g_idle_timeout_s > 0 && g_sess.state == PS5_SESS_CONNECTED &&
            !g_held_btn && !g_tap_btn && !g_macro.active && !g_wake.active &&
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
