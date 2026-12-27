/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 pimw1
 * The JSON reader below is from onkyo-eiscp/onkyo_eiscp.c (by rylos), under this repository's LICENSE. */
/* Harmony-NG plugin: Sony BRAVIA Theatre Quad (HT-A9M2) over its TCP control port (33336).
 *
 * JSON objects both ways, no authentication. The Quad ends no object with a newline and may join
 * or split them. What a real Quad was measured to do shapes this file:
 *   - "ACK" means the request was read, not that it was carried out. In standby an input request is
 *     acknowledged and ignored. Success is only what a fresh read shows.
 *   - After power on, power reads "off" for about 1.0 s. The Quad puts its input on "tv" during
 *     that time and once more right after it, without a notification, and undoes an input
 *     requested earlier. An input is therefore sent STARTUP_DELAY_MS after a read said "on".
 *   - Input notifications during startup can name an input that is not selected: a notification
 *     only causes a read, its value is not used.
 *   - A request sent while another is unanswered can get lost: one request at a time.
 *   - Nothing says how it behaves on the network during a start after a long standby. From PowerOn
 *     on, a lost answer, an ERR, a refused or a lost connection is therefore no result: the command
 *     and what waits behind it go on over a new connection, up to POWER_ON_MAX_MS after PowerOn began.
 *     An input goes on in the same way for INPUT_PATIENCE_MS after its turn came, and a PowerOff
 *     for POWER_OFF_MAX_MS. A PowerOff is sent again only after a read says that the Quad is on.
 * Nothing here turns the Quad on except the command PowerOn. */
#include "plugin.h"
#include "events.h"
#include <stdarg.h>

#define ID "sony-theatre-quad"
#define DEFAULT_PORT 33336
#define MAX_DEVS 4
#define MAX_INPUTS 32
#define MAX_OPS 8
#define RX_BUF 4096
#define VOLUME_MAX 100
#define DELTA_MAX 5                /* the most volume steps one request makes up for */
#ifndef STARTUP_DELAY_MS
#define STARTUP_DELAY_MS 1000      /* after a read says "on" */
#endif
#ifndef POWER_ON_MAX_MS
#define POWER_ON_MAX_MS 15000      /* a PowerOn not followed by "on" by then has failed */
#endif
#define POWER_ON_RESEND_MS 1500    /* a PowerOn without ACK is sent again no sooner, after a read says "off" */
#define POWER_ON_SENDS 3
#define START_RECONNECT_MS 250     /* between connection attempts while a start is followed */
#define POWER_OFF_MAX_MS 10000     /* all of a PowerOff, over every connection it needs */
#define POWER_OFF_RESEND_MS 1500   /* sent again no sooner, after a read says "on"; "off" shows within 70 ms */
#define POWER_OFF_SENDS 3
#define POWER_OFF_LAST_MS 500      /* not sent in the last part of its time: what it does could not be read */
#define OFF_UNREAD_MS 3000         /* a notified "off" that no read confirms or denies by then: not known */
#define OFF_DOUBT_MS 1500          /* an "off" in doubt so long is told as unknown: with the report gap within 3 s */
#define OFF_FRESH_MS (POLL_MS + 5000) /* and no "off" read longer ago is reported: it is read each POLL_MS */
#define POWER_POLL_MS 100
#define INPUT_CHECK_MS 300         /* the first read after an input request */
#define INPUT_RECHECK_MS 300       /* the second one */
#define INPUT_RECHECK_START_MS 1000 /* the second one after a start */
#define INPUT_PATIENCE_MS 4500     /* an input rides out network faults so long: a failure is told within the Hub's 5 s */
#define INPUT_TRIES 2              /* the request and one retry */
#define VOLUME_CHECK_MS 50
#define VOLUME_CHECKS 4
#define REPLY_MS 1000              /* an answer takes 2 to 60 ms */
#define LOST_MAX 3                 /* so many unanswered in a row: the connection is dropped */
#define CONNECT_TIMEOUT_MS 1500
#define CONNECT_RETRY_MS 3000
#define CONNECT_BACKOFF_MAX_MS 60000
#define LOOKUP_MS 1000
#ifndef POLL_MS
#define POLL_MS 15000
#endif
#define REPORT_INTERVAL_MS 25000
#define REPORT_MIN_GAP_MS 1100
#define RELOAD_MS 60000

#define R_STANDBY "device is in standby"
#define R_LOST "device did not answer"
#define R_STILL_ON "device did not turn off"

enum { F_POWER, F_VOLUME, F_INPUT, F_COUNT };
static const char *const s_feature[F_COUNT] = {"main.power", "main.volumestep", "main.input"};
enum { IN_UNKNOWN = -1, IN_TV, IN_HDMI, IN_OTHER };
static const struct { const char *cmd, *value, *name; } s_inputs[] = {
    {"InputTV", "tv", "TV"},
    {"InputHDMI", "hdmi1", "HDMI"},
};
enum { OP_ON, OP_OFF, OP_INPUT, OP_VOLUME };
enum { ST_GATE, ST_READ, ST_SET, ST_CHECK_POWER, ST_CHECK };
enum { A_LOST = -1, A_REFUSED, A_OK };

/* A command being carried out. The first of a device's queue runs, the others wait: an input
 * sent after PowerOn starts when the Quad is on. */
typedef struct {
    int kind, step;
    plg_msg_t m;              /* for the reply */
    int done;                 /* replied; it leaves the queue when no answer is outstanding */
    int target;               /* the input, or the volume (-1: delta) */
    int delta;
    int started;              /* it waited for a start of the Quad */
    int tries, checks, lost;
    int in_start;             /* a PowerOn that began, or a command queued behind one */
    int resumed;              /* it was carried over to a new connection */
    int look_first;           /* input: sent, and what it did is not known: read before sending again */
    int unread;               /* PowerOff: the last read gave nothing */
    int refused;              /* input, PowerOff: the last request was answered NAK or ERR */
    int acked;                /* PowerOn: the Quad has it, never sent again */
    uint64_t sent_ms;
    uint64_t next_ms, until_ms;
} op_t;

