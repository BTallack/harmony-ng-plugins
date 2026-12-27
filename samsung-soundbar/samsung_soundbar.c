/* Samsung soundbar (HW-Q900T and other Tizen "NetworkAudio" bars) over the local OCF API:
 * CoAP over DTLS 1.2 with the bar's pre-shared key (ocf_dtls.h), the commands in soundbar.h.
 * One session per bar is kept open. Between keys, every SB_IDLE_MS and soon after a command, the
 * bar's state is read and reported to the Hub; that also finds a dead session before the next key
 * press does, and reopens it. An input command is checked, and sent again until the bar shows it.
 * The bars are those of the Hub's device list (hub_devices.h), and any a command names.
 *
 * The identity and PSK are the bar's OCF credentials (the ones LocalThings uses); they are
 * never logged. */
#include "plugin.h"
#define INV_INPUTS
#include "hub_devices.h"
#include "soundbar.h"

#define ID "samsung-soundbar"
#define DEFAULT_PORT 51879
#ifndef SB_SRC_BASE
#define SB_SRC_BASE 60000   /* source port = this + the bar's last IPv4 octet (LocalThings: 61000) */
#endif
#ifndef SB_IDLE_MS
#define SB_IDLE_MS 25000   /* the Hub wants a report at least every 30 s */
#endif
#ifndef SB_SOON_MS
#define SB_SOON_MS 1500    /* a command's effect is read this long after the last one */
#endif
#define SB_SOON_VOL_MS 5000   /* later after a volume key: the next tap would wait for the read */
#define SB_LATE_MS 3000       /* a volume press that waited longer is dropped: no jump later */
#ifndef SB_INPUT_MS
#define SB_INPUT_MS 1000   /* between checks of a wanted input */
#endif
#define SB_INPUT_SETTLE_MS (2 * SB_INPUT_MS)   /* a starting bar may go back: check once more */
#define SB_INPUT_TRY_MS (15 * SB_INPUT_MS)     /* then give up */
#ifndef SB_RETRY_MS
#define SB_RETRY_MS 30000   /* the idle check's wait while the bar is down */
#endif
#define SB_AGAIN_MS 2000    /* and before that, when no session could be opened */
#define SB_TRIES 3          /* failures in a row that mean the bar is down */
#define SB_LOOKUP_MS 500    /* for the address of a host name */
#define SB_PORT_MS 400      /* for the bar's secure port */
#define SB_RPC_MS 900           /* one request; leaves time to reopen a lost session and ask again */
/* The Hub waits 2 s for the reply to a command (docs/PLUGINS.md, stopOnError), from its ts on. One
 * that waited behind a state read (SB_OPEN_MS at most) still gets SB_REPLY_MIN_MS. */
#define SB_REPLY_MS 1800
#define SB_REPLY_MIN_MS 800
#define SB_OPEN_MS 1000
#define SB_REPORT_GAP_MS 1000   /* the Hub takes one report a second */
#define MAX_BARS 4
#define N_INPUTS (sizeof sb_inputs / sizeof sb_inputs[0] - 1)

typedef struct {
    char dev[64];                /* the Hub's device id, "" for a free slot */
    sb_t sb;
    char host[64];               /* as configured; sb.ip is its address */
    int port;                    /* as configured; sb.port is the one in use, see find_port */
    int have;                    /* a usable configuration has arrived */
    int seen, report;            /* in the Hub's list being read; its state is wanted */
    char names[N_INPUTS][64];    /* what the Hub calls each of sb_inputs, "" for no name */
    uint64_t due, retry_at;      /* when to read the state next, and not before */
    int fails;                   /* failures since the bar last answered */
    int asked;                   /* for its secure port, since the last failure */
    int late;                    /* the last state read got no answer in time; the session is kept */
    int step;                    /* the state is read one resource per pass, so a key waits for one */
    int avail;                   /* what is reported: -1 not read yet, 0 no answer, 1 the rest is known */
    int power, vol, mute;
    char mode[32];
    char want[32];               /* the input the bar should show, "" for none */
    int shown;                   /* it showed it once */
    uint64_t want_at, want_until;
} bar_t;

