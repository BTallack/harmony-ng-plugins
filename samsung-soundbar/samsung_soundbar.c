/* Samsung soundbars on the local network, without a cloud: power, volume, inputs and sound over the HTTP
 * API of older models ("WAM", with live events) or over IP Control of newer ones, and volume and mute over
 * UPnP. One poll() loop, no threads: nothing here waits for a soundbar.
 *
 * bar.h: what is known of each soundbar, and one request to it. ipc.h: IP Control. jobs.h: the commands.
 * ir_key.h: a key of the remote by infrared. wam.h: the connection of the older ones. "samsung_soundbar --probe <host>" prints what a soundbar has. This file: finding out what a soundbar has, its events and state, the search, main(). */
#define ID "samsung-soundbar"
#define PRIVATE_LOG
#define HUB_INPUTS input_command
#include "events.h"
#include "hub_devices.h"
#include "lookup.h"
#include "net_up.h"
#include "samsung_ipc.h"
#include "upnp_volume.h"
#include "wol.h"
#include "wam.h"

#ifndef READ_MS
#define READ_MS 60000       /* with events: all of it again, in case one was lost */
#endif
#ifndef READ_UPNP_MS
#define READ_UPNP_MS 10000  /* without */
#endif
#ifndef READ_IPC_MS
#define READ_IPC_MS 5000    /* over IP Control, */
#define READ_SLOW_MS 15000  /* when a request takes longer than 300 ms, */
#define READ_OFF_MS 30000   /* and while it is off */
#endif
#ifndef READ_SOON_MS
#define READ_SOON_MS 1000   /* after a command, without events */
#endif
#ifndef RETRY_MS
#define RETRY_MS 1000       /* a lost event connection: again after 1, 2, 5, 10, then every 30 times this */
#endif
#ifndef LOOK_MS
#define LOOK_MS 1000        /* after an event of the Hub: read this often, */
#define LOOK_FOR_MS 15000   /* for so long, */
#define LOOK_INPUT_MS 4500  /* after an input command, */
#define STILL_MS 2500       /* and an unchanged state is reported once then */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 5000   /* a step that checks the state waits for a report made after its command */
#endif
#define REPORT_GAP_MS 1100  /* the Hub refuses a second report within 1 s */
#ifndef SEARCH_MS
#define SEARCH_MS 3000
#endif
#define FIND_AGAIN_MS 30000 /* nothing was found: again this often, or with a command after REST_MS */
#ifndef REST_MS
#define REST_MS 5000
#endif

#include "ir_key.h"
#include "bar.h"
#include "ipc.h"
#include "jobs.h"

/* ---- What does it have? ---- */

/* b->detect: WAM on its two ports, the information page (a TV must not get a question on its screen), IP
 * Control, UPnP, then each function is read once (b->want) */
static const int s_wam_port[] = {56001, 55001};

static void detect_end(bar_t *b) {
    b->detect = b->user_check = 0;
    b->detect_at = plg_mono_ms() + FIND_AGAIN_MS;
    if (!b->found) {
        printf("[-] " ID ": %s: %s\n", bar_name(b), b->tv ? "this is a TV" : "no answer");
        return;
    }
    printf("[*] " ID ": %s found%s%s%s%s\n", bar_name(b), b->wam ? ", WAM" : "", b->ipc ? ", IP Control" : "",
           b->upnp.port ? ", UPnP" : "", b->wam || b->ipc ? "" : ": only volume and mute");
    caps_save(b);
    b->read_at = plg_mono_ms();
}

static void detect_start(bar_t *b) {
    if (b->asking && b->asking != FOR_JOB) { /* its answer would count for the first step */
        wam_close(&b->cmd);
        if (s_upnp_bar == b) upnp_stop(&s_upnp), s_upnp_bar = NULL;
        if (s_ipc_bar == b) ipc_stop(&s_ipc), s_ipc_bar = NULL;
        b->asking = 0;
    }
    b->detect = D_WAM;
    b->want = 0;
    b->found = b->tv = b->no_tv = 0;
    b->no_keys = 0;
}

/* Find and check soon after another request for a token: not skipped, but a little later */
static int token_wait(const bar_t *b) {
    return b->detect == D_IPC && b->user_check && plg_mono_ms() < b->token_at;
}

static int detect_run(bar_t *b) {
    if (b->detect <= D_WAM_2) {
        b->wam = s_wam_port[b->detect - D_WAM];
        return ask(b, FOR_DETECT, W_WAM, F_POWER, NULL);
    }
    if (b->detect == D_IPC) {
        if (ipc_busy(&s_ipc) || token_wait(b)) return 0;
        b->ipc = IPC_PORT;
        return ask(b, FOR_DETECT, W_IPC, F_POWER, NULL);
    }
    if (b->detect == D_READ) {
        if (!b->want) detect_end(b);
        return 0;
    }
    if (upnp_busy(&s_upnp) || bar_ip(b) == 1) return 0;
    if (bar_ip(b) != 0) {
        detect_end(b);
        return 1;
    }
    b->asking = FOR_DETECT;
    b->way = W_UPNP;
    s_upnp_bar = b;
    if (b->detect == D_UPNP) {
        upnp_find(&s_upnp, b->ip);
    } else {
        upnp_http(&s_upnp, b->ip, 8001, "GET", "/api/v2/");
    }
    return 1;
}