typedef struct {
    char device_id[64], host[128];
    int port, from_file, seen, state_plugin;
    char input_name[2][64];   /* the names of tv and hdmi1 in the device's "inputs", "" not listed */
    int ninputs;
    int sock, connecting;     /* sock: -1 closed; connecting: connect() under way */
    uint64_t connect_until_ms, connect_next_ms;
    int connect_fails;
    char rx[RX_BUF];
    size_t rx_len;
    int req_id;               /* the request without an answer, 0 none */
    int req_feature, req_set, req_op; /* req_op: of the first command, else a status read */
    uint64_t req_ms;
    int next_id, lost;
    int power, volume, input; /* as last read, -1 not known */
    int off_unread;           /* it was on and notified "off", which no read has confirmed: power is 0 for the
                               * commands, so that no input is sent. The reports say 1: still "on", 2: unknown */
    uint64_t off_ms;
    int off_read;             /* power is 0 because a read said so, and nothing since then puts it in doubt */
    uint64_t off_read_ms, doubt_ms; /* when it was read; when the doubt has to be reported, 0 not */
    int req_old;              /* "on" was notified after the unanswered request was sent */
    uint64_t settled_ms;      /* on: from then the input can be trusted and set */
    uint64_t start_until_ms;  /* the end of the time a PowerOn has, for all that waits behind it too */
    int unsettled;            /* on, and that time has not come */
    unsigned want;            /* status reads to do, a bit per feature */
    uint64_t poll_ms, recheck_ms;
    op_t ops[MAX_OPS];
    int nops;
} tquad_t;

static tquad_t s_devs[MAX_DEVS];
static int s_ndevs, s_hub = -1, s_dirty;
static uint64_t s_last_report, s_reload_ms, s_session, s_seq;

/* ---------------------------------------------------------------- commands: the queue */

static void op_reply(op_t *op, int ok, const char *reason) {
    if (op->done) return;
    op->done = 1;
    /* reported again, also unchanged: for a "verified" step only a report later than its command counts */
    s_dirty = 1;
    if (!ok) printf("[-] " ID ": %s failed: %s\n", op->m.command, reason);
    plg_reply(s_hub, &op->m, ok, ok ? NULL : reason);
}

static void op_pop(tquad_t *d) {
    d->nops--;
    memmove(d->ops, d->ops + 1, sizeof(d->ops[0]) * (size_t)d->nops);
}

static void fail_all(tquad_t *d, const char *reason) {
    for (int i = 0; i < d->nops; i++) op_reply(&d->ops[i], 0, reason);
    d->nops = 0;
}

/* What goes wrong on the network is no result yet: while a start is followed, for a PowerOn in its
 * time, and for an input in its own */
static int is_patient(const tquad_t *d, const op_t *op) {
    uint64_t now = plg_mono_ms();
    if (op->in_start && now < d->start_until_ms) return 1;
    if (op->kind == OP_ON || op->kind == OP_OFF) return !op->until_ms || now < op->until_ms;
    if (op->kind == OP_INPUT) return op->until_ms ? now < op->until_ms : !op->in_start;
    return 0;
}

/* The time of the first command begins, with or without a connection, and never again */
static void op_begin(tquad_t *d) {
    op_t *op = d->nops ? &d->ops[0] : NULL;
    uint64_t now = plg_mono_ms();
    if (!op || op->done || op->until_ms) return;
    if (op->kind == OP_ON) {
        d->start_until_ms = op->until_ms = now + POWER_ON_MAX_MS;
        op->in_start = 1;
        /* no connection: the Quad may be on by the time there is one, so read first */
        op->step = d->sock < 0 || d->connecting ? ST_CHECK : ST_SET;
    } else if (op->kind == OP_OFF) {
        op->until_ms = now + POWER_OFF_MAX_MS;
        op->step = d->sock < 0 || d->connecting ? ST_CHECK : ST_SET;
    } else if (op->kind == OP_INPUT) {
        /* behind a PowerOn that used up its time: none left */
        op->until_ms = op->in_start && now >= d->start_until_ms ? now : now + INPUT_PATIENCE_MS;
    }
}

/* The connection is lost, or there is none. A PowerOn, what is queued behind it, a PowerOff and an input start
 * over on the next one, each from a fresh read; the rest fails. */
static void carry_over(tquad_t *d, const char *reason) {
    int n = 0, behind_on = 0;
    for (int i = 0; i < d->nops; i++) {
        op_t *op = &d->ops[i];
        if (op->done) continue;
        if (!is_patient(d, op) && !(behind_on && op->in_start)) {
            op_reply(op, 0, reason);
            continue;
        }
        if (op->kind == OP_ON) behind_on = 1;
        op->resumed = 1;
        op->next_ms = 0;
        op->checks = 0;
        if (op->kind == OP_ON || op->kind == OP_OFF) op->step = ST_CHECK;
        else {
            op->step = ST_GATE;
            if (op->kind == OP_INPUT && op->tries > 0) op->look_first = 1;
        }
        if (n != i) d->ops[n] = *op;
        n++;
    }
    d->nops = n;
}

/* ---------------------------------------------------------------- connection */

static void dev_reset(tquad_t *d, const char *reason) {
    if (d->sock >= 0) close(d->sock);
    if (d->sock >= 0 && !d->connecting) printf("[-] " ID ": %s:%d disconnected: %s\n", d->host, d->port, reason);
    d->sock = -1;
    d->connecting = d->req_id = d->lost = d->unsettled = d->off_unread = d->off_read = 0;
    d->doubt_ms = 0;
    d->rx_len = 0;
    d->want = 0;
    d->recheck_ms = 0;
    d->power = d->volume = d->input = -1;
    s_dirty = 1;
}

/* For good: another address, the device removed, the plugin stopped */
static void dev_close(tquad_t *d, const char *reason) {
    dev_reset(d, reason);
    fail_all(d, reason);
}

static void conn_lost(tquad_t *d, const char *reason) {
    dev_reset(d, reason);
    carry_over(d, reason);
    if (d->nops) d->connect_next_ms = plg_mono_ms() + START_RECONNECT_MS;
}

static void connect_failed(tquad_t *d) {
    uint64_t wait = CONNECT_RETRY_MS;
    for (int i = 0; i < d->connect_fails && wait < CONNECT_BACKOFF_MAX_MS; i++) wait *= 2;
    if (wait > CONNECT_BACKOFF_MAX_MS) wait = CONNECT_BACKOFF_MAX_MS;
    if (d->connect_fails == 0) printf("[-] " ID ": %s:%d does not answer (is External control on?)\n", d->host, d->port);
    if (!d->nops || !d->connect_fails) d->connect_fails++; /* a command's quick attempts do not make later ones rare */
    d->connect_next_ms = plg_mono_ms() + wait;
    conn_lost(d, R_LOST);
}

static void connected(tquad_t *d) {
    d->connecting = 0;
    d->connect_fails = 0;
    d->next_id = 10;
    d->want = (1u << F_POWER) | (1u << F_VOLUME) | (1u << F_INPUT);
    d->poll_ms = plg_mono_ms() + POLL_MS;
    s_dirty = 1;
    printf("[*] " ID ": connected to %s:%d\n", d->host, d->port);
}