static bar_t s_bar[MAX_BARS];
static inv_t s_inv = {.fd = -1};
static uint64_t s_session, s_seq, s_sent_at;
static int s_dirty;           /* a report is due */
static char s_pend[4096];     /* a datagram queued_repeats() read past, handled next */
static int s_npend;

static const char *bar_err(const bar_t *b) { return b->sb.c.err ? b->sb.c.err : "failed"; }

/* The command that selects sb_inputs[i], as "InputHDMI1" */
static const char *input_cmd(size_t i) {
    int k;
    for (k = 0; sb_fixed[k][0]; k++)
        if (!strcmp(sb_fixed[k][1], "input") && !strcmp(sb_fixed[k][2], sb_inputs[i])) return sb_fixed[k][0];
    return "Input";
}

static void bar_free(bar_t *b) {
    sb_close(&b->sb);
    memset(b, 0, sizeof *b);
    sb_init(&b->sb);
    b->sb.timeout_ms = SB_RPC_MS;
}

/* The slot of a Hub device, a new one if it has none; NULL when all are taken */
static bar_t *bar_of(const char *dev, int add) {
    bar_t *b, *free_slot = NULL;
    size_t i;
    for (b = s_bar; b < s_bar + MAX_BARS; b++) {
        if (dev[0] && !strcmp(b->dev, dev)) return b;
        if (!b->dev[0] && !free_slot) free_slot = b;
    }
    if (!add || !dev[0] || !free_slot) return NULL;
    b = free_slot;
    bar_free(b);
    snprintf(b->dev, sizeof b->dev, "%s", dev);
    b->avail = -1;
    b->report = 1;
    for (i = 0; i < N_INPUTS; i++) snprintf(b->names[i], sizeof b->names[i], "%s", input_cmd(i) + strlen("Input"));
    return b;
}

static void set_address(bar_t *b, const char *ip) {
    struct in_addr a;
    inet_pton(AF_INET, ip, &a);
    snprintf(b->sb.ip, sizeof b->sb.ip, "%s", ip);
    b->sb.src = SB_SRC_BASE + (int)(ntohl(a.s_addr) & 0xFF);
}

/* Before a bar's requests: a bar that stopped answering may have a new address, and two Hub devices
 * for one bar share its source port, so only one of them has a session at a time */
static void bar_use(bar_t *b) {
    char ip[16];
    bar_t *o;
    if (b->fails && !b->sb.c.up && !plg_lookup(b->host, ip, SB_LOOKUP_MS)) set_address(b, ip);
    for (o = s_bar; o < s_bar + MAX_BARS; o++)
        if (o != b && o->sb.c.up && !strcmp(o->sb.ip, b->sb.ip)) sb_close(&o->sb);
}

/* Takes the config fields of a datagram or of the Hub's list; a change closes the session. 0, or -1 with reason. */
static int configure(bar_t *b, const char *buf, const plg_msg_t *m, const char **reason) {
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
    } else if (strlen(m->host) >= sizeof m->host - 1) {   /* plg_parse may have cut it */
        *reason = "host name too long";
    } else if (port < 1 || port > 65535) {
        *reason = "bad port";
    } else if (!plg_streq(m->host, b->host) || port != b->port || il != b->sb.idlen || kl != b->sb.psklen
               || memcmp(id, b->sb.id, il) || memcmp(key, b->sb.psk, kl)) {
        if (plg_lookup(m->host, ip, SB_LOOKUP_MS) != 0) {
            *reason = "cannot resolve the host";
        } else {
            sb_close(&b->sb);
            b->want[0] = 0;
            b->step = 0;
            b->avail = -1;
            b->fails = b->late = b->asked = 0;
            snprintf(b->host, sizeof b->host, "%s", m->host);
            set_address(b, ip);
            b->port = b->sb.port = port;
            memcpy(b->sb.id, id, il);
            memcpy(b->sb.psk, key, kl);
            b->sb.idlen = il;
            b->sb.psklen = kl;
            b->have = 1;
            b->due = b->retry_at = 0;
            rc = 0;
        }
    } else {
        rc = 0;
    }
    memset(key, 0, sizeof key);
    return rc;
}