static void detect_found(bar_t *b) {
    if (!b->found) {
        memset(b->can, 0, sizeof(b->can));
        b->no[0] = b->tv_in[0] = b->has[0] = b->hasnt[0] = '\0';
        b->silent = 0;
        b->missed_fn = 0;
    }
    b->found = 1;
    bar_there(b);
}

static void detect_answer(bar_t *b, int r) {
    switch (b->detect) {
    case D_WAM: case D_WAM_2:
        if (r == A_OK || r == A_REFUSED) {
            detect_found(b);
            b->detect = D_PAGE;
        } else {
            b->wam = 0;
            b->detect++;
        }
        return;
    case D_PAGE:
        b->detect = D_IPC;
        if (!b->tv) return;
        b->ipc = b->upnp.port = 0;
        detect_end(b);
        return;
    case D_IPC:
        if (r == A_GONE || r == A_TOKEN) b->ipc = 0;
        else detect_found(b);
        b->detect = D_UPNP;
        return;
    default:
        if (r == A_OK) detect_found(b);
        else b->upnp.port = 0;
        b->detect = D_READ;
        b->want = b->found ? READ_ALL : 0; /* those without a way fall out */
    }
}

/* ---- State ---- */

/* A read of b->want ended */
static void read_answer(bar_t *b, int r) {
    int f = b->fn;
    if (r == A_GONE) {
        bar_missed(b, b->closed);
        b->want = 0;
        wam_close(&b->ev);
        return;
    }
    if (r == A_TOKEN) { /* it is there, but does not say anything */
        b->want = 0;
        memset(b->cur, 0, sizeof(b->cur));
        s_dirty = 1;
        return;
    }
    if (r == A_SILENT && just_on(b)) return; /* once more */
    /* a function it does not have gets no answer, a lost one neither: once more */
    if (r == A_SILENT || (b->way == W_WAM && r != A_OK && !b->sure)) {
        if (b->silent & BIT(f)) {
            if (strcmp(b->cur[F_POWER], "1") == 0) caps_set(b, b->way, f, CAN_NOT); /* and the next way is asked */
            if (way_can(b, b->way, f, 0)) b->want &= ~BIT(f);
            if (f != F_POWER && b->cur[f][0]) b->cur[f][0] = '\0', s_dirty = 1;
        }
        b->silent |= BIT(f);
        return;
    }
    b->silent &= ~BIT(f);
    if (r == A_NONE || (r != A_OK && b->way == W_WAM)) {
        caps_set(b, b->way, f, CAN_NOT); /* and the next way is asked */
        if (way_can(b, b->way, f, 0)) b->want &= ~BIT(f);
        return;
    }
    b->want &= ~BIT(f);
    if (r == A_OK) caps_set(b, b->way, f, CAN_READ);
    if (f == F_MODEL && r == A_OK) snprintf(b->model, sizeof(b->model), "%s", b->cur[f]);
    if (f == F_VERSION && r == A_OK && strcmp(b->version, b->cur[f]) != 0) {
        int other = b->version[0] && !b->detect;
        snprintf(b->version, sizeof(b->version), "%s", b->cur[f]);
        if (other) detect_start(b); /* new firmware: it may have other functions */
        else if (!b->detect) caps_save(b);
    }
}

static void answered(bar_t *b, int r) {
    int what = b->asking;
    ask_end(b);
    if (what == FOR_JOB) job_answer(b, r);
    else if (what == FOR_READ) read_answer(b, r);
    else if (what == FOR_DETECT) detect_answer(b, r);
    else if (what == FOR_WAKE) wake_answer(b, r);
}

/* The Hub sent an infrared key, or not */
static void key_done(int status) {
    bar_t *b = s_key_bar;
    s_key_bar = NULL;
    if (b) answered(b, status == 200 ? A_OK : status == 400 ? A_REFUSED : A_SILENT);
}