static void connect_start(tquad_t *d) {
    if (d->sock >= 0 || !d->host[0]) return;
    char ip[16];
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)d->port);
    if (plg_lookup(d->host, ip, LOOKUP_MS) != 0 || inet_pton(AF_INET, ip, &sin.sin_addr) != 1 ||
        (d->sock = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        connect_failed(d);
        return;
    }
    int one = 1;
    setsockopt(d->sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(d->sock, F_SETFL, fcntl(d->sock, F_GETFL, 0) | O_NONBLOCK);
    d->connecting = 1;
    d->connect_until_ms = plg_mono_ms() + CONNECT_TIMEOUT_MS;
    if (connect(d->sock, (struct sockaddr *)&sin, sizeof(sin)) == 0) connected(d);
    else if (errno != EINPROGRESS) connect_failed(d);
}

/* One request; the caller made sure that none is unanswered. value NULL: a read. */
static void request(tquad_t *d, int feature, const char *value, int is_op) {
    char b[160];
    if (++d->next_id > 60000) d->next_id = 11;
    int n = value ? snprintf(b, sizeof(b), "{\"id\":%d,\"type\":\"set\",\"feature\":\"%s\",\"value\":%s}\n",
                             d->next_id, s_feature[feature], value)
                  : snprintf(b, sizeof(b), "{\"id\":%d,\"type\":\"get\",\"feature\":\"%s\"}\n", d->next_id, s_feature[feature]);
    d->req_id = d->next_id;
    d->req_feature = feature;
    d->req_set = value != NULL;
    d->req_op = is_op;
    d->req_old = 0;
    d->req_ms = plg_mono_ms();
    if (send(d->sock, b, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT) != n) conn_lost(d, "sending failed");
}

/* ---------------------------------------------------------------- what the Quad says */

/* The power, as read */
static void power_is(tquad_t *d, int on) {
    uint64_t now = plg_mono_ms();
    if (!on && d->req_old) {
        /* asked before "on" was notified: that is newer, and power is read again */
        if (d->power == 0) return;
    } else {
        if (d->off_unread || (!on && !d->off_read)) s_dirty = 1;
        d->off_unread = 0;
        d->off_read = !on;
        d->off_read_ms = now;
        d->doubt_ms = 0;
    }
    if (on && d->power != 1) {
        /* just turned on, by whomever, or just connected: the input is not to be trusted yet */
        d->settled_ms = now + STARTUP_DELAY_MS;
        d->unsettled = 1;
        d->input = IN_UNKNOWN;
    }
    if (!on) {
        d->unsettled = 0;
        d->recheck_ms = 0;
        d->input = IN_UNKNOWN; /* what a read gives in standby is not what comes at power on */
    }
    if (d->power != on) s_dirty = 1;
    d->power = on;
}

/* "on" was notified, or a read of the power failed: the "off" read before is not reported any more */
static void off_doubted(tquad_t *d) {
    if (!d->off_read) return;
    d->off_read = 0;
    d->doubt_ms = plg_mono_ms() + OFF_DOUBT_MS;
}

/* "off" was notified: from now on no input is sent, and a read has to tell whether it is true */
static void off_notified(tquad_t *d) {
    d->want |= 1u << F_POWER;
    if (d->power != 1) return;
    d->power = d->unsettled = 0;
    d->recheck_ms = 0;
    d->input = IN_UNKNOWN;
    d->off_unread = 1;
    d->off_ms = plg_mono_ms();
}

static int input_of(const char *v) {
    for (int i = 0; i < 2; i++) if (strcmp(v, s_inputs[i].value) == 0) return i;
    return v[0] ? IN_OTHER : IN_UNKNOWN;
}

/* A value just read. 0 when it is none. */
static int value_read(tquad_t *d, int feature, const char *v) {
    if (feature == F_POWER) {
        if (strcmp(v, "on") != 0 && strcmp(v, "off") != 0) return 0;
        power_is(d, v[1] == 'n');
        return 1;
    }
    if (feature == F_VOLUME) {
        char *end;
        long n = strtol(v, &end, 10);
        if (end == v || *end || n < 0 || n > VOLUME_MAX) return 0;
        if (d->volume != (int)n) s_dirty = 1;
        d->volume = (int)n;
        return 1;
    }
    int in = input_of(v);
    if (in == IN_UNKNOWN) return 0;
    if (d->power == 1 && !d->unsettled && d->input != in) {
        d->input = in;
        s_dirty = 1;
    }
    return 1;
}

static void op_answer(tquad_t *d, op_t *op, int result, const char *v);

static void answer(tquad_t *d, int result, const char *v) {
    int feature = d->req_feature, set = d->req_set, is_op = d->req_op;
    d->req_id = 0;
    if (!set && result == A_OK && !value_read(d, feature, v)) result = A_REFUSED;
    if (!set && feature == F_POWER && result != A_OK) off_doubted(d);
    if (result != A_OK && d->power == 0 && !d->off_read && d->poll_ms > plg_mono_ms() + POLL_MS / 30)
        d->poll_ms = plg_mono_ms() + POLL_MS / 30; /* still to be read, and soon */
    if (is_op && d->nops) op_answer(d, &d->ops[0], result, v);
}

static void message(tquad_t *d, const char *msg) {
    char type[16], feature[48], v[64];
    plg_json_str(msg, "type", type, sizeof(type));
    plg_json_str(msg, "value", v, sizeof(v));
    if (strcmp(type, "notify") == 0) {
        plg_json_str(msg, "feature", feature, sizeof(feature));
        if (strcmp(feature, s_feature[F_POWER]) == 0) {
            if (strcmp(v, "off") == 0) off_notified(d);
            else { /* "on" counts when read, and "off" no longer */
                d->want |= 1u << F_POWER;
                d->req_old = d->req_id != 0;
                off_doubted(d);
            }
        } else if (strcmp(feature, s_feature[F_VOLUME]) == 0) {
            value_read(d, F_VOLUME, v);
        } else if (strcmp(feature, s_feature[F_INPUT]) == 0) {
            d->want |= 1u << F_INPUT;
        }
        return; /* the Quad notifies more features than these */
    }
    if (strcmp(type, "result") != 0 || !d->req_id || plg_json_int(msg, "id", 0) != d->req_id) return;
    d->lost = 0;
    answer(d, !v[0] || strcmp(v, "NAK") == 0 || strcmp(v, "ERR") == 0 || (d->req_set && strcmp(v, "ACK") != 0)
                  ? A_REFUSED : A_OK, v);
}

/* Every whole object in rx, however the Quad joined or split them */
static void parse_rx(tquad_t *d) {
    size_t start = 0, i = 0;
    int depth = 0, str = 0;
    char msg[RX_BUF];
    for (; i < d->rx_len; i++) {
        char c = d->rx[i];
        if (str) {
            if (c == '\\') i++;
            else if (c == '"') str = 0;
        } else if (c == '{') {
            if (depth++ == 0) start = i;
        } else if (depth && c == '"') {
            str = 1;
        } else if (depth && c == '}' && --depth == 0) {
            size_t n = i + 1 - start;
            memcpy(msg, d->rx + start, n);
            msg[n] = '\0';
            message(d, msg);
            if (d->sock < 0) return;
            start = i + 1;
        }
    }
    size_t from = depth ? start : d->rx_len; /* text outside an object is dropped */
    memmove(d->rx, d->rx + from, d->rx_len - from);
    d->rx_len -= from;
}

static void dev_read(tquad_t *d) {
    ssize_t n = recv(d->sock, d->rx + d->rx_len, sizeof(d->rx) - 1 - d->rx_len, MSG_DONTWAIT);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (n <= 0) {
        d->connect_next_ms = plg_mono_ms() + CONNECT_RETRY_MS;
        conn_lost(d, "connection lost");
        return;
    }
    d->rx_len += (size_t)n;
    parse_rx(d);
    if (d->sock >= 0 && d->rx_len >= sizeof(d->rx) - 1) conn_lost(d, "unreadable data");
}

/* ---------------------------------------------------------------- commands: the steps */

static void op_go(op_t *op, int step, int wait_ms) {
    op->step = step;
    op->next_ms = plg_mono_ms() + (uint64_t)wait_ms;
}

/* The next request of the first command. Only called when none is unanswered. */
static void op_run(tquad_t *d, op_t *op) {
    char v[16];
    uint64_t now = plg_mono_ms();
    op_begin(d);
    /* "off" came in after the read that allowed it */
    if (op->kind == OP_INPUT && op->step == ST_SET && (d->power != 1 || d->unsettled)) op->step = ST_GATE;
    switch (op->step) {
    case ST_GATE:
    case ST_CHECK_POWER:
        request(d, F_POWER, NULL, 1);
        break;
    case ST_READ:
        request(d, F_VOLUME, NULL, 1);
        break;
    case ST_CHECK:
        request(d, op->kind == OP_INPUT ? F_INPUT : op->kind == OP_VOLUME ? F_VOLUME : F_POWER, NULL, 1);
        break;
    case ST_SET:
        op->tries++;
        op->checks = 0;
        op->sent_ms = now;
        op->refused = 0;
        if (op->kind == OP_INPUT) {
            snprintf(v, sizeof(v), "\"%s\"", s_inputs[op->target].value);
            request(d, F_INPUT, v, 1);
        } else if (op->kind == OP_VOLUME) {
            snprintf(v, sizeof(v), "%d", op->target);
            request(d, F_VOLUME, v, 1);
        } else {
            request(d, F_POWER, op->kind == OP_ON ? "\"on\"" : "\"off\"", 1);
        }
        break;
    }
}

static void input_retry(op_t *op, const char *reason) {
    if (op->tries < INPUT_TRIES) op_go(op, ST_GATE, 0); /* the power is read again first */
    else op_reply(op, 0, reason);
}

/* The answer to the request of op_run. An ACK is never a success, only a reason to look. */
static void op_answer(tquad_t *d, op_t *op, int result, const char *v) {
    uint64_t now = plg_mono_ms();
    if (op->done) return;
    if (op->step != ST_SET) op->unread = result != A_OK;
    if (result != A_OK && op->step != ST_SET && is_patient(d, op)) {
        if (result == A_LOST) op->lost++;
        op->next_ms = now + POWER_POLL_MS; /* the read is made again until the command's time is up */
        return;
    }
    if (result == A_LOST && op->step != ST_SET) {
        if (++op->lost >= LOST_MAX) op_reply(op, 0, R_LOST);
        return; /* the read is made again */
    }
    if (result == A_REFUSED && op->step != ST_SET) {
        op_reply(op, 0, "device refused the status request");
        return;
    }
    switch (op->step) {
    case ST_GATE:
        /* input and volume: a Quad in standby acknowledges and ignores them */
        if (d->power != 1) {
            op_reply(op, 0, R_STANDBY);
        } else if (d->unsettled) {
            op->started = 1;
            op->next_ms = d->settled_ms;
        } else if (op->look_first) {
            op->look_first = 0;
            op_go(op, ST_CHECK, 0);
        } else {
            op_go(op, op->kind == OP_VOLUME && op->target < 0 ? ST_READ : ST_SET, 0);
        }
        return;
    case ST_READ:
        op->target = d->volume + op->delta;
        if (op->target < 0) op->target = 0;
        if (op->target > VOLUME_MAX) op->target = VOLUME_MAX;
        op_go(op, ST_SET, 0);
        return;
    case ST_SET:
        if (op->kind == OP_INPUT) {
            if (result == A_REFUSED) { /* it may have been carried out all the same */
                op->refused = op->look_first = 1;
                op_go(op, ST_GATE, INPUT_CHECK_MS);
            } else op_go(op, ST_CHECK_POWER, INPUT_CHECK_MS); /* a lost answer: see what it did */
        } else if (result == A_REFUSED && op->kind == OP_OFF) { /* it may have been carried out all the same */
            op->refused = 1;
            op_go(op, ST_CHECK, POWER_POLL_MS);
        } else if (result == A_REFUSED && (op->kind != OP_ON || op->tries == 1)) {
            op_reply(op, 0, "device refused the command");
        } else {
            op->acked = result != A_LOST; /* a second PowerOn refused: the first may be under way */
            op_go(op, ST_CHECK, op->kind == OP_VOLUME ? 0 : POWER_POLL_MS);
        }
        return;
    case ST_CHECK_POWER:
        if (d->power != 1) op_reply(op, 0, R_STANDBY);
        else if (d->unsettled) input_retry(op, "device restarted"); /* off and on in between */
        else op_go(op, ST_CHECK, 0);
        return;
    case ST_CHECK:
        if (op->kind == OP_INPUT) {
            if (input_of(v) != op->target) input_retry(op, op->refused ? "device refused the input" : "device did not keep the input");
            else if (++op->checks >= 2) op_reply(op, 1, NULL);
            else op_go(op, ST_CHECK_POWER, op->started ? INPUT_RECHECK_START_MS : INPUT_RECHECK_MS);
        } else if (op->kind == OP_VOLUME) {
            if (d->volume == op->target) op_reply(op, 1, NULL);
            else if (++op->checks >= VOLUME_CHECKS) op_reply(op, 0, "volume did not change");
            else op_go(op, ST_CHECK, VOLUME_CHECK_MS);
        } else {
            if (op->kind == OP_OFF && d->power == 0 && !d->off_read) op_go(op, ST_CHECK, 0); /* older than an "on" */
            else if (op->kind == OP_OFF && d->power == 0) {
                /* a PowerOff right behind it wants what was just read. What waited in between it cancelled */
                for (; op < d->ops + d->nops && (op->done || op->kind == OP_OFF); op++) op_reply(op, 1, NULL);
            } else if (d->power == (op->kind == OP_ON)) op_reply(op, 1, NULL);
            else if (now >= op->until_ms) op_reply(op, 0, op->kind == OP_ON ? "device did not turn on" : R_STILL_ON);
            else if (op->kind == OP_OFF && (!op->tries || now - op->sent_ms >= POWER_OFF_RESEND_MS)) {
                /* a fresh read says on, long enough after the last request */
                if (op->tries >= POWER_OFF_SENDS) op_reply(op, 0, op->refused ? "device refused the command" : R_STILL_ON);
                else if (op->until_ms - now > POWER_OFF_LAST_MS) op_go(op, ST_SET, 0);
                else op_go(op, ST_CHECK, POWER_POLL_MS);
            }
            else if (op->kind == OP_ON && !op->acked && op->tries < POWER_ON_SENDS &&
                     (!op->tries || now - op->sent_ms >= POWER_ON_RESEND_MS))
                op_go(op, ST_SET, 0); /* not sent yet, or never acknowledged, and a fresh read says off */
            else op_go(op, ST_CHECK, POWER_POLL_MS);
        }
        return;
    }
}

static int is_cancellable(const op_t *op) {
    return !op->done && (op->kind == OP_INPUT || op->kind == OP_VOLUME);
}

static void add_op(tquad_t *d, const plg_msg_t *m, int kind, int target, int delta) {
    if (m->is_repeat && kind == OP_VOLUME && d->nops) {
        /* a held key: a step that waits takes the repeats up to DELTA_MAX, one that is under way
         * gets one step behind it, and the rest are left out */
        op_t *last = &d->ops[d->nops - 1];
        if (last->kind == OP_VOLUME && !last->done && last->target < 0 && last->step == ST_GATE) {
            if (!last->started && abs(last->delta + delta) <= DELTA_MAX) last->delta += delta;
            return;
        }
        if (d->nops > 1 || last->kind != OP_VOLUME) return;
    }
    int in_start = 0, behind_off = 0;
    for (int i = 0; i < d->nops; i++) {
        op_t *o = &d->ops[i];
        if (!o->done && (o->in_start || o->kind == OP_ON)) in_start = 1;
        if (!o->done && (o->kind == OP_ON || o->kind == OP_OFF)) behind_off = o->kind == OP_OFF;
        if (!is_cancellable(o)) continue;
        if (kind == OP_OFF) op_reply(o, 0, "cancelled by PowerOff");
        else if (kind == OP_INPUT && o->kind == OP_INPUT && o->target != target) op_reply(o, 0, "replaced by a later input");
    }
    if (kind == OP_OFF) {
        /* what it cancelled makes room for it. The first stays while its answer is outstanding */
        int n = 0;
        for (int i = 0; i < d->nops; i++)
            if (!d->ops[i].done || (i == 0 && d->req_id)) d->ops[n++] = d->ops[i];
        d->nops = n;
    }
    op_t op;
    memset(&op, 0, sizeof(op));
    op.kind = kind;
    op.m = *m;
    op.target = target;
    op.delta = delta;
    op.in_start = in_start;
    if (kind == OP_OFF && behind_off) {
        /* sent again by the Hub or a person while the first is under way: it looks at what that one did
         * before it sends anything, and its time runs from now, not from the end of the first */
        op.step = ST_CHECK;
        op.until_ms = plg_mono_ms() + POWER_OFF_MAX_MS;
    }
    if (d->nops >= MAX_OPS) {
        op_reply(&op, 0, "too many commands waiting");
        return;
    }
    d->ops[d->nops++] = op;
    connect_start(d); /* without a connection: now, whatever the retry interval; a failure is for carry_over */
}

static void dev_command(tquad_t *d, const plg_msg_t *m) {
    const char *c = m->command;
    int up = plg_streq(c, "VolumeUp");
    if (up || plg_streq(c, "VolumeDown")) {
        if (!m->is_release && !m->stale) add_op(d, m, OP_VOLUME, -1, up ? 1 : -1);
        return;
    }
    if (!plg_once(m)) return;
    if (plg_streq(c, "PowerOn")) add_op(d, m, OP_ON, 0, 0);
    else if (plg_streq(c, "PowerOff")) add_op(d, m, OP_OFF, 0, 0);
    else if (plg_streq(c, "InputTV")) add_op(d, m, OP_INPUT, IN_TV, 0);
    else if (plg_streq(c, "InputHDMI")) add_op(d, m, OP_INPUT, IN_HDMI, 0);
    else if (plg_streq(c, "Volume")) {
        if (m->value < 0 || m->value > VOLUME_MAX) plg_reply(s_hub, m, 0, "volume out of range");
        else add_op(d, m, OP_VOLUME, (int)m->value, 0);
    } else {
        printf("[-] " ID ": unknown command '%s'\n", c);
        plg_reply(s_hub, m, 0, "unknown command");
    }
}

/* ---------------------------------------------------------------- one device, each round */

/* The time of the first command is up, also when nothing answers or no connection can be made */
static void op_expired(tquad_t *d, uint64_t now) {
    int offline = d->sock < 0 || d->connecting;
    while (d->nops) {
        op_t *op = &d->ops[0];
        if (offline) op_begin(d);
        if (op->kind == OP_ON && op->until_ms && now >= op->until_ms)
            op_reply(op, 0, d->power == 0 ? "device did not turn on" : R_LOST);
        else if (op->kind == OP_OFF && op->until_ms && now >= op->until_ms)
            op_reply(op, 0, d->power == 1 && !op->unread ? R_STILL_ON : R_LOST);
        else if (offline && (op->resumed || op->kind == OP_INPUT) && !is_patient(d, op)) op_reply(op, 0, R_LOST);
        if (!op->done || d->req_id) return;
        op_pop(d);
    }
}

static void dev_tick(tquad_t *d) {
    uint64_t now = plg_mono_ms();
    op_expired(d, now);
    if (d->sock < 0) {
        if (d->host[0] && now >= d->connect_next_ms) connect_start(d);
        return;
    }
    if (d->connecting) {
        if (now >= d->connect_until_ms) connect_failed(d);
        return;
    }
    if (d->req_id && now - d->req_ms >= REPLY_MS) {
        printf("[-] " ID ": no answer about %s\n", s_feature[d->req_feature]);
        if (!d->req_op && !d->req_set) d->want |= 1u << d->req_feature;
        /* an unanswered PowerOn or PowerOff: the connection may be dead since long, a new one tells soonest */
        int power_set = d->req_op && d->req_set && d->nops && !d->ops[0].done &&
                        (d->ops[0].kind == OP_ON || d->ops[0].kind == OP_OFF);
        if (++d->lost >= LOST_MAX || power_set) {
            d->connect_next_ms = now + CONNECT_RETRY_MS;
            conn_lost(d, R_LOST);
            return;
        }
        answer(d, A_LOST, "");
    }
    if (d->off_unread == 1 && now - d->off_ms >= OFF_UNREAD_MS) {
        d->off_unread = 2;
        s_dirty = 1;
    }
    if (d->doubt_ms && now >= d->doubt_ms) {
        d->doubt_ms = 0;
        s_dirty = 1;
    }
    if (d->unsettled && now >= d->settled_ms) {
        d->unsettled = 0;
        d->want |= 1u << F_INPUT;
        d->recheck_ms = now + STARTUP_DELAY_MS;
        s_dirty = 1;
    }
    if (d->recheck_ms && now >= d->recheck_ms) {
        d->recheck_ms = 0;
        d->want |= 1u << F_INPUT;
    }
    if (now >= d->poll_ms) {
        d->poll_ms = now + POLL_MS;
        d->want |= (1u << F_POWER) | (1u << F_VOLUME) | (1u << F_INPUT);
    }
    if (d->req_id) return;
    while (d->nops && d->ops[0].done) op_pop(d);
    if (d->nops && now >= d->ops[0].next_ms) {
        op_run(d, &d->ops[0]);
        return;
    }
    for (int f = 0; f < F_COUNT; f++) {
        if (!(d->want & (1u << f))) continue;
        d->want &= ~(1u << f);
        if (f == F_INPUT && (d->power != 1 || d->unsettled)) continue; /* read when it settled */
        request(d, f, NULL, 0);
        return;
    }
}

/* ms until dev_tick has something to do */
static int dev_wait(const tquad_t *d) {
    uint64_t now = plg_mono_ms(), at = now + 250;
    if (d->sock < 0 || d->connecting) return 100;
    if (d->unsettled && d->settled_ms < at) at = d->settled_ms;
    if (!d->req_id) {
        if (d->want || (d->nops && d->ops[0].done)) return 0;
        if (d->nops && d->ops[0].next_ms < at) at = d->ops[0].next_ms;
    }
    return at > now ? (int)(at - now) : 0;
}

/* ---------------------------------------------------------------- devices.json */

/* JSON reader, unchanged from onkyo-eiscp/onkyo_eiscp.c (by rylos) */
typedef struct { const char *p; } jcur;

PLG_FN void j_ws(jcur *j) {
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n') j->p++;
}

PLG_FN void j_put(char *out, size_t out_sz, size_t *o, unsigned char c) {
    if (out && *o + 1 < out_sz) out[(*o)++] = (char)c;
}

PLG_FN int j_str(jcur *j, char *out, size_t out_sz) {
    j_ws(j);
    if (*j->p != '"') return -1;
    j->p++;
    size_t o = 0;
    while (*j->p && *j->p != '"') {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '\\' && *j->p) {
            char esc = *j->p++;
            switch (esc) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u': {
                    unsigned cp = 0;
                    for (int k = 0; k < 4; k++) {
                        char h = *j->p;
                        int v = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 :
                                h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                        if (v < 0) break;
                        cp = cp * 16 + (unsigned)v;
                        j->p++;
                    }
                    if (cp < 0x80) j_put(out, out_sz, &o, (unsigned char)cp);
                    else if (cp < 0x800) {
                        j_put(out, out_sz, &o, (unsigned char)(0xc0 | (cp >> 6)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | (cp & 0x3f)));
                    } else {
                        j_put(out, out_sz, &o, (unsigned char)(0xe0 | (cp >> 12)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | ((cp >> 6) & 0x3f)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | (cp & 0x3f)));
                    }
                    continue;
                }
                default: c = (unsigned char)esc; break;
            }
        }
        j_put(out, out_sz, &o, c);
    }
    if (*j->p != '"') return -1;
    j->p++;
    if (out && out_sz) out[o] = '\0';
    return 0;
}