/* Counts the repeats of m's key already waiting (a held key the bar answers slower than the remote
 * repeats), so one write covers them all. Stops at the key's release; keeps any other datagram
 * for the main loop. */
static int queued_repeats(int fd, const plg_msg_t *m) {
    char b[sizeof s_pend];
    plg_msg_t q;
    int n = 0;
    while (!s_npend && plg_recv(fd, b, sizeof b, 0) > 0) {
        plg_parse(b, &q);
        int same = plg_streq(q.command, m->command) && !strcmp(q.device_id, m->device_id);
        if (same && q.is_repeat && !q.id[0]) { n += !q.stale; continue; }
        if (same && q.is_release) break;
        memcpy(s_pend, b, sizeof b);
        s_npend = 1;
    }
    return n;
}

/* What a command means for the wanted input. Before it is sent (done 0) one it replaces is dropped:
 * the bar may do a command whose answer is lost, and an input sent again would turn it back on. */
static void note_input(bar_t *b, const char *cmd, int done) {
    int i;
    if (!strcmp(cmd, "PowerOff") || !strcmp(cmd, "PowerToggle")) b->want[0] = 0;
    for (i = 0; sb_fixed[i][0]; i++) {
        if (strcmp(cmd, sb_fixed[i][0]) || strcmp(sb_fixed[i][1], "input")) continue;
        b->want[0] = 0;
        if (!done) continue;
        snprintf(b->want, sizeof b->want, "%s", sb_fixed[i][2]);
        b->shown = 0;
        b->want_at = plg_mono_ms() + SB_INPUT_MS;
        b->want_until = plg_mono_ms() + SB_INPUT_TRY_MS;
    }
}

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    bar_t *b;
    const char *reason = NULL;
    char ts[24];
    int rc, repeating, steps = 1;
    uint64_t t0, now;

    plg_parse(buf, &m);
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        if (m.id[0]) plg_reply(fd, &m, 0, "no host configured");
        return;
    }
    repeating = plg_streq(m.command, "VolumeUp") || plg_streq(m.command, "VolumeDown");
    if (m.is_release || (!repeating && !plg_once(&m))) return;
    plg_json_str(buf, "ts", ts, sizeof ts);
    t0 = strtoull(ts, NULL, 10);
    if (repeating && t0 && plg_mono_ms() > t0 + SB_LATE_MS) {
        printf("[-] " ID ": %s waited too long, dropped\n", m.command);
        plg_reply(fd, &m, 0, "waited too long");
        return;
    }
    now = plg_mono_ms();
    b = bar_of(m.device_id, 1);
    if (!b) reason = m.device_id[0] ? "too many soundbars" : "no device id";
    if (!b || configure(b, buf, &m, &reason)) {
        printf("[-] " ID ": %s\n", reason);
        plg_reply(fd, &m, 0, reason);
        return;
    }
    b->seen = 1;
    b->sb.until = (t0 && t0 < now ? t0 : now) + SB_REPLY_MS;
    if (b->sb.until < now + SB_REPLY_MIN_MS) b->sb.until = now + SB_REPLY_MIN_MS;
    if (b->late) sb_close(&b->sb);   /* it may be dead, and there may be no time to find out */
    b->late = 0;
    bar_use(b);
    note_input(b, m.command, 0);
    t0 = plg_mono_ms();
    if (repeating) {
        steps += queued_repeats(fd, &m);
        rc = sb_volume_step(&b->sb, plg_streq(m.command, "VolumeUp") ? steps : -steps);
    } else {
        rc = sb_command(&b->sb, m.command, m.value);
    }
    if (rc == -2) {
        printf("[-] " ID ": unknown command '%s'\n", m.command);
        plg_reply(fd, &m, 0, "unknown command");
        return;
    }
    b->step = 0;
    b->retry_at = 0;   /* also after an outage: the state read tells whether the bar is up */
    b->due = plg_mono_ms() + (repeating ? SB_SOON_VOL_MS : SB_SOON_MS);
    if (!rc) {
        note_input(b, m.command, 1);
        b->fails = 0;
    } else if (!b->sb.c.up) {
        if (!b->fails) b->fails = 1;
        b->due = plg_mono_ms() + SB_SOON_MS;
    }
    if (rc) printf("[-] " ID ": %s %s:%d: %s\n", m.command, b->host, b->sb.port, bar_err(b));
    else if (repeating) printf("[*] " ID ": %s x%d (%llu ms)\n", m.command, steps, (unsigned long long)(plg_mono_ms() - t0));
    else printf("[*] " ID ": %s (%llu ms)\n", m.command, (unsigned long long)(plg_mono_ms() - t0));
    plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : bar_err(b));
}