/* The event connection, only for a device whose state the Hub wants */
static void events_step(bar_t *b, short revents, uint64_t now) {
    static const unsigned char wait[] = {1, 2, 5, 10, 30};
    static char msg[WAM_MSG];
    wam_t *e = &b->ev;
    int was = e->stage;
    if (was != WAM_IDLE && (!b->dev || !b->wam)) {
        wam_close(e);
        return;
    }
    if (was == WAM_CONNECT) net_seen(b, NET_UP(e->fd));
    if (was != WAM_IDLE) {
        if (wam_step(e, revents)) { /* it is open: what happened meanwhile is read */
            bar_there(b);
            b->ev_open_at = now;
            b->ev_tries = b->ev_short;
            b->want |= READ_STATE;
            b->read_at = now + READ_MS;
        }
        while (wam_next(e, msg, sizeof(msg))) wam_message(b, msg, 0);
        if (e->stage != WAM_IDLE) return;
        if (was == WAM_CONNECT) bar_missed(b, e->refused);
        else { /* one that closes each connection is asked less and less often */
            b->ev_short = now >= b->ev_open_at + 10 * RETRY_MS ? 0 : b->ev_short < 4 ? b->ev_short + 1 : 4;
            b->ev_tries = b->ev_short ? b->ev_short - 1 : 0;
        }
    } else if (!b->dev || !b->wam || b->detect || now < b->ev_at || bar_ip(b) == 1) {
        return;
    } else if (bar_ip(b) == 0) {
        char head[160], id[40] = "", path[200];
        snprintf(path, sizeof(path), "%s/client-id", s_data);
        if (plg_read_file(path, id, sizeof(id)) < 32) {
            unsigned char r[16];
            if (plg_random(r, sizeof(r)) == 0) {
                r[6] = (unsigned char)((r[6] & 15) | 64);
                r[8] = (unsigned char)((r[8] & 63) | 128);
                for (int i = 0, n = 0; i < 16; i++) n += snprintf(id + n, sizeof(id) - (size_t)n, "%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", r[i]);
                plg_write_file(path, id, 0600);
            }
        }
        snprintf(head, sizeof(head), "mobileUUID: %s\r\nmobileName: Wireless Audio\r\nmobileVersion: 1.0\r\nConnection: keep-alive\r\n", id);
        if (wam_open(e, b->ip, b->wam, "UIC", "<name>GetSpkName</name>", head) == 0) {
            int on = 1, idle = 60, every = 10, n = 3; /* a soundbar that restarts does not close it */
            setsockopt(e->fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
            setsockopt(e->fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
            setsockopt(e->fd, IPPROTO_TCP, TCP_KEEPINTVL, &every, sizeof(every));
            setsockopt(e->fd, IPPROTO_TCP, TCP_KEEPCNT, &n, sizeof(n));
            return;
        }
        if (e->refused) bar_missed(b, 1);
        else net_seen(b, 0);
    }
    b->ev_at = now + (uint64_t)wait[b->ev_tries] * RETRY_MS;
    if (b->ev_tries < 4) b->ev_tries++;
}

static int is_on(const bar_t *b) {
    return b->away || strcmp(b->cur[F_POWER], "0") == 0 ? 0 : strcmp(b->cur[F_POWER], "1") == 0 ? 1 : -1;
}

/* A new event begins it again */
static void look(bar_t *b, int for_ms) {
    uint64_t now = plg_mono_ms();
    if (!b->look_until) b->look_was = is_on(b);
    if (b->look_until < now + (uint64_t)for_ms) b->look_until = now + (uint64_t)for_ms;
    b->look_next = now;
    b->ev_tries = 0;
}

static int look_step(bar_t *b, uint64_t now) {
    int changed = is_on(b) != b->look_was;
    if (changed || now >= b->look_until) {
        b->look_until = 0;
        if (changed && is_on(b)) b->want |= READ_STATE;
        return changed;
    }
    b->look_next = now + LOOK_MS;
    if (!b->wam && !b->ipc && !b->upnp.port) {
        if (now + FIND_AGAIN_MS >= b->detect_at + REST_MS) detect_start(b);
        return b->detect != 0;
    }
    if (b->wam && b->ev.stage != WAM_OPEN) { /* it is read when this connection opens */
        if (b->ev.stage == WAM_IDLE) b->ev_at = now;
        return 0;
    }
    b->want |= b->wam || b->ipc ? BIT(F_POWER) | BIT(F_INPUT) : BIT(F_VOLUME) | BIT(F_MUTE);
    return 1;
}

/* The next request of this soundbar. 1: try once more now */
static int bar_go(bar_t *b, uint64_t now) {
    if (b->asking == FOR_READ && b->way == W_UPNP && b->fn == F_VERSION && b->njobs) { /* a command does not wait for a page */
        upnp_stop(&s_upnp);
        s_upnp_bar = NULL;
        ask_end(b);
    }
    if (b->asking) return 0;
    if (b->hold && !b->wake_until && !b->njobs) { /* it is awake: the input that waited */
        b->hold = 0;
        b->jobs[b->njobs++] = b->held;
        b->job_at = 0;
    }
    /* a command does not wait for the rest of a check once there is a way */
    if (b->njobs && (!b->detect || (b->detect > D_WAM_2 && b->wam) || (b->detect > D_IPC && b->ipc) || b->detect == D_READ)) {
        return now >= b->job_at ? job_run(b) : 0;
    }
    if (b->detect && b->detect < D_READ) return detect_run(b);
    if (b->want) {
        int f = __builtin_ctz(b->want), w = way_of(b, f, 0, 0);
        if (w >= 0) return ask(b, FOR_READ, w, f, NULL);
        b->want &= ~BIT(f);
        return 1;
    }
    if (b->detect) return detect_run(b);
    if (b->wake_until) return wake_step(b, now);
    if (b->dev && b->look_until && now >= b->look_next) return look_step(b, now);
    if (!b->dev || now < b->read_at) return 0;
    if (!b->wam && !b->ipc && !b->upnp.port) {
        if (now >= b->detect_at) detect_start(b);
        b->read_at = b->detect_at;
        return b->detect != 0;
    }
    b->read_at = now + (b->wam ? READ_MS : !b->ipc ? READ_UPNP_MS : b->away || strcmp(b->cur[F_POWER], "0") == 0 ? READ_OFF_MS :
                        b->ipc_ms > 300 ? READ_SLOW_MS : READ_IPC_MS);
    if (!b->wam || b->ev.stage == WAM_OPEN) b->want |= READ_STATE; /* those without a way fall out */
    if (!b->cur[F_VERSION][0]) b->want |= BIT(F_VERSION); /* once, and again when it was away */
    return 1;
}

/* When bar_go() has something to do again, in its order. What waits for a connection that another soundbar
 * uses goes on when that ends. */
static uint64_t bar_due(const bar_t *b) {
    uint64_t at = UINT64_MAX;
    if (b->asking) return at;
    if (b->njobs && b->job_at > plg_mono_ms()) return b->job_at;
    if (token_wait(b)) return b->token_at;
    if (b->njobs || b->detect || b->want) return at;
    if (b->wake_until) return wake_due(b);
    if (!b->dev) return at;
    return b->look_until && b->look_next < b->read_at ? b->look_next : b->read_at;
}

typedef struct {
    char id[64], host[64];
    int n_in;
    struct { char name[64], cmd[64]; } in[12];
} hdev_t;
static hdev_t s_dev[MAX_DEVS], s_new[MAX_DEVS]; /* s_new: the list being read */
static int s_ndev, s_nnew;
static inv_t s_inv = {.fd = -1};
static uint64_t s_reported;

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    hdev_t *d = &s_new[s_nnew];
    if (s_nnew == MAX_DEVS) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    if (!cfg[0]) cfg = dev;
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    plg_json_str(cfg, "host", d->host, sizeof(d->host));
    if (!d->host[0]) plg_json_str(cfg, "ip_address", d->host, sizeof(d->host));
    for (int i = 0; i < s_nnew; i++) if (strcmp(s_new[i].id, d->id) == 0) return; /* refused with the whole report */
    const char *name, *cmd;
    for (int i = 0; d->n_in < (int)(sizeof(d->in) / sizeof(d->in[0])) && (name = inv_input(&s_inv, i, &cmd)); i++) {
        snprintf(d->in[d->n_in].name, sizeof(d->in[0].name), "%s", name);
        snprintf(d->in[d->n_in++].cmd, sizeof(d->in[0].cmd), "%s", cmd);
    }
    if (d->id[0] && d->host[0]) s_nnew++;
}

/* The whole list was read: it replaces the devices known until now */
static void inv_done(void) {
    if (s_nnew == s_ndev && memcmp(s_new, s_dev, (size_t)s_ndev * sizeof(s_dev[0])) == 0) return;
    memcpy(s_dev, s_new, sizeof(s_dev));
    s_ndev = s_nnew;
    s_dirty = 1;
    printf("[*] " ID ": reporting the state of %d device(s) to the Hub\n", s_ndev);
    for (size_t i = 0; i < sizeof(s_bars) / sizeof(s_bars[0]); i++) {
        s_bars[i].dev = 0;
        for (int k = 0; k < s_ndev; k++) if (s_bars[i].host[0] && plg_streq(s_dev[k].host, s_bars[i].host)) s_bars[i].dev = 1;
    }
    for (int i = 0; i < s_ndev; i++) bar_of(s_dev[i].host)->dev = 1;
}

static uint64_t report_at(void) {
    if (!s_dirty && !s_ndev) return UINT64_MAX;
    uint64_t at = s_dirty ? 0 : s_reported + HEARTBEAT_MS;
    /* what is known is older than a command that is still running */
    for (size_t i = 0; i < sizeof(s_bars) / sizeof(s_bars[0]); i++) {
        const bar_t *b = &s_bars[i];
        if (b->dev && b->njobs && (b->jobs[0].fn == F_POWER || b->jobs[0].fn == F_INPUT)) return UINT64_MAX;
        if (b->dev && b->still_at && !s_dirty) at = b->still_at;
    }
    return s_reported && at < s_reported + REPORT_GAP_MS ? s_reported + REPORT_GAP_MS : at;
}

static const char *input_name(const hdev_t *d, const bar_t *b) {
    int tv = on_tv_speakers(b);
    for (int i = 0; i < d->n_in; i++) if (input_is(b, d->in[i].cmd, tv)) return d->in[i].name;
    /* TV speakers that are not in the list: the input it is on. A HW-Q900T goes there by itself. */
    for (int i = 0; tv && i < d->n_in; i++) if (input_is(b, d->in[i].cmd, 0)) return d->in[i].name;
    if (d->n_in) return NULL; /* the Hub takes only names of the device's list */
    for (const act_t *a = s_acts; a->cmd; a++) if (a->fn == F_INPUT && input_is(b, a->cmd, tv)) return a->cmd;
    return NULL;
}

/* Every device each time; none left: an empty report, once */
static void report(int fd) {
    for (int i = 0; i < s_ndev; i++) {
        const bar_t *b = bar_of(s_dev[i].host);
        hub_state_t h = {.id = s_dev[i].id, .volume = -1, .muted = -1, .power = "unknown"};
        h.available = b->seen && !b->no_net;
        if (b->away || strcmp(b->cur[F_POWER], "0") == 0) {
            h.power = "off";
        } else {
            if (strcmp(b->cur[F_POWER], "1") == 0) h.power = "on";
            if (b->cur[F_VOLUME][0] && atoi(b->cur[F_VOLUME]) <= 100) h.volume = atoi(b->cur[F_VOLUME]);
            if (b->cur[F_MUTE][0]) h.muted = plg_streq(b->cur[F_MUTE], "on");
            h.input = input_name(&s_dev[i], b);
            const char *p = b->cur[F_PLAY];
            h.playing = plg_prefix(p, "play") ? "playing" : plg_prefix(p, "pause") ? "paused" : p[0] ? "idle" : NULL;
        }
        hub_state_add(&h);
    }
    errno = 0; /* hub_state_send() does not say whether the Hub took it */
    hub_state_send(fd, ID);
    s_dirty = errno != 0; /* again after REPORT_GAP_MS */
    s_reported = plg_mono_ms();
    for (size_t i = 0; i < sizeof(s_bars) / sizeof(s_bars[0]); i++) if (s_bars[i].still_at <= s_reported) s_bars[i].still_at = 0;
}

/* ---- Find and check ---- */

enum { FIND_NONE, FIND_SEARCH, FIND_LOOK, FIND_CHECK };
static struct {
    int stage, fd[2], n, i, hits;
    uint64_t until;
    struct { struct in_addr ip; int port; char path[60], model[32]; } dev[20];
    char host[64];
    int fill; /* the user gave no address: tell the Hub */
} s_find = {.fd = {-1, -1}};
static upnp_t s_desc; /* descriptions of the devices that answered the search */

static void find_stop(void) {
    for (int i = 0; i < 2; i++) if (s_find.fd[i] >= 0) close(s_find.fd[i]);
    s_find.fd[0] = s_find.fd[1] = -1;
    upnp_stop(&s_desc);
    s_find.stage = FIND_NONE;
}

static void find_end(int ok, const char *msg) {
    char config[100] = "";
    int several = !s_probe && s_find.stage != FIND_CHECK && s_find.hits > 1; /* no addresses in the log */
    if (ok && s_find.fill) snprintf(config, sizeof(config), "\"host\": \"%s\"", s_find.host);
    find_stop();
    if (s_probe) plg_running = 0;
    else plg_status(ID, ok, "start_pair", ok ? "done" : "error", msg, config);
    printf("[%c] " ID ": %s\n", ok ? '+' : '-', several ? "Several soundbars found, enter the address of one" : msg);
}

static void find_check(const char *host) {
    snprintf(s_find.host, sizeof(s_find.host), "%s", host);
    bar_t *b = bar_of(host);
    s_find.stage = FIND_CHECK;
    b->misses = 0;
    b->name.fresh = 1;
    b->want = 0;
    detect_start(b);
    b->user_check = 1; /* trusts a new key, and a silent information page */
    b->ipc_off = 0;
    b->token_rest = 0;
    memset(b->tokens, 0, sizeof(b->tokens));
}

static void find_start(const char *host) {
    find_stop(); /* the answer to this press comes from this search */
    s_find.n = s_find.i = s_find.hits = 0;
    s_find.fill = !host[0];
    if (host[0]) {
        find_check(host);
        return;
    }
    s_find.fd[0] = ssdp_search(UPNP_RENDERER);
    s_find.fd[1] = ssdp_search("urn:samsung.com:device:IPControlServer:1");
    s_find.until = plg_mono_ms() + SEARCH_MS;
    s_find.stage = FIND_SEARCH;
}

/* " (TV, HDMI 1)": those the soundbar's own list has */
static size_t inputs_text(const bar_t *b, char *out, size_t sz) {
    static const char *const name[][2] = {{"optical", "TV"}, {"hdmi1", "HDMI 1"}, {"hdmi2", "HDMI 2"}, {"hdmi3", "HDMI 3"}, {"hdmi4", "HDMI 4"},
                                          {"bt", "Bluetooth"}, {"wifi", "Wi-Fi"}, {"aux", "AUX"}, {"coaxial", "coaxial"}, {"usb", "USB"}, {"avsource", "TV speakers"}};
    size_t n = 0;
    out[0] = '\0';
    for (size_t i = 0; i < sizeof(name) / sizeof(name[0]); i++) {
        if (in_list(b->has, name[i][0])) n += (size_t)snprintf(out + n, sz - n, "%s%s", n ? ", " : " (", name[i][1]);
    }
    if (n) n += (size_t)snprintf(out + n, sz - n, ")");
    return n;
}

/* What the check found, for the user */
static void find_result(bar_t *b) {
    char msg[400];
    static const struct { int fn; const char *name; } part[] = {{F_POWER, "power"}, {F_VOLUME, "volume"}, {F_INPUT, "inputs"}, {F_EQ, "equalizer"},
                                                                {F_WOOFER, "woofer"}, {F_REAR, "rear speakers"}};
    if (b->tv) {
        find_end(0, no_way(b, F_POWER));
    } else if (!b->found) {
        find_end(0, b->ipc_off ? IPC_HINT ". Then check again" : "No soundbar at this address. Is it on, and on the same network?");
    } else if (strcmp(b->cur[F_POWER], "0") == 0) {
        find_end(0, "Switch the soundbar on and check again");
    } else if (!b->wam && !b->ipc) {
        find_end(1, b->ipc_off ? "Only volume and mute work now. " IPC_HINT ". Then check again" :
                 "Only volume and mute work over the network. Use infrared for the rest. If this is a 2024 or later model, turn on IP control in the "
                 "SmartThings app: soundbar, Settings, IP control. Then check again");
    } else {
        size_t n = (size_t)snprintf(msg, sizeof(msg), "%s: ", b->model[0] ? b->model : "Found");
        for (size_t i = 0; i < sizeof(part) / sizeof(part[0]); i++) {
            for (int w = 0; w < W_COUNT; w++) {
                if (!(b->can[w][part[i].fn] & CAN_READ)) continue;
                n += (size_t)snprintf(msg + n, sizeof(msg) - n, "%s", part[i].name);
                if (part[i].fn == F_INPUT) n += inputs_text(b, msg + n, sizeof(msg) - n);
                n += (size_t)snprintf(msg + n, sizeof(msg) - n, ", ");
                break;
            }
        }
        if (b->can[W_IPC][F_SOUND] & CAN_READ) n += (size_t)snprintf(msg + n, sizeof(msg) - n, "sound modes, ");
        else if (b->can[W_WAM][F_SOUND] & CAN_READ) n += (size_t)snprintf(msg + n, sizeof(msg) - n, "sound mode (some models change it only by infrared), ");
        snprintf(msg + n, sizeof(msg) - n, "%s", b->wam ? "live state" : "state every few seconds");
        find_end(1, msg);
    }
}

static void find_step(const short *revents, short desc) {
    uint64_t now = plg_mono_ms();
    if (s_find.stage == FIND_SEARCH) {
        struct in_addr ip;
        char path[60];
        int port;
        for (int k = 0; k < 2; k++) {
            while (s_find.fd[k] >= 0 && revents[k] && ssdp_answer(s_find.fd[k], &ip, &port, path, sizeof(path))) {
                int i = 0;
                for (; i < s_find.n; i++) if (s_find.dev[i].ip.s_addr == ip.s_addr && s_find.dev[i].port == port) break;
                if (i < s_find.n || i == (int)(sizeof(s_find.dev) / sizeof(s_find.dev[0]))) continue;
                s_find.dev[i].ip = ip;
                s_find.dev[i].port = port;
                s_find.dev[i].model[0] = '\0';
                snprintf(s_find.dev[i].path, sizeof(s_find.dev[i].path), "%s", path);
                s_find.n++;
            }
        }
        if (now < s_find.until) return;
        for (int k = 0; k < 2; k++) if (s_find.fd[k] >= 0) close(s_find.fd[k]);
        s_find.fd[0] = s_find.fd[1] = -1;
        s_find.until = now + 25000; /* the Hub waits for 60 s, and the check comes after it */
        s_find.stage = FIND_LOOK;
    }
    if (s_find.stage == FIND_LOOK) {
        if (upnp_busy(&s_desc)) {
            if (!upnp_step(&s_desc, desc)) return;
            const char *p = strstr(s_desc.in, "<modelName>");
            char model[32] = "";
            if (p) snprintf(model, sizeof(model), "%.*s", (int)strcspn(p + 11, "<"), p + 11);
            for (int i = 0; i < s_find.i; i++) if (s_find.dev[i].ip.s_addr == s_find.dev[s_find.i].ip.s_addr && s_find.dev[i].model[0]) model[0] = '\0';
            if (strstr(model, "HW-")) {
                snprintf(s_find.dev[s_find.i].model, sizeof(s_find.dev[0].model), "%s", model);
                s_find.hits++;
            }
            s_find.i++;
        }
        if (s_find.i < s_find.n && now < s_find.until) {
            s_desc.ip = s_find.dev[s_find.i].ip;
            s_desc.searched = 1; /* only this one */
            upnp_describe(&s_desc, s_find.dev[s_find.i].port, s_find.dev[s_find.i].path);
            return;
        }
        char msg[400] = "", ip[16];
        size_t n = 0;
        for (int i = 0; i < s_find.n; i++) {
            if (!s_find.dev[i].model[0]) continue;
            inet_ntop(AF_INET, &s_find.dev[i].ip, ip, sizeof(ip));
            if (s_find.hits == 1) {
                find_check(ip);
                return;
            }
            if (n < 300) n += (size_t)snprintf(msg + n, sizeof(msg) - n, "%s%s (%s)", n ? ", " : "Several soundbars, enter the address of one: ", ip, s_find.dev[i].model);
        }
        find_end(0, n ? msg : "No soundbar found. Is it on, and on the same network? Else enter its address");
        return;
    }
    if (s_find.stage == FIND_CHECK) {
        bar_t *b = bar_of(s_find.host);
        if (!b->detect) find_result(b);
    }
}

/* ---- main ---- */

/* A linked TV went on or off. Its other changes come as the same event. */
static int tv_switched(const char *id, const char *power) {
    static struct { char id[64], power[8]; } tv[8];
    static size_t next;
    size_t i = 0, n = sizeof(tv) / sizeof(tv[0]);
    if (strcmp(power, "on") != 0 && strcmp(power, "off") != 0) return 0;
    while (i < n && strcmp(tv[i].id, id) != 0) i++;
    if (i < n && strcmp(tv[i].power, power) == 0) return 0;
    if (i == n) i = next++ % n;
    snprintf(tv[i].id, sizeof(tv[i].id), "%s", id);
    snprintf(tv[i].power, sizeof(tv[i].power), "%s", power);
    return 1;
}

/* What happened on the Hub without this plugin. Only reads follow, never a command. */
static void on_event(const char *name, const char *buf) {
    char id[64], cmd[64], power[8], input[64];
    if (strcmp(name, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) s_inv.next = plg_mono_ms();
    int state = strcmp(name, "device_state") == 0;
    if (!state && strcmp(name, "command_sent") != 0) return;
    plg_json_str(buf, "device", id, sizeof(id));
    plg_json_str(buf, "power", power, sizeof(power));
    if (state) {
        int linked = 0;
        for (int i = 0; i < s_ndev; i++) linked |= plg_json_has(buf, "linkedTo", s_dev[i].id);
        if (!linked || !tv_switched(id, power)) return;
    }
    plg_json_str(buf, "command", cmd, sizeof(cmd));
    plg_json_str(buf, "input", input, sizeof(input));
    for (int i = 0; i < s_ndev; i++) {
        bar_t *b = bar_of(s_dev[i].host);
        int own = !state && strcmp(id, s_dev[i].id) == 0;
        if (!own && !plg_json_has(buf, "linkedTo", s_dev[i].id)) continue;
        if (power[0]) look(b, LOOK_FOR_MS); /* the TV switches its soundbar over HDMI */
        if (!own) continue;
        if (input[0]) look(b, LOOK_INPUT_MS);
        if (power[0] || input[0]) b->still_at = plg_mono_ms() + STILL_MS;
        if (!b->wam && (plg_prefix(cmd, "Vol") || plg_prefix(cmd, "Mute"))) b->read_at = plg_mono_ms() + READ_SOON_MS;
    }
}

static void handle(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) { /* first: an event is never a command */
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        find_start(m.host);
        return;
    }
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        if (plg_once(&m)) reply(m.id, 0, "Enter the soundbar's address in the device's settings");
        return;
    }
    bar_t *b = bar_of(m.host);
    /* nothing was found there the last time: look again, but not for every press */
    if (!b->wam && !b->ipc && !b->upnp.port && !b->detect && plg_mono_ms() + FIND_AGAIN_MS >= b->detect_at + REST_MS) detect_start(b);
    command(b, &m, buf);
}