PLG_FN int j_skip_value(jcur *j);

PLG_FN int j_skip_composite(jcur *j, char open, char close) {
    j->p++;
    j_ws(j);
    if (*j->p == close) {
        j->p++;
        return 0;
    }
    for (;;) {
        if (open == '{') {
            if (j_str(j, NULL, 0) != 0) return -1;
            j_ws(j);
            if (*j->p != ':') return -1;
            j->p++;
        }
        if (j_skip_value(j) != 0) return -1;
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == close) {
            j->p++;
            return 0;
        }
        return -1;
    }
}

PLG_FN int j_skip_value(jcur *j) {
    j_ws(j);
    char c = *j->p;
    if (c == '"') return j_str(j, NULL, 0);
    if (c == '{') return j_skip_composite(j, '{', '}');
    if (c == '[') return j_skip_composite(j, '[', ']');
    if (!c) return -1;
    while (*j->p && !strchr(",}] \t\r\n", *j->p)) j->p++;
    return 0;
}

PLG_FN int j_scalar_str(jcur *j, char *out, size_t out_sz) {
    j_ws(j);
    if (*j->p == '"') return j_str(j, out, out_sz);
    const char *s = j->p;
    while (*j->p && !strchr(",}] \t\r\n", *j->p)) j->p++;
    size_t len = (size_t)(j->p - s);
    if (out && out_sz) {
        if (len >= out_sz) len = out_sz - 1;
        memcpy(out, s, len);
        out[len] = '\0';
    }
    return j->p > s ? 0 : -1;
}