/* Tells the Hub the state of every bar that was read (docs/API.md 13.4); it takes one left out as
 * unknown. Never an empty list. */
static void report(int fd) {
    char dev[2 * sizeof s_bar[0].dev], esc[2 * sizeof s_bar[0].names[0] + 8], input[sizeof esc + 2], st[MAX_BARS * 420];
    size_t n = 0, i;
    const bar_t *b;
    for (b = s_bar; b < s_bar + MAX_BARS; b++) {
        if (!b->dev[0] || !b->report || b->avail < 0) continue;
        plg_json_escape(b->dev, dev, sizeof dev);
        n += (size_t)snprintf(st + n, sizeof st - n, "%c{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\"", n ? ',' : '[', dev,
                              b->avail ? "true" : "false", !b->avail ? "unknown" : b->power ? "on" : "off");
        if (b->avail) {
            snprintf(input, sizeof input, "null");
            for (i = 0; i < N_INPUTS; i++) {
                if (strcmp(b->mode, sb_inputs[i]) || !b->names[i][0]) continue;
                plg_json_escape(b->names[i], esc, sizeof esc);
                snprintf(input, sizeof input, "\"%s\"", esc);
            }
            n += (size_t)snprintf(st + n, sizeof st - n, ",\"input\":%s,\"volume\":%d.%02d,\"muted\":%s", input,
                                  b->vol / 100, b->vol % 100, b->mute ? "true" : "false");
        }
        n += (size_t)snprintf(st + n, sizeof st - n, "}");
    }
    s_dirty = 0;
    if (!n) return;
    snprintf(st + n, sizeof st - n, "]");
    s_sent_at = plg_mono_ms();
    plg_state_send(fd, ID, s_session, ++s_seq, st);
}

/* A state read failed. The bar takes over a second for an answer now and then: with the session still
 * up the read is made once more on it, and then on a new one at once (see sb_open). Without one try
 * again soon. After SB_TRIES say so and leave the bar alone for a while. */
static void bar_failed(bar_t *b) {
    int down, up = b->sb.c.up;
    if (up && !b->late) {
        b->late = 1;
        return;
    }
    printf("[-] " ID ": %s:%d: %s\n", b->host, b->sb.port, bar_err(b));
    down = ++b->fails >= SB_TRIES;
    b->late = b->step = b->asked = 0;
    sb_close(&b->sb);
    b->due = b->retry_at = b->want_at = plg_mono_ms() + (down ? SB_RETRY_MS : up ? 0 : SB_AGAIN_MS);
    if (!down) return;
    b->fails = SB_TRIES;
    b->want[0] = 0;
    b->avail = 0;
    s_dirty = 1;
}