/* For a report about a model we do not have: no address, MAC, token or ID in it */
static void probe_print(int out, const bar_t *b) {
    static const char *const way[] = {"WAM", "IP Control", "UPnP"};
    if (b->tv) {
        dprintf(out, "This is a TV\n");
        return;
    }
    if (!b->found) {
        dprintf(out, "%s\n", b->ipc_off ? "IP Control is there, but switched off" : "No soundbar answers");
        return;
    }
    dprintf(out, "Model: %s\nFirmware: %s\nConnections:", b->model[0] ? b->model : "unknown", b->version[0] ? b->version : "unknown");
    if (b->wam) dprintf(out, " WAM (%d)", b->wam);
    if (b->ipc) dprintf(out, " IP Control (%d, %d ms)", b->ipc, b->ipc_ms);
    if (b->upnp.port) dprintf(out, " UPnP (%d%s)", b->upnp.port, b->upnp.path);
    dprintf(out, "%s\n", b->ipc_off ? " IP Control (switched off)" : "");
    for (int f = 0; f < F_COUNT; f++) {
        if (f == F_MODEL || f == F_VERSION) continue;
        dprintf(out, "%-8s", s_wam[f].name);
        for (int w = 0; w < W_COUNT; w++) {
            int c = b->can[w][f];
            if (c) dprintf(out, " %s: %s;", way[w], c & CAN_NOT ? "no" : c & CAN_SET ? "read and set" : c & CAN_NOT_SET ? "read only" : "read, setting not tried");
        }
        if (f == F_FEATURE) dprintf(out, " inputs: %s; not: %s\n", b->has[0] ? b->has : "-", b->hasnt[0] ? b->hasnt : "-");
        else dprintf(out, " %s\n", f == F_EQLIST ? b->eqs : b->cur[f][0] ? b->cur[f] : "-");
    }
}