PLG_FN int j_int(jcur *j, int *out) {
    j_ws(j);
    if (*j->p == '"') {
        char t[32];
        if (j_str(j, t, sizeof(t)) != 0) return -1;
        *out = atoi(t);
        return 0;
    }
    char *end = NULL;
    long v = strtol(j->p, &end, 10);
    if (!end || end == j->p) return -1;
    j->p = end;
    *out = (int)v;
    return 0;
}

/* 1 and the cursor past it when the next value is null: devices.json holds every Hub
 * device, and a field left null (in any of them) must read as absent, not as malformed */
PLG_FN int j_null(jcur *j) {
    j_ws(j);
    if (strncmp(j->p, "null", 4) != 0 || (j->p[4] && !strchr(",}] \t\r\n", j->p[4]))) return 0;
    j->p += 4;
    return 1;
}

static int parse_config(jcur *j, tquad_t *d) {
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == '}') { j->p++; return 0; }
    for (;;) {
        char key[64];
        if (j_str(j, key, sizeof(key)) != 0) return -1;
        j_ws(j);
        if (*j->p++ != ':') return -1;
        if (strcmp(key, "host") == 0) {
            if (!j_null(j) && j_str(j, d->host, sizeof(d->host)) != 0) return -1;
        } else if (strcmp(key, "port") == 0) {
            if (!j_null(j) && j_int(j, &d->port) != 0) return -1;
        } else if (j_skip_value(j) != 0) return -1;
        j_ws(j);
        char c = *j->p;
        if (c != ',' && c != '}') return -1;
        j->p++;
        if (c == '}') return 0;
    }
}