/* The bar answers an input write that comes too soon after power on, and does not switch */
static void check_input(bar_t *b) {
    char mode[sizeof b->mode];
    uint64_t now = plg_mono_ms();
    if (now > b->want_until) {
        printf("[-] " ID ": input %s: the bar did not switch, giving up\n", b->want);
        b->want[0] = 0;
        return;
    }
    b->want_at = now + SB_INPUT_MS;
    if (sb_get_text(&b->sb, SB_MODE, "mode", mode, sizeof mode)) {   /* the bar is gone: as idle() */
        bar_failed(b);
        return;
    }
    b->fails = b->late = 0;
    if (strcmp(mode, b->want)) {
        printf("[*] " ID ": input is %s, sending %s again\n", mode, b->want);
        b->shown = 0;
        sb_set(&b->sb, "input", b->want);
    } else if (b->shown) {
        b->want[0] = 0;
    } else {
        b->shown = 1;
        b->want_at = now + SB_INPUT_SETTLE_MS;
    }
}

/* A bar that stopped answering may have restarted, and has a new secure port then. Asked before the last
 * try only: a bar that is just slow must be reconnected at once (see bar_failed). Not before a key press:
 * that has no time for it. 1 when it asked: the lookups may have left no time for a handshake, which
 * then is the next pass's. */
static int find_port(bar_t *b) {
    int port;
    if (b->fails < SB_TRIES - 1 || b->sb.c.up || b->asked) return 0;
    b->asked = 1;
    port = sb_find_port(b->sb.ip, sb_wait(&b->sb, SB_PORT_MS));
    if (!port || port == b->sb.port) return 1;
    printf("[*] " ID ": %s: secure port is now %d (was %d)\n", b->host, port, b->sb.port);
    b->sb.port = port;
    return 1;
}

/* When idle() has something to do for the bar */
static uint64_t idle_at(const bar_t *b) {
    if (!b->have) return UINT64_MAX;
    if (b->want[0]) return b->want_at;
    return b->step || b->due < b->retry_at ? b->retry_at : b->due;
}

/* Between keys: one request at most, so the next press does not wait long. 1 when one was made. */
static int idle(bar_t *b) {
    uint64_t now = plg_mono_ms();
    int rc, on;
    if (now < idle_at(b)) return 0;
    b->sb.until = now + SB_OPEN_MS;
    bar_use(b);
    if (find_port(b)) return 1;
    if (b->want[0]) {
        check_input(b);
        return 1;
    }
    if (b->step == 0) {
        rc = (on = sb_get_bool(&b->sb, SB_SWITCH, "value")) < 0 ? -1 : 0;
        if (!rc) b->power = on;
    } else if (b->step == 1) rc = sb_get_text(&b->sb, SB_MODE, "mode", b->mode, sizeof b->mode);
    else rc = sb_read_audio(&b->sb, &b->vol, &b->mute);
    if (rc) {
        bar_failed(b);
        return 1;
    }
    b->late = 0;
    if (++b->step == 3) {   /* only a whole read counts: a bar may lack one of the resources */
        b->step = 0;
        b->fails = 0;
        b->due = plg_mono_ms() + SB_IDLE_MS;
        b->avail = 1;
        s_dirty = 1;
    }
    return 1;
}

/* a and b with the same letters and digits: "HDMI 1" and "HDMI1" */
static int same_name(const char *a, const char *b) {
    for (;; a++, b++) {
        while (*a && !isalnum((unsigned char)*a)) a++;
        while (*b && !isalnum((unsigned char)*b)) b++;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        if (!*a) return 1;
    }
}

/* Names the bar's inputs as the device's list in the Hub does ([{"name", "command"}, ...]), by the
 * command an entry sends, else by its name. No list: the plugin's own names. */