int main(int argc, char **argv) {
    char path[128] = "";
    int out = -1, fd = -1;
    if (argc == 3 && strcmp(argv[1], "--probe") == 0) {
        s_probe = 1;
        out = dup(1); /* the messages of the check have addresses in them */
        signal(SIGPIPE, SIG_IGN);
        if (out < 0 || !freopen("/dev/null", "w", stdout)) return 1;
    } else if ((fd = plg_open(argc, argv, ID, path, sizeof(path))) < 0) {
        return 1;
    }
    s_data = plg_data_dir(ID);
    s_sock = fd;
    upnp_init(&s_upnp);
    upnp_init(&s_desc);
    ipc_init(&s_ipc);
    for (size_t i = 0; i < sizeof(s_bars) / sizeof(s_bars[0]); i++) s_bars[i].cmd.fd = s_bars[i].ev.fd = s_bars[i].slow.fd = -1;
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports: nothing to follow */
    int reports = !s_probe && hub && hub[0];
    if (s_probe) find_start(argv[2]);
    static char buf[8192]; /* a command brings the settings of its device, the infrared code too */
    static char msg[WAM_MSG];
    enum { P_SOCK, P_INV, P_UPNP, P_DESC, P_IPC, P_KEY, P_SSDP, P_BARS = P_SSDP + 2, N_BARS = sizeof(s_bars) / sizeof(s_bars[0]), P_NAMES = P_BARS + 3 * N_BARS, P_COUNT = P_NAMES + N_BARS };
    while (plg_running) {
        struct pollfd pfd[P_COUNT];
        uint64_t now = plg_mono_ms(), wake = now + 1000;
        pfd[P_SOCK] = (struct pollfd){.fd = fd, .events = POLLIN};
        pfd[P_INV] = (struct pollfd){.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT};
        pfd[P_UPNP] = (struct pollfd){.fd = s_upnp.fd, .events = s_upnp.events};
        pfd[P_DESC] = (struct pollfd){.fd = s_desc.fd, .events = s_desc.events};
        pfd[P_IPC] = (struct pollfd){.fd = s_ipc.fd, .events = s_ipc.events};
        pfd[P_KEY] = (struct pollfd){.fd = s_key.fd, .events = s_key.sent ? POLLIN : POLLOUT};
        for (int k = 0; k < 2; k++) pfd[P_SSDP + k] = (struct pollfd){.fd = s_find.fd[k], .events = POLLIN};
        if (reports && report_at() < wake) wake = report_at();
        if (reports && s_inv.fd < 0 && s_inv.next < wake) wake = s_inv.next;
        if (upnp_due(&s_upnp) < wake) wake = upnp_due(&s_upnp);
        if (upnp_due(&s_desc) < wake) wake = upnp_due(&s_desc);
        if (ipc_due(&s_ipc) < wake) wake = ipc_due(&s_ipc);
        if (s_find.stage == FIND_SEARCH && s_find.until < wake) wake = s_find.until;
        if (s_key.fd >= 0 && s_key.deadline < wake) wake = s_key.deadline;
        for (int i = 0; i < N_BARS; i++) {
            const bar_t *b = &s_bars[i];
            const wam_t *c[3] = {&b->cmd, &b->ev, &b->slow};
            for (int k = 0; k < 3; k++) {
                int open = b->host[0] && c[k]->stage != WAM_IDLE;
                pfd[P_BARS + 3 * i + k] = (struct pollfd){.fd = open ? c[k]->fd : -1, .events = c[k]->events};
                if (open && c[k]->deadline < wake) wake = c[k]->deadline;
            }
            pfd[P_NAMES + i] = (struct pollfd){.fd = lookup_fd(&b->name), .events = POLLIN};
            if (lookup_due(&b->name) < wake) wake = lookup_due(&b->name);
            if (!b->host[0] || (b->name.pid > 0 && bar_ip(&s_bars[i]) == 1)) continue; /* it waits for its address */
            if (b->dev && b->wam && b->ev.stage == WAM_IDLE && !b->detect && b->ev_at < wake) wake = b->ev_at;
            if (bar_due(b) < wake) wake = bar_due(b);
        }
        int pr = poll(pfd, P_COUNT, wake > now ? (int)(wake - now) : 0);
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) for (int i = 0; i < P_COUNT; i++) pfd[i].revents = 0;
        now = plg_mono_ms();
        if (s_upnp_bar && s_upnp.stage == UPNP_CONNECT) net_seen(s_upnp_bar, s_upnp.fd >= 0 && NET_UP(s_upnp.fd));
        int how = upnp_step(&s_upnp, pfd[P_UPNP].revents);
        if (how) upnp_done(how);
        if (s_ipc_bar && s_ipc.stage == IPC_CONNECT) {
            net_seen(s_ipc_bar, s_ipc.fd >= 0 && NET_UP(s_ipc.fd));
            if (pfd[P_IPC].revents & (POLLERR | POLLHUP)) s_ipc_bar->closed = 1;
        }
        how = ipc_step(&s_ipc, pfd[P_IPC].revents);
        if (how) ipc_done(how);
        how = key_step(pfd[P_KEY].revents);
        if (how) key_done(how);
        for (int i = 0; i < N_BARS; i++) {
            bar_t *b = &s_bars[i];
            const struct pollfd *p = &pfd[P_BARS + 3 * i];
            lookup_step(&b->name, pfd[P_NAMES + i].revents);
            if (!b->host[0]) continue;
            cmd_step(b, p[0].revents);
            events_step(b, p[1].revents, now);
            if (b->slow.stage != WAM_IDLE) {
                wam_step(&b->slow, p[2].revents);
                while (wam_next(&b->slow, msg, sizeof(msg))) wam_message(b, msg, 0);
                if (b->slow.stage != WAM_IDLE && now >= b->slow.deadline) wam_close(&b->slow);
            }
        }
        if (s_find.stage) {
            const short r[2] = {pfd[P_SSDP].revents, pfd[P_SSDP + 1].revents};
            find_step(r, pfd[P_DESC].revents);
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, pfd[P_INV].revents, inv_device)) inv_done();
        if (reports && s_inv.fd < 0 && plg_mono_ms() >= s_inv.next) {
            s_nnew = 0;
            inv_start(&s_inv);
        }
        int got = pr > 0 && (pfd[P_SOCK].revents & POLLIN) && plg_recv(fd, buf, sizeof(buf), 0) > 0;
        if (got) handle(buf);
        for (int i = 0; i < N_BARS; i++) for (int k = 0; k < 20 && s_bars[i].host[0] && bar_go(&s_bars[i], plg_mono_ms()); k++) {}
        /* a report only when no command waits: it could change the state, and the report be older */
        if (reports && !got && plg_mono_ms() >= report_at()) report(fd);
    }
    if (s_probe) {
        const bar_t *b = bar_of(argv[2]);
        probe_print(out, b);
        return b->found ? 0 : 1;
    }
    for (int i = 0; i < N_BARS; i++) bar_close(&s_bars[i]), lookup_stop(&s_bars[i].name);
    if (s_inv.fd >= 0) close(s_inv.fd);
    upnp_stop(&s_desc);
    ipc_stop(&s_ipc);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