/* The device's "inputs": [{"name", "command"}]: the Hub takes a reported input under that name only */
static int parse_inputs(jcur *j, tquad_t *d) {
    j_ws(j);
    if (*j->p != '[') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == ']') { j->p++; return 0; }
    for (;;) {
        char name[64] = "", cmd[64] = "";
        j_ws(j);
        if (*j->p != '{') {
            if (j_skip_value(j) != 0) return -1;
        } else {
            j->p++;
            j_ws(j);
            if (*j->p == '}') j->p++;
            else for (;;) {
                char key[64];
                if (j_str(j, key, sizeof(key)) != 0) return -1;
                j_ws(j);
                if (*j->p++ != ':') return -1;
                j_ws(j);
                if (*j->p == '"' && strcmp(key, "name") == 0) { if (j_str(j, name, sizeof(name)) != 0) return -1; }
                else if (*j->p == '"' && strcmp(key, "command") == 0) { if (j_str(j, cmd, sizeof(cmd)) != 0) return -1; }
                else if (j_skip_value(j) != 0) return -1;
                j_ws(j);
                char c = *j->p;
                if (c != ',' && c != '}') return -1;
                j->p++;
                if (c == '}') break;
            }
        }
        if (name[0]) d->ninputs++;
        for (int i = 0; i < 2; i++)
            if (name[0] && !d->input_name[i][0] && plg_streq(cmd, s_inputs[i].cmd)) strcpy(d->input_name[i], name);
        j_ws(j);
        char c = *j->p;
        if (c != ',' && c != ']') return -1;
        j->p++;
        if (c == ']') return 0;
    }
}