static void read_inputs(bar_t *b, const char *p) {
    char one[512], name[64], cmd[64], names[N_INPUTS][64];
    int any = 0;
    size_t i;
    memset(names, 0, sizeof names);
    while ((p = strchr(p, '{'))) {
        int str = 0;
        size_t n = 0;
        for (; *p && (str || *p != '}'); p++) {   /* one entry: a name may hold a brace */
            if (*p == '"') str = !str;
            if (n + 2 < sizeof one) one[n++] = *p;
            if (*p == '\\' && p[1] && p++ && n + 2 < sizeof one) one[n++] = *p;
        }
        one[n] = 0;
        any = 1;
        plg_json_str(one, "name", name, sizeof name);
        plg_json_str(one, "command", cmd, sizeof cmd);
        for (i = 0; i < N_INPUTS; i++) {
            const char *own = input_cmd(i);
            if (cmd[0] ? same_name(cmd, own) || same_name(cmd, own + strlen("Input")) : same_name(name, own + strlen("Input")))
                memcpy(names[i], name, sizeof name);
        }
    }
    for (i = 0; i < N_INPUTS; i++)
        if (!any) snprintf(names[i], sizeof names[i], "%s", input_cmd(i) + strlen("Input"));
    if (memcmp(names, b->names, sizeof names)) s_dirty = 1;
    memcpy(b->names, names, sizeof names);
}

/* One device of the Hub's list. One whose state is wanted gets its session now, any other with
 * its first command. */
static void listed(const char *dev, const char *cfg) {
    char v[64], id[64];
    const char *reason = NULL;
    plg_msg_t m;
    bar_t *b;
    int want;
    plg_json_str(dev, "plugin", v, sizeof v);
    if (strcmp(v, ID)) return;
    plg_json_str(dev, "stateSource", v, sizeof v);
    want = !strcmp(v, "plugin");
    plg_json_str(dev, "id", id, sizeof id);
    if (!(b = bar_of(id, want))) return;
    b->seen = 1;
    b->report = want;
    read_inputs(b, s_inv.inputs);
    plg_parse(cfg, &m);
    if (configure(b, cfg, &m, &reason) && !b->have && b->avail) {   /* said once: the list comes every minute */
        printf("[-] " ID ": device %s: %s\n", b->dev, reason);
        b->avail = 0;
        s_dirty = 1;
    }
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int fd = plg_open(argc, argv, ID, path, sizeof(path)), turn = 0;
    bar_t *b;
    if (fd < 0) return 1;
    for (b = s_bar; b < s_bar + MAX_BARS; b++) bar_free(b);
    s_session = (uint64_t)time(NULL) * 1000 + plg_mono_ms() % 1000;   /* higher at each start */
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        int wait = s_npend ? 0 : 1000, i, r;
        if (s_inv.fd < 0 && now >= s_inv.next) {
            for (b = s_bar; b < s_bar + MAX_BARS; b++) b->seen = 0;
            inv_start(&s_inv);
        }
        for (b = s_bar; b < s_bar + MAX_BARS; b++)
            if (idle_at(b) < now + (uint64_t)wait) wait = idle_at(b) > now ? (int)(idle_at(b) - now) : 0;
        if (s_dirty && wait > 200) wait = 200;
        struct pollfd pf[2] = {{fd, POLLIN, 0}, {s_inv.fd, s_inv.sent ? POLLIN : POLLOUT, 0}};
        if (poll(pf, 2, wait) < 0) {
            if (errno != EINTR) break;
            continue;
        }
        if (s_npend) {
            memcpy(buf, s_pend, sizeof buf);
            s_npend = 0;
            r = 1;
        } else {
            r = plg_recv(fd, buf, sizeof(buf), 0);
        }
        if (r < 0) break;
        if (r > 0) {
            handle(fd, buf);
        } else {
            for (i = 0; i < MAX_BARS; i++)   /* the bars take turns */
                if (idle(&s_bar[turn = (turn + 1) % MAX_BARS])) break;
            if (s_dirty && plg_mono_ms() >= s_sent_at + SB_REPORT_GAP_MS) report(fd);
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, pf[1].revents, listed))
            for (b = s_bar; b < s_bar + MAX_BARS; b++)
                if (b->dev[0] && !b->seen) bar_free(b);   /* the device is gone */
    }
    for (b = s_bar; b < s_bar + MAX_BARS; b++) sb_close(&b->sb);   /* close_notify: a bar keeps a peer entry until told */
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