static void dev_init(tquad_t *d) {
    memset(d, 0, sizeof(*d));
    d->sock = -1;
    d->port = DEFAULT_PORT;
    d->power = d->volume = d->input = -1;
}

/* 1 a device of this plugin, 0 another one, -1 malformed */
static int parse_device(jcur *j, tquad_t *d) {
    char plugin[64] = "", type[80] = "", source[32] = "";
    dev_init(d);
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == '}') { j->p++; return 0; }
    for (;;) {
        char key[64];
        int r = 0;
        if (j_str(j, key, sizeof(key)) != 0) return -1;
        j_ws(j);
        if (*j->p++ != ':') return -1;
        if (j_null(j)) r = 0;
        else if (strcmp(key, "id") == 0 || strcmp(key, "deviceId") == 0) r = j_scalar_str(j, d->device_id, sizeof(d->device_id));
        else if (strcmp(key, "plugin") == 0) r = j_scalar_str(j, plugin, sizeof(plugin));
        else if (strcmp(key, "type") == 0) r = j_scalar_str(j, type, sizeof(type));
        else if (strcmp(key, "stateSource") == 0) r = j_scalar_str(j, source, sizeof(source));
        else {
            /* another device's config and inputs may have another form: read when they fit */
            jcur s = *j;
            if (strcmp(key, "config") == 0) parse_config(&s, d);
            else if (strcmp(key, "inputs") == 0) parse_inputs(&s, d);
            r = j_skip_value(j);
        }
        if (r != 0) return -1;
        j_ws(j);
        char c = *j->p;
        if (c != ',' && c != '}') return -1;
        j->p++;
        if (c == '}') break;
    }
    if (d->port <= 0 || d->port > 65535) d->port = DEFAULT_PORT;
    d->state_plugin = strcmp(source, "plugin") == 0;
    return strcasecmp(plugin, ID) == 0 || strcasecmp(type, "plugin:" ID) == 0;
}

static tquad_t *dev_find(const char *id) {
    for (int i = 0; i < s_ndevs; i++) if (id[0] && strcmp(s_devs[i].device_id, id) == 0) return &s_devs[i];
    return NULL;
}

static tquad_t *dev_add(const char *id) {
    if (s_ndevs >= MAX_DEVS) return NULL;
    tquad_t *d = &s_devs[s_ndevs++];
    dev_init(d);
    snprintf(d->device_id, sizeof(d->device_id), "%s", id);
    return d;
}

static void dev_from_file(const tquad_t *t) {
    tquad_t *d = dev_find(t->device_id);
    if (!d && !(d = dev_add(t->device_id))) {
        printf("[-] " ID ": more than %d devices, %s left out\n", MAX_DEVS, t->device_id);
        return;
    }
    if (strcmp(d->host, t->host) != 0 || d->port != t->port) {
        if (d->sock >= 0 || d->nops) dev_close(d, "address changed");
        snprintf(d->host, sizeof(d->host), "%s", t->host);
        d->port = t->port;
        d->connect_next_ms = 0;
        d->connect_fails = 0;
    }
    memcpy(d->input_name, t->input_name, sizeof(d->input_name));
    d->ninputs = t->ninputs;
    d->state_plugin = t->state_plugin;
    d->from_file = d->seen = 1;
    s_dirty = 1;
}

static int parse_devices(jcur *j) {
    static tquad_t found[MAX_DEVS];
    int n = 0;
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == '}') j->p++;
    else for (;;) {
        char key[64];
        if (j_str(j, key, sizeof(key)) != 0) return -1;
        j_ws(j);
        if (*j->p++ != ':') return -1;
        j_ws(j);
        if (strcmp(key, "devices") == 0 && *j->p == '[') {
            j->p++;
            j_ws(j);
            if (*j->p == ']') j->p++;
            else for (;;) {
                static tquad_t t;
                int r = parse_device(j, &t);
                if (r < 0) return -1;
                if (r && t.device_id[0] && n < MAX_DEVS) found[n++] = t;
                j_ws(j);
                char c = *j->p;
                if (c != ',' && c != ']') return -1;
                j->p++;
                if (c == ']') break;
            }
        } else if (j_skip_value(j) != 0) return -1;
        j_ws(j);
        char c = *j->p;
        if (c != ',' && c != '}') return -1;
        j->p++;
        if (c == '}') break;
    }
    for (int i = 0; i < s_ndevs; i++) s_devs[i].seen = 0;
    for (int i = 0; i < n; i++) dev_from_file(&found[i]);
    for (int i = s_ndevs - 1; i >= 0; i--) {
        if (!s_devs[i].from_file || s_devs[i].seen) continue;
        dev_close(&s_devs[i], "device removed");
        s_devs[i] = s_devs[--s_ndevs];
    }
    return 0;
}

/* Every device of this plugin (HARMONY_DEVICES_FILE in tests). Skipped while the file is unchanged. */
static void load_devices(void) {
    static struct stat seen;
    static int bad;
    const char *path = getenv("HARMONY_DEVICES_FILE");
    if (!path || !path[0]) path = "/data/harmony/config/devices.json";
    struct stat st;
    FILE *f = fopen(path, "rb");
    if (!f || fstat(fileno(f), &st) != 0 || st.st_size <= 0 || st.st_size > 16 * 1024 * 1024) {
        if (f) fclose(f);
        if (!bad++) printf("[-] " ID ": cannot read %s\n", path);
        return;
    }
    if (st.st_ino == seen.st_ino && st.st_size == seen.st_size && st.st_mtim.tv_sec == seen.st_mtim.tv_sec &&
        st.st_mtim.tv_nsec == seen.st_mtim.tv_nsec) {
        fclose(f);
        return;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    size_t n = buf ? fread(buf, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    if (!buf) return;
    buf[n] = '\0';
    jcur j = {buf};
    if (parse_devices(&j) == 0) {
        seen = st;
        bad = 0;
    } else if (!bad++) printf("[-] " ID ": %s is not a valid devices file\n", path);
    free(buf);
}

/* ---------------------------------------------------------------- state reports */

static size_t add(char *b, size_t sz, size_t pos, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b + pos, sz - pos, fmt, ap);
    va_end(ap);
    return n > 0 && (size_t)n < sz - pos ? pos + (size_t)n : pos;
}

static void report(void) {
    uint64_t now = plg_mono_ms();
    if (s_last_report && now - s_last_report < (s_dirty ? REPORT_MIN_GAP_MS : REPORT_INTERVAL_MS)) return;
    char b[2048], esc[400];
    size_t p = add(b, sizeof(b), 0, "[");
    int count = 0;
    for (int i = 0; i < s_ndevs; i++) {
        tquad_t *d = &s_devs[i];
        if (!d->state_plugin) continue; /* the Hub refuses it */
        /* connected and not read yet: a moment later there is more to say */
        if (d->sock >= 0 && (d->connecting || d->power < 0) && !d->lost) continue;
        /* only a read that still counts reports "off". One notified and not read yet: "on" as before, not for long */
        int power = d->off_unread == 1 ? 1 : d->power;
        if (power == 0 && (!d->off_read || now - d->off_read_ms > OFF_FRESH_MS)) power = -1;
        plg_json_escape(d->device_id, esc, sizeof(esc));
        p = add(b, sizeof(b), p, "%s{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\"", count++ ? "," : "", esc,
                d->sock >= 0 ? "true" : "false", power < 0 ? "unknown" : power ? "on" : "off");
        if (d->volume >= 0) p = add(b, sizeof(b), p, ",\"volume\":%d.%02d", d->volume / 100, d->volume % 100);
        /* null in standby, while starting and for a source that is not in the device's list */
        const char *name = d->input != IN_TV && d->input != IN_HDMI ? "" :
                           d->ninputs ? d->input_name[d->input] : s_inputs[d->input].name;
        plg_json_escape(name, esc, sizeof(esc));
        p = name[0] ? add(b, sizeof(b), p, ",\"input\":\"%s\"}", esc) : add(b, sizeof(b), p, ",\"input\":null}");
    }
    add(b, sizeof(b), p, "]");
    if (count && plg_state_send(s_hub, ID, s_session, ++s_seq, b) != 0) return;
    s_last_report = now;
    s_dirty = 0;
}

/* ---------------------------------------------------------------- main loop */

static void hub_datagram(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) load_devices();
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.command[0] || plg_streq(m.action, "start_pair") || plg_streq(m.action, "finish_pair")) return;
    tquad_t *d = dev_find(m.device_id);
    if (!d) {
        load_devices(); /* a device just made */
        d = dev_find(m.device_id);
    }
    if (!d && m.device_id[0] && m.host[0] && (d = dev_add(m.device_id))) {
        long port = plg_json_int(buf, "port", DEFAULT_PORT);
        snprintf(d->host, sizeof(d->host), "%s", m.host);
        d->port = port > 0 && port <= 65535 ? (int)port : DEFAULT_PORT;
    }
    if (!d || !d->host[0]) plg_reply(s_hub, &m, 0, "no host configured");
    else dev_command(d, &m);
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    s_hub = plg_open(argc, argv, ID, path, sizeof(path));
    if (s_hub < 0) return 1;
    s_session = (uint64_t)time(NULL) * 1000ULL + plg_mono_ms() % 1000ULL;
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (now >= s_reload_ms) {
            s_reload_ms = now + RELOAD_MS;
            load_devices();
        }
        struct pollfd p[1 + MAX_DEVS];
        int wait = 250, n = s_ndevs;
        p[0] = (struct pollfd){ .fd = s_hub, .events = POLLIN };
        for (int i = 0; i < n; i++) {
            dev_tick(&s_devs[i]);
            tquad_t *d = &s_devs[i];
            p[1 + i] = (struct pollfd){ .fd = d->sock, .events = d->connecting ? POLLOUT : POLLIN }; /* -1 is skipped */
            int w = dev_wait(d);
            if (w < wait) wait = w;
        }
        report();
        int r = poll(p, (nfds_t)(1 + n), wait);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0) continue;
        for (int i = 0; i < n; i++) {
            tquad_t *d = &s_devs[i];
            if (!p[1 + i].revents) continue;
            if (!d->connecting) {
                dev_read(d);
                continue;
            }
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(d->sock, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && !err) connected(d);
            else connect_failed(d);
        }
        /* last: a command can close a socket or remove a device polled above */
        for (int i = 0; i < 32 && p[0].revents; i++) {
            ssize_t got = recv(s_hub, buf, sizeof(buf) - 1, MSG_DONTWAIT);
            if (got <= 0) break;
            buf[got] = '\0';
            hub_datagram(buf);
        }
    }
    for (int i = 0; i < s_ndevs; i++) dev_close(&s_devs[i], "plugin stopped");
    close(s_hub);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
