/* Onkyo / Pioneer / Integra AV receivers over eISCP (TCP 60128).
 *
 * One persistent TCP connection per receiver: commands go out as eISCP packets
 * ("ISCP" header + "!1<CMD><ARG>\r"), and replies and unsolicited changes (power,
 * mute, volume, input selector, also from the physical remote) are applied to a
 * per-device state and reported to the Hub as device state (docs/API.md 13.4).
 * The receiver must have Network Control / Network Standby on to answer (and to
 * be powered on) over the network. One poll() loop, no threads: connections are
 * made without blocking it (a receiver that does not answer delays no other). */
#include <stdarg.h>
#include "plugin.h"
#include "events.h"

#define ID "onkyo-eiscp"
#define DEFAULT_PORT 60128
#define MAX_DEVS 8
#define MAX_INPUTS 32
#define MAX_NAMES 24              /* inputs the receiver names itself */
#define RX_BUF 2048
#define TX_BUF 1024               /* packets the receiver has not taken yet (about 40) */
#define SEND_STALL_MS 2000        /* a receiver that takes none of them for this long is dropped */
#define CONNECT_TIMEOUT_MS 1200
#define CONNECT_RETRY_MS 3000
#define CONNECT_BACKOFF_MAX_MS 60000
#define EAGER_MS 90000           /* after a command of the Hub the retry interval stays short: a receiver starts its network late */
#define EVENT_ASK_MS 1000         /* after a command that did not go through the plugin its state is asked, */
#define EVENT_ANSWER_MS 4000      /* the connection is dropped when nothing came by then, */
#define EVENT_STILL_MS 2500       /* and a state that stayed the same is reported once */
#define MAX_PENDING 4
#define POLL_MS 15000
#define SILENCE_MS 40000
#define REPORT_INTERVAL_MS 25000
#define REPORT_MIN_GAP_MS 1100
#define REPORT_SETTLE_MS 400
#define REPORT_COALESCE_MS 2000
#define RELOAD_MS 60000
#define NRI_MAX 65536             /* the receiver's description of itself, about 8 KB */
#define NRI_WAIT_MS 5000          /* one that is not complete by then is given up */
#define NAMES_MS 600000           /* asked again, for an input renamed on the receiver */
#define TOGGLE_WAIT_MS 3000
#define STATES_SIZE 3900          /* MAX_DEVS receivers with the longest texts; plg_state_send() adds its own part and takes 4096 */
#define SIGNAL_SETTLE_MS 1500     /* the receiver takes a moment to detect the new format */
#define POWER_SETTLE_MS 1000
/* MVL: 00-64 on 1 dB-step models, 00-C8 on 0.5 dB-step ones */
#define VOLUME_SCALE 100
#define VOLUME_SCALE_HALF_DB 200

typedef struct {
    char device_id[64];
    char host[128];
    int port;
    char inputs[MAX_INPUTS][64];
    int input_sel[MAX_INPUTS];  /* the SLI code its command selects + 1, 0 not known */
    int ninputs;
    struct { int code; char name[64]; } names[MAX_NAMES]; /* the receiver's own input names */
    int nnames;
    uint64_t last_names_ms;
    uint32_t nri_left;        /* bytes to come of the description being read, 0 none */
    uint64_t nri_until_ms;
    char tag[256];            /* its XML tag being read */
    int tag_len;              /* -1 outside a tag */
    int from_file;
    int seen_in_file;
    int state_plugin;         /* devices.json "stateSource": "plugin": its state is reported */
    int sock;                 /* -1 when not connected */
    int connecting;           /* a connection under way on cfd, until connect_deadline_ms */
    int cfd;
    uint64_t connect_deadline_ms;
    int connect_fails;        /* attempts failed in a row: the retry interval grows */
    plg_msg_t pending[MAX_PENDING]; /* commands waiting for the connection */
    int npending;
    int flushing;             /* running them: one that finds no connection is refused */
    int power;                /* -1 unknown, 0 off, 1 on */
    int muted;                /* -1 unknown, 0, 1 */
    int volume;               /* -1 unknown, 0..200 (MVL hex scale) */
    int volume_scale_cfg;     /* config "volume_scale": 200 for 0.5 dB steps, 0 or 100 otherwise */
    int volume_max_seen;      /* highest MVL read since start (kept across reconnects) */
    int selector;             /* -1 unknown, 0..127 (SLI code) */
    char signal[24];          /* the incoming audio format from IFA, "" unknown */
    char mode[24];            /* the listening mode from IFA, "" unknown */
    uint64_t ask_signal_ms;   /* the input, the power or the mode changed: ask IFA then, 0 not */
    uint64_t toggle_until_ms; /* PowerToggle waiting for the PWRQSTN answer until then, 0 none */
    int toggles;              /* PowerToggles waiting for that answer */
    uint64_t power_hold_until_ms; /* power set from a PWR sent: answers until then only settle it */
    int power_seen;           /* the last PWR answer during that hold */
    char rx[RX_BUF];
    size_t rx_len;
    char tx[TX_BUF];          /* the part of the packets sent that the socket did not take yet */
    size_t tx_len;
    uint64_t tx_since_ms;     /* when the receiver last took some of it */
    uint64_t last_rx_ms;
    uint64_t last_poll_ms;
    uint64_t last_connect_try_ms;
    uint64_t eager_until_ms;  /* a command went to it: retried every CONNECT_RETRY_MS until then */
    uint64_t event_ask_ms;    /* ask the state then, 0 not */
    uint64_t event_answer_ms; /* an answer has to come until then, 0 not waiting */
    uint64_t event_still_ms;  /* report then also without a change, 0 not */
} onkyo_dev_t;

static onkyo_dev_t s_devs[MAX_DEVS];
static int s_ndevs;
static int s_report_dirty;
static uint64_t s_dirty_first_ms;
static uint64_t s_dirty_last_ms;
static uint64_t s_last_report_ms;
static uint64_t s_last_reload_ms;
static uint64_t s_session;
static uint64_t s_seq;

PLG_FN void mark_dirty(void) {
    uint64_t now = plg_mono_ms();
    if (!s_report_dirty) s_dirty_first_ms = now;
    s_dirty_last_ms = now;
    s_report_dirty = 1;
}

/* A receiver that is off has no signal and no listening mode. Those of before are not kept: the
 * report at the next power-on would tell them until the receiver answers IFA. */
PLG_FN void dev_audio_off(onkyo_dev_t *d) {
    d->signal[0] = d->mode[0] = '\0';
    d->ask_signal_ms = 0;
}

PLG_FN void dev_reset_state(onkyo_dev_t *d) {
    d->power = -1;
    d->muted = -1;
    d->volume = -1;
    d->selector = -1;
    d->signal[0] = d->mode[0] = '\0';
    d->ask_signal_ms = 0;
    d->toggle_until_ms = 0;
    d->toggles = 0;
    d->power_hold_until_ms = 0;
    d->power_seen = -1;
    d->event_ask_ms = d->event_answer_ms = d->event_still_ms = 0;
    d->rx_len = 0;
    d->tx_len = 0;
    d->nri_left = 0;
}

static int s_hub_fd = -1;

/* The commands waiting for a connection that will not come */
PLG_FN void dev_refuse_pending(onkyo_dev_t *d) {
    for (int i = 0; i < d->npending; i++) plg_reply(s_hub_fd, &d->pending[i], 0, "receiver did not answer");
    d->npending = 0;
}

PLG_FN void dev_abort_connect(onkyo_dev_t *d) {
    if (!d->connecting) return;
    close(d->cfd);
    d->connecting = 0;
    d->cfd = -1;
}

PLG_FN void dev_close(onkyo_dev_t *d, int report) {
    dev_abort_connect(d);
    dev_refuse_pending(d);
    if (d->sock >= 0) {
        close(d->sock);
        d->sock = -1;
        dev_reset_state(d);
        if (report) mark_dirty();
    }
}

/* ---------------------------------------------------------------- eISCP wire */

/* Packet: "ISCP" + big-endian header size (16) + data size + 01 00 00 00 + data */
PLG_FN size_t eiscp_packet(char *out, size_t out_sz, const char *msg) {
    char data[96];
    int dn = snprintf(data, sizeof(data), "!1%s\r", msg);
    if (dn < 0 || (size_t)dn >= sizeof(data) || (size_t)dn + 16 > out_sz) return 0;
    memcpy(out, "ISCP", 4);
    out[4] = 0; out[5] = 0; out[6] = 0; out[7] = 16;
    out[8] = (char)((dn >> 24) & 0xff);
    out[9] = (char)((dn >> 16) & 0xff);
    out[10] = (char)((dn >> 8) & 0xff);
    out[11] = (char)(dn & 0xff);
    out[12] = 1; out[13] = 0; out[14] = 0; out[15] = 0;
    memcpy(out + 16, data, (size_t)dn);
    return (size_t)dn + 16;
}

/* Write without waiting (the socket is non-blocking): what the socket takes now. 0 or the
 * bytes taken, -1 when the connection failed. */
PLG_FN ssize_t sock_write(int fd, const char *p, size_t len) {
    for (;;) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    }
}

/* Send what waits in d->tx, as much as the socket takes (the poll loop calls it when the
 * socket is writable). -1 and closed when the connection failed. */
PLG_FN int dev_flush_tx(onkyo_dev_t *d) {
    if (d->sock < 0) return -1;
    if (!d->tx_len) return 0;
    ssize_t n = sock_write(d->sock, d->tx, d->tx_len);
    if (n < 0) {
        printf("[-] " ID ": %s:%d closed while sending\n", d->host, d->port);
        dev_close(d, 1);
        return -1;
    }
    if (n > 0) {
        memmove(d->tx, d->tx + n, d->tx_len - (size_t)n);
        d->tx_len -= (size_t)n;
        d->tx_since_ms = plg_mono_ms();
    }
    return 0;
}

/* A packet goes out at once when the socket takes it, else waits in d->tx for the poll
 * loop: a receiver that stops reading never blocks the loop. One whose waiting packets do
 * not fit, or that takes none of them for SEND_STALL_MS (tick_devices), is dropped. */
PLG_FN int dev_send(onkyo_dev_t *d, const char *msg) {
    if (d->sock < 0) return -1;
    char pkt[128];
    size_t n = eiscp_packet(pkt, sizeof(pkt), msg);
    ssize_t sent = 0;
    if (n && !d->tx_len) sent = sock_write(d->sock, pkt, n);
    if (!n || sent < 0 || d->tx_len + (n - (size_t)sent) > sizeof(d->tx)) {
        printf("[-] " ID ": %s:%d %s while sending %s\n", d->host, d->port,
               n && sent >= 0 ? "stopped reading" : "closed", msg);
        dev_close(d, 1);
        return -1;
    }
    if ((size_t)sent < n) {
        if (!d->tx_len) d->tx_since_ms = plg_mono_ms();
        memcpy(d->tx + d->tx_len, pkt + sent, n - (size_t)sent);
        d->tx_len += n - (size_t)sent;
    }
    if (strcasecmp(msg, "PWR00") == 0 || strcasecmp(msg, "PWR01") == 0) {
        /* the power it was turned to, at once: a PowerToggle right after this one turns it
         * back instead of sending the same message again. The receiver's answers to the
         * messages still on their way only settle it when the hold ends. A PowerToggle
         * waiting for the power state is overtaken. */
        int p = msg[4] == '1';
        if (d->power != p) mark_dirty();
        d->power = d->power_seen = p;
        if (!p) dev_audio_off(d);
        d->power_hold_until_ms = plg_mono_ms() + POWER_SETTLE_MS;
        d->toggle_until_ms = 0;
        d->toggles = 0;
    }
    return 0;
}

PLG_FN void dev_queries(onkyo_dev_t *d) {
    static const char *const q[] = {"PWRQSTN", "AMTQSTN", "MVLQSTN", "SLIQSTN", "IFAQSTN"};
    for (size_t i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
        if (dev_send(d, q[i]) != 0) return;
    }
}

/* The wait before the next attempt after `fails` failed ones in a row: 3 s, doubling up
 * to a minute for a receiver that stays off the network */
PLG_FN uint64_t connect_backoff_ms(int fails) {
    uint64_t ms = CONNECT_RETRY_MS;
    for (int i = 1; i < fails && ms < CONNECT_BACKOFF_MAX_MS; i++) ms *= 2;
    return ms < CONNECT_BACKOFF_MAX_MS ? ms : CONNECT_BACKOFF_MAX_MS;
}

PLG_FN void dev_command(onkyo_dev_t *d, int hub_fd, const plg_msg_t *m);

PLG_FN int dev_port(const onkyo_dev_t *d) {
    return d->port > 0 && d->port <= 65535 ? d->port : DEFAULT_PORT;
}

PLG_FN void dev_connect_failed(onkyo_dev_t *d) {
    if (d->connect_fails++ == 0) printf("[-] " ID ": %s:%d does not answer\n", d->host, dev_port(d));
    dev_refuse_pending(d);
}

/* Connected (the socket stays non-blocking: dev_send never waits): the state asked, then
 * the commands that waited for it */
PLG_FN void dev_connected(onkyo_dev_t *d, int fd) {
    uint64_t now = plg_mono_ms();
    d->sock = fd;
    d->connect_fails = 0;
    dev_reset_state(d);
    d->last_rx_ms = now;
    d->last_poll_ms = now;
    printf("[*] " ID ": connected to %s:%d\n", d->host, dev_port(d));
    mark_dirty();
    dev_queries(d);
    plg_msg_t run[MAX_PENDING];
    int n = d->npending;
    memcpy(run, d->pending, sizeof(run[0]) * (size_t)n);
    d->npending = 0;
    d->flushing = 1;
    for (int i = 0; i < n; i++) dev_command(d, s_hub_fd, &run[i]);
    d->flushing = 0;
    d->last_names_ms = now;
    dev_send(d, "NRIQSTN");
}

/* Start a connection without waiting for it: the poll loop finishes it (dev_connect_done)
 * or tick_devices gives up after CONNECT_TIMEOUT_MS. 0 connected or under way, -1 failed
 * at once. A host name is still resolved here (an address needs no lookup). */
PLG_FN int dev_connect_start(onkyo_dev_t *d) {
    if (d->sock >= 0 || d->connecting) return 0;
    if (!d->host[0]) return -1;
    uint64_t now = plg_mono_ms();
    d->last_connect_try_ms = now;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)dev_port(d));
    int fd = -1;
    if (plg_resolve_ipv4(d->host, &sin.sin_addr) == 0) fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        dev_connect_failed(d);
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
        dev_connected(d, fd);
        return 0;
    }
    if (errno != EINPROGRESS) {
        close(fd);
        dev_connect_failed(d);
        return -1;
    }
    d->cfd = fd;
    d->connecting = 1;
    d->connect_deadline_ms = now + CONNECT_TIMEOUT_MS;
    return 0;
}

/* The connection under way became writable or failed */
PLG_FN void dev_connect_done(onkyo_dev_t *d) {
    if (!d->connecting) return;
    int fd = d->cfd, err = 0;
    socklen_t len = sizeof(err);
    d->connecting = 0;
    d->cfd = -1;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
        close(fd);
        dev_connect_failed(d);
        return;
    }
    dev_connected(d, fd);
}

/* ---------------------------------------------------------------- input names */

typedef struct {
    int code;
    const char *name;
    const char *aliases; /* comma-separated, compared without case and punctuation */
} input_map_t;

static const input_map_t s_input_map[] = {
    {0x00, "VCR/DVR", "vcrdvr,vcr,dvr"},
    {0x01, "CBL/SAT", "cblsat,cbl,sat"},
    {0x02, "Game", "game"},
    {0x03, "AUX", "aux,aux1"},
    {0x04, "AUX2", "aux2"},
    {0x05, "PC", "pc"},
    {0x10, "BD/DVD", "bddvd,bd,dvd,bluray"},
    {0x11, "STRM BOX", "strmbox,strm"},
    {0x12, "TV", "tv"},
    {0x20, "TAPE", "tape"},
    {0x22, "PHONO", "phono"},
    {0x23, "TV/CD", "tvcd,cd,tv"}, /* CD before TV: a list with both has TV for SLI 0x12 */
    {0x24, "FM", "fm,tuner"},
    {0x25, "AM", "am,tuner"},
    {0x26, "TUNER", "tuner"},
    {0x27, "Music Server", "musicserver"},
    {0x28, "Internet Radio", "internetradio"},
    {0x29, "USB", "usb"},
    {0x2B, "NET", "net,network"},
    {0x2C, "Port", "port"},
    {0x2E, "Bluetooth", "bluetooth"},
};

PLG_FN void norm_name(const char *in, char *out, size_t out_sz) {
    size_t o = 0;
    for (; in && *in && o + 1 < out_sz; in++) {
        unsigned char c = (unsigned char)*in;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[o++] = (char)c;
    }
    out[o] = '\0';
}

PLG_FN const input_map_t *input_by_code(int code) {
    for (size_t i = 0; i < sizeof(s_input_map) / sizeof(s_input_map[0]); i++) {
        if (s_input_map[i].code == code) return &s_input_map[i];
    }
    return NULL;
}

/* The entry of the configured input list with this name, NULL when none. One whose command
 * selects another input is not it, whatever its name. */
PLG_FN const char *input_listed(const onkyo_dev_t *d, int code, const char *name) {
    char want[64], got[64];
    norm_name(name, want, sizeof(want));
    for (int i = 0; i < d->ninputs; i++) {
        if (d->input_sel[i] && d->input_sel[i] != code + 1) continue;
        norm_name(d->inputs[i], got, sizeof(got));
        /* a name with no ASCII letter or digit is compared as it is */
        if (want[0] ? strcmp(got, want) == 0 : strcmp(d->inputs[i], name) == 0) return d->inputs[i];
    }
    return NULL;
}

/* The input name to report for an SLI code. A device with an input list: its entry whose
 * command selects this input, else the one with the receiver's own name, the eISCP name or
 * an alias of it (the Hub drops a name that is not in the list). Without a list: the
 * receiver's own name, else the eISCP name. -1 to omit. */
PLG_FN int input_name_for(const onkyo_dev_t *d, int code, char *out, size_t out_sz) {
    const input_map_t *m = input_by_code(code);
    const char *own = NULL, *name = NULL;
    for (int i = 0; i < d->nnames; i++) if (d->names[i].code == code) own = d->names[i].name;
    if (d->ninputs <= 0) {
        name = own ? own : m ? m->name : NULL;
    } else {
        for (int i = 0; i < d->ninputs && !name; i++) if (d->input_sel[i] == code + 1) name = d->inputs[i];
        if (!name && own) name = input_listed(d, code, own);
        if (!name && m) name = input_listed(d, code, m->name);
        char list[160];
        snprintf(list, sizeof(list), "%s", m && !name ? m->aliases : "");
        for (char *tok = strtok(list, ","); tok && !name; tok = strtok(NULL, ",")) name = input_listed(d, code, tok);
    }
    if (!name) return -1;
    snprintf(out, out_sz, "%s", name);
    return 0;
}

/* The Hub refuses a whole report entry over text that is not UTF-8, or has control characters */
PLG_FN int text_ok(const char *s) {
    static const unsigned min[4] = {0, 0x80, 0x800, 0x10000};
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p++;
        int more = c < 0x80 ? 0 : c >= 0xc0 && c < 0xe0 ? 1 : c >= 0xe0 && c < 0xf0 ? 2 : c >= 0xf0 && c < 0xf8 ? 3 : -1;
        if (more < 0) return 0;
        unsigned cp = more ? c & (0x3fu >> more) : c;
        for (int i = 0; i < more; i++, p++) {
            if ((*p & 0xc0) != 0x80) return 0;
            cp = cp << 6 | (*p & 0x3fu);
        }
        if (cp < min[more] || cp < 0x20 || (cp >= 0x7f && cp < 0xa0) || (cp >= 0xd800 && cp < 0xe000) || cp > 0x10ffff) return 0;
    }
    return 1;
}

/* The value of an attribute of an XML tag, its entities undone. 0, or -1 when it is missing
 * or does not fit. */
PLG_FN int tag_attr(const char *tag, const char *key, char *out, size_t out_sz) {
    static const char *const ent[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
    char find[32];
    snprintf(find, sizeof(find), " %s=\"", key);
    const char *p = strstr(tag, find);
    if (!p) return -1;
    p += strlen(find);
    size_t o = 0;
    while (*p && *p != '"') {
        char c = *p;
        size_t len = 1;
        for (size_t i = 0; c == '&' && i < sizeof(ent) / sizeof(ent[0]); i++) {
            if (strncmp(p, ent[i][0], strlen(ent[i][0])) != 0) continue;
            c = ent[i][1][0];
            len = strlen(ent[i][0]);
            break;
        }
        if (o + 1 >= out_sz) return -1;
        out[o++] = c;
        p += len;
    }
    out[o] = '\0';
    return *p == '"' ? 0 : -1;
}

/* <selector id="11" value="1" name="Apple TV" .../>: the receiver's name of an input */
PLG_FN void names_tag(onkyo_dev_t *d) {
    char id[8], raw[64], *name = raw, *end = NULL;
    if (strncmp(d->tag, "selector ", 9) != 0 || tag_attr(d->tag, "id", id, sizeof(id)) != 0) return;
    long code = strtol(id, &end, 16);
    if (end == id || *end || code < 0 || code > 127) return; /* 80 is "Source", no input */
    if (tag_attr(d->tag, "name", raw, sizeof(raw)) != 0 || !text_ok(raw)) return;
    while (*name == ' ') name++;
    for (size_t n = strlen(name); n && name[n - 1] == ' '; n--) name[n - 1] = '\0';
    if (!name[0]) return;
    int i = 0;
    while (i < d->nnames && d->names[i].code != code) i++;
    if (i == MAX_NAMES) return;
    if (i == d->nnames) {
        d->nnames++;
        d->names[i].code = (int)code;
        d->names[i].name[0] = '\0';
    }
    if (strcmp(d->names[i].name, name) == 0) return;
    snprintf(d->names[i].name, sizeof(d->names[i].name), "%s", name);
    mark_dirty();
}

/* The next bytes of the description (NRI, an XML text too long to keep): its tags one by one */
PLG_FN void names_feed(onkyo_dev_t *d, const char *p, size_t n) {
    for (; n; p++, n--) {
        if (*p == '<') {
            d->tag_len = 0;
        } else if (d->tag_len >= 0 && *p == '>') {
            d->tag[d->tag_len] = '\0';
            d->tag_len = -1;
            names_tag(d);
        } else if (d->tag_len >= 0) {
            if (d->tag_len + 1 < (int)sizeof(d->tag)) d->tag[d->tag_len++] = *p;
            else d->tag_len = -1; /* too long for a selector */
        }
    }
}

/* ---------------------------------------------------------------- state */

/* The receiver's MVL range: 0-200 when configured so or once it reported more than 100
 * (0.5 dB-step models), else 0-100 */
PLG_FN int dev_volume_scale(const onkyo_dev_t *d) {
    return d->volume_scale_cfg > VOLUME_SCALE || d->volume_max_seen > VOLUME_SCALE ? VOLUME_SCALE_HALF_DB
                                                                                   : VOLUME_SCALE;
}

/* config "volume_scale" as kept: 200 for 0.5 dB steps, 100 for 1 dB, 0 unset (found from MVL) */
PLG_FN int parse_volume_scale(long v) {
    return v > VOLUME_SCALE ? VOLUME_SCALE_HALF_DB : v > 0 ? VOLUME_SCALE : 0;
}

/* The reported volume (0-1 on the receiver's scale) in thousandths */
PLG_FN int volume_milli(const onkyo_dev_t *d) {
    int scale = dev_volume_scale(d);
    return (int)(((long)d->volume * 1000 + scale / 2) / scale);
}

/* The MVL value for a Volume command's 0-100 (the reported volume x 100) */
PLG_FN int volume_to_mvl(const onkyo_dev_t *d, long value) {
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    return (int)((value * dev_volume_scale(d) + 50) / 100);
}

/* The message that turns a known receiver state (1 on, 0 off) the other way */
PLG_FN const char *power_toggle_msg(int power) {
    return power == 1 ? "PWR00" : power == 0 ? "PWR01" : NULL;
}

/* A PowerToggle with the power state unknown: the next PWR answer, if it comes in time,
 * says which way to turn it; an odd number of toggles by then turns it, an even one does
 * not. 1 when the power state has to be asked (no toggle waiting yet). 0 is never a
 * deadline. */
PLG_FN int toggle_arm(onkyo_dev_t *d) {
    uint64_t now = plg_mono_ms();
    int ask = !d->toggle_until_ms || now >= d->toggle_until_ms;
    if (ask) {
        d->toggle_until_ms = now + TOGGLE_WAIT_MS;
        d->toggles = 0;
    }
    d->toggles++;
    return ask;
}

/* PowerToggle: 0 sent (or waiting for the power state), -1 the receiver did not take it */
PLG_FN int dev_power_toggle(onkyo_dev_t *d) {
    if (d->power >= 0) return dev_send(d, power_toggle_msg(d->power));
    if (toggle_arm(d) && dev_send(d, "PWRQSTN") != 0) return -1;
    return 0;
}

/* The end of the hold after a PWR sent: the last answer is the power state */
PLG_FN void dev_settle_power(onkyo_dev_t *d, uint64_t now) {
    if (!d->power_hold_until_ms || now < d->power_hold_until_ms) return;
    d->power_hold_until_ms = 0;
    if (d->power != d->power_seen) {
        d->power = d->power_seen;
        mark_dirty();
    }
    if (d->power == 0) dev_audio_off(d);
    else if (d->power == 1) d->ask_signal_ms = now + SIGNAL_SETTLE_MS;
}

/* IFA<input>,<format>,<rate>,<channels>,<listening mode>,<channels out>,... The signal is a short
 * text, "Dolby D+ 5.1" or "PCM 2.0"; without a digital format the input's name ("Analog"). "" for
 * "N/A". Both have at most 23 characters, as the Hub takes them. */
PLG_FN void parse_audio_info(const char *arg, char signal[24], char mode[24]) {
    char f[5][32];
    memset(f, 0, sizeof(f));
    for (int i = 0; i < 5 && *arg; i++) {
        size_t n = strcspn(arg, ","), s = 0, e = n;
        while (s < e && arg[s] == ' ') s++;
        while (e > s && arg[e - 1] == ' ') e--;
        for (size_t k = s; k < e; k++) if ((unsigned char)arg[k] < 0x20 || (unsigned char)arg[k] >= 0x7f) e = s; /* printable ASCII only */
        if (e - s < sizeof(f[i]) && !(e - s == 3 && strncasecmp(arg + s, "N/A", 3) == 0)) memcpy(f[i], arg + s, e - s);
        arg += n;
        if (*arg == ',') arg++;
    }
    size_t cl = strlen(f[3]);
    if (cl > 3 && strcmp(f[3] + cl - 3, " ch") == 0) f[3][cl - 3] = '\0';
    if (!f[1][0]) snprintf(signal, 24, "%.23s", f[0]);
    else if (!f[3][0]) snprintf(signal, 24, "%.23s", f[1]);
    else snprintf(signal, 24, "%.15s %.7s", f[1], f[3]);
    snprintf(mode, 24, "%.23s", f[4]);
}

PLG_FN void apply_message(onkyo_dev_t *d, const char *msg) {
    if (strlen(msg) < 3) return;
    const char *arg = msg + 3;
    int old_power = d->power, old_muted = d->muted, old_vol = d->volume, old_sel = d->selector;
    int audio_changed = 0;
    if (strncasecmp(msg, "PWR", 3) == 0) {
        int p = strncmp(arg, "01", 2) == 0 ? 1 : strncmp(arg, "00", 2) == 0 ? 0 : -1;
        uint64_t now = plg_mono_ms();
        if (d->toggle_until_ms) {
            /* any PWR answer ends the wait (N/A included); a late one toggles nothing */
            int in_time = now < d->toggle_until_ms;
            int odd = d->toggles % 2;
            d->toggle_until_ms = 0;
            d->toggles = 0;
            d->power = p;
            if (in_time && p >= 0 && odd) dev_send(d, power_toggle_msg(p));
        } else if (d->power_hold_until_ms && now < d->power_hold_until_ms) {
            d->power_seen = p;
        } else {
            d->power_hold_until_ms = 0;
            d->power = p;
        }
    } else if (strncasecmp(msg, "AMT", 3) == 0) {
        d->muted = strncmp(arg, "01", 2) == 0 ? 1 : strncmp(arg, "00", 2) == 0 ? 0 : -1;
    } else if (strncasecmp(msg, "MVL", 3) == 0) {
        if (!arg[0] || strcasecmp(arg, "N/A") == 0) {
            d->volume = -1;
        } else {
            char *end = NULL;
            long v = strtol(arg, &end, 16);
            if (end && end != arg && *end == '\0' && v >= 0) {
                if (v > VOLUME_SCALE_HALF_DB) {
                    printf("[-] " ID ": %s:%d reports MVL%s, above the 0-200 range: read as 200\n",
                           d->host, d->port, arg);
                    v = VOLUME_SCALE_HALF_DB;
                }
                if (v > VOLUME_SCALE && d->volume_max_seen <= VOLUME_SCALE && d->volume_scale_cfg <= VOLUME_SCALE) {
                    printf("[*] " ID ": %s:%d reports MVL%s: 0.5 dB steps, volume scale 0-200\n",
                           d->host, d->port, arg);
                }
                if (v > d->volume_max_seen) d->volume_max_seen = (int)v;
                d->volume = (int)v;
            }
        }
    } else if (strncasecmp(msg, "SLI", 3) == 0) {
        if (!arg[0] || strcasecmp(arg, "N/A") == 0) {
            d->selector = -1;
        } else {
            char *end = NULL;
            long v = strtol(arg, &end, 16);
            if (end && end != arg && *end == '\0' && v >= 0 && v <= 127) d->selector = (int)v;
        }
    } else if (strncasecmp(msg, "IFA", 3) == 0 && d->power != 0) { /* off: nothing to tell, a late answer is not kept */
        char sig[sizeof(d->signal)], mode[sizeof(d->mode)];
        parse_audio_info(arg, sig, mode);
        audio_changed = strcmp(sig, d->signal) != 0 || strcmp(mode, d->mode) != 0;
        memcpy(d->signal, sig, sizeof(sig));
        memcpy(d->mode, mode, sizeof(mode));
    }
    /* not every model tells a new format by itself: asked when the input or the power changes,
     * not while the receiver is off */
    if (d->power == 0) dev_audio_off(d);
    else if (d->selector != old_sel || d->power != old_power || strncasecmp(msg, "LMD", 3) == 0)
        d->ask_signal_ms = plg_mono_ms() + SIGNAL_SETTLE_MS;
    if (d->power != old_power || d->muted != old_muted || d->volume != old_vol || d->selector != old_sel || audio_changed) {
        mark_dirty();
    }
}

/* Parse complete packets from d->rx, keeping an incomplete tail for the next read. */
PLG_FN void process_rx(onkyo_dev_t *d) {
    if (d->nri_left && plg_mono_ms() > d->nri_until_ms) d->nri_left = 0; /* the rest never came */
    for (;;) {
        if (d->nri_left) {
            size_t n = d->rx_len < d->nri_left ? d->rx_len : d->nri_left;
            names_feed(d, d->rx, n);
            memmove(d->rx, d->rx + n, d->rx_len - n);
            d->rx_len -= n;
            d->nri_left -= (uint32_t)n;
            if (d->nri_left) return;
        }
        size_t start = 0;
        while (start + 4 <= d->rx_len && memcmp(d->rx + start, "ISCP", 4) != 0) start++;
        if (start + 4 > d->rx_len) {
            size_t keep = d->rx_len < 3 ? d->rx_len : 3;
            if (keep && d->rx_len > keep) memmove(d->rx, d->rx + d->rx_len - keep, keep);
            d->rx_len = keep;
            return;
        }
        if (start > 0) {
            memmove(d->rx, d->rx + start, d->rx_len - start);
            d->rx_len -= start;
        }
        if (d->rx_len < 16) return;
        const unsigned char *h = (const unsigned char *)d->rx;
        uint32_t hdr = ((uint32_t)h[4] << 24) | ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7];
        uint32_t size = ((uint32_t)h[8] << 24) | ((uint32_t)h[9] << 16) | ((uint32_t)h[10] << 8) | h[11];
        if (hdr >= 16 && hdr <= 256 && size > 5 && size <= NRI_MAX) {
            if (d->rx_len < (size_t)hdr + 5) return;
            if (memcmp(d->rx + hdr, "!1NRI", 5) == 0) { /* read as it comes, whatever its length */
                memmove(d->rx, d->rx + hdr, d->rx_len - hdr);
                d->rx_len -= hdr;
                d->nri_left = size;
                d->nri_until_ms = plg_mono_ms() + NRI_WAIT_MS;
                d->tag_len = -1;
                continue;
            }
        }
        if (hdr < 16 || hdr > 256 || size == 0 || size > 1024) {
            memmove(d->rx, d->rx + 4, d->rx_len - 4);
            d->rx_len -= 4;
            continue;
        }
        if (d->rx_len < (size_t)hdr + size) return;
        const char *data = d->rx + hdr;
        if (data[0] == '!') {
            char msg[128];
            size_t j = 0;
            for (size_t i = 2; i < size && j + 1 < sizeof(msg); i++) {
                unsigned char c = (unsigned char)data[i];
                if (c == 0x1a || c == '\r' || c == '\n' || c == 0) break;
                if (c >= 0x20) msg[j++] = (char)c;
            }
            msg[j] = '\0';
            if (j >= 3) apply_message(d, msg);
        }
        size_t total = (size_t)hdr + size;
        if (d->sock < 0) return; /* a send made while applying the message failed */
        memmove(d->rx, d->rx + total, d->rx_len - total);
        d->rx_len -= total;
    }
}

/* Bytes read from the receiver: added to d->rx as room allows, parsed as they come. A
 * packet is at most 256 + 1024 bytes and process_rx() leaves only an incomplete one, so
 * there is always room and a packet split across a full buffer is not lost. */
PLG_FN void dev_rx_feed(onkyo_dev_t *d, const char *data, size_t n) {
    while (n > 0) {
        size_t room = sizeof(d->rx) - d->rx_len;
        size_t take = n < room ? n : room;
        memcpy(d->rx + d->rx_len, data, take);
        d->rx_len += take;
        data += take;
        n -= take;
        int open = d->sock >= 0;
        process_rx(d);
        if (open && d->sock < 0) return; /* a send made while applying a message failed */
        if (d->rx_len == sizeof(d->rx)) d->rx_len = 0; /* not a packet: cannot be parsed */
    }
}

/* ---------------------------------------------------------------- devices.json */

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

PLG_FN int parse_config_obj(jcur *j, char *host, size_t host_sz, int *port, int *volume_scale) {
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == '}') {
        j->p++;
        return 0;
    }
    for (;;) {
        char key[64];
        if (j_str(j, key, sizeof(key)) != 0) return -1;
        j_ws(j);
        if (*j->p != ':') return -1;
        j->p++;
        if (strcmp(key, "host") == 0 || strcmp(key, "ip_address") == 0 || strcmp(key, "address") == 0) {
            if (!j_null(j) && j_str(j, host, host_sz) != 0) return -1;
        } else if (strcmp(key, "port") == 0) {
            if (!j_null(j) && j_int(j, port) != 0) return -1;
        } else if (strcmp(key, "volume_scale") == 0) {
            int v = 0;
            if (!j_null(j) && j_int(j, &v) != 0) return -1;
            *volume_scale = parse_volume_scale(v);
        } else if (j_skip_value(j) != 0) {
            return -1;
        }
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == '}') {
            j->p++;
            return 0;
        }
        return -1;
    }
}

PLG_FN const char *cmd_to_eiscp(const char *cmd);

PLG_FN int parse_inputs_arr(jcur *j, onkyo_dev_t *d) {
    j_ws(j);
    if (*j->p != '[') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == ']') {
        j->p++;
        return 0;
    }
    for (;;) {
        char name[64] = "", command[64] = "";
        if (!j_null(j)) {
            if (*j->p != '{') return -1;
            j->p++;
            j_ws(j);
            if (*j->p == '}') {
                j->p++;
            } else {
                for (;;) {
                    char key[64];
                    if (j_str(j, key, sizeof(key)) != 0) return -1;
                    j_ws(j);
                    if (*j->p != ':') return -1;
                    j->p++;
                    if (strcmp(key, "name") == 0) {
                        if (!j_null(j) && j_str(j, name, sizeof(name)) != 0) return -1;
                    } else if (strcmp(key, "command") == 0 && (j_ws(j), *j->p == '"')) {
                        if (j_str(j, command, sizeof(command)) != 0) return -1;
                    } else if (j_skip_value(j) != 0) {
                        return -1;
                    }
                    j_ws(j);
                    if (*j->p == ',') {
                        j->p++;
                        continue;
                    }
                    if (*j->p == '}') {
                        j->p++;
                        break;
                    }
                    return -1;
                }
            }
        }
        if (name[0] && d->ninputs < MAX_INPUTS) {
            const char *msg = cmd_to_eiscp(command);
            d->input_sel[d->ninputs] = msg && plg_prefix(msg, "SLI") ? (int)strtol(msg + 3, NULL, 16) + 1 : 0;
            snprintf(d->inputs[d->ninputs++], 64, "%s", name);
        }
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == ']') {
            j->p++;
            return 0;
        }
        return -1;
    }
}

/* 1 = a device of this plugin, 0 = another device (skip), -1 = malformed */
PLG_FN int parse_device_obj(jcur *j, onkyo_dev_t *d) {
    memset(d, 0, sizeof(*d));
    d->sock = d->cfd = -1;
    d->port = DEFAULT_PORT;
    d->power = d->muted = d->volume = d->selector = -1;
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    char plugin[64] = "", type[64] = "", state_source[32] = "";
    if (*j->p != '}') {
        for (;;) {
            char key[64];
            if (j_str(j, key, sizeof(key)) != 0) return -1;
            j_ws(j);
            if (*j->p != ':') return -1;
            j->p++;
            if (strcmp(key, "id") == 0 || strcmp(key, "deviceId") == 0) {
                if (!j_null(j) && j_scalar_str(j, d->device_id, sizeof(d->device_id)) != 0) return -1;
            } else if (strcmp(key, "plugin") == 0) {
                if (!j_null(j) && j_str(j, plugin, sizeof(plugin)) != 0) return -1;
            } else if (strcmp(key, "type") == 0) {
                if (!j_null(j) && j_str(j, type, sizeof(type)) != 0) return -1;
            } else if (strcmp(key, "stateSource") == 0) {
                if (!j_null(j) && j_str(j, state_source, sizeof(state_source)) != 0) return -1;
            } else if (strcmp(key, "config") == 0) {
                if (!j_null(j) &&
                    parse_config_obj(j, d->host, sizeof(d->host), &d->port, &d->volume_scale_cfg) != 0) {
                    return -1;
                }
            } else if (strcmp(key, "inputs") == 0) {
                if (!j_null(j) && parse_inputs_arr(j, d) != 0) return -1;
            } else if (j_skip_value(j) != 0) {
                return -1;
            }
            j_ws(j);
            if (*j->p == ',') {
                j->p++;
                continue;
            }
            if (*j->p == '}') {
                j->p++;
                break;
            }
            return -1;
        }
    } else {
        j->p++;
    }
    if (d->port <= 0 || d->port > 65535) d->port = DEFAULT_PORT;
    d->state_plugin = strcmp(state_source, "plugin") == 0;
    return (strcasecmp(plugin, ID) == 0 || strcasecmp(type, "plugin:" ID) == 0) ? 1 : 0;
}

PLG_FN int parse_devices_json(const char *json, onkyo_dev_t *out, int max, int *count) {
    jcur j = {json};
    *count = 0;
    j_ws(&j);
    if (*j.p != '{') return -1;
    j.p++;
    j_ws(&j);
    if (*j.p == '}') {
        j.p++;
        return 0;
    }
    for (;;) {
        char key[64];
        if (j_str(&j, key, sizeof(key)) != 0) return -1;
        j_ws(&j);
        if (*j.p != ':') return -1;
        j.p++;
        if (strcmp(key, "devices") == 0) {
            j_ws(&j);
            if (*j.p != '[') return -1;
            j.p++;
            j_ws(&j);
            if (*j.p == ']') {
                j.p++;
            } else {
                for (;;) {
                    onkyo_dev_t tmp;
                    int r = parse_device_obj(&j, &tmp);
                    if (r < 0) return -1;
                    if (r == 1 && *count < max) out[(*count)++] = tmp;
                    j_ws(&j);
                    if (*j.p == ',') {
                        j.p++;
                        continue;
                    }
                    if (*j.p == ']') {
                        j.p++;
                        break;
                    }
                    return -1;
                }
            }
        } else if (j_skip_value(&j) != 0) {
            return -1;
        }
        j_ws(&j);
        if (*j.p == ',') {
            j.p++;
            continue;
        }
        if (*j.p == '}') {
            j.p++;
            return 0;
        }
        return -1;
    }
}

PLG_FN onkyo_dev_t *dev_find_by_id(const char *id) {
    if (!id || !id[0]) return NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].device_id, id) == 0) return &s_devs[i];
    }
    return NULL;
}

PLG_FN onkyo_dev_t *dev_find_by_host(const char *host, int port) {
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].host, host) == 0 && (port <= 0 || s_devs[i].port == port)) return &s_devs[i];
    }
    return NULL;
}

PLG_FN onkyo_dev_t *dev_add(void) {
    if (s_ndevs >= MAX_DEVS) return NULL;
    onkyo_dev_t *d = &s_devs[s_ndevs++];
    memset(d, 0, sizeof(*d));
    d->sock = d->cfd = -1;
    d->port = DEFAULT_PORT;
    d->power = d->muted = d->volume = d->selector = -1;
    return d;
}

/* devices.json holds every Hub device, learned IR codes included: no small cap */
#define DEVICES_FILE_MAX (16L * 1024 * 1024)
static char s_file_problem[192];   /* the last problem logged, "" after a good read */
static int s_file_read;            /* the identity below is of a file read and parsed */
static struct stat s_file_st;

/* Logged once until it changes or the file is read: the reload runs every minute */
PLG_FN void devices_file_problem(const char *path, const char *what) {
    char line[192];
    snprintf(line, sizeof(line), "%s: %s", path, what);
    if (strcmp(line, s_file_problem) == 0) return;
    snprintf(s_file_problem, sizeof(s_file_problem), "%s", line);
    printf("[-] " ID ": %s, receivers not read\n", line);
}

/* Read devices.json (HARMONY_DEVICES_FILE in tests, /data/harmony/config/devices.json on
 * the Hub): every device of this plugin with its address and configured input names.
 * Not parsed again while the file is unchanged. */
PLG_FN void load_devices_file(void) {
    const char *env = getenv("HARMONY_DEVICES_FILE");
    const char *path = env && env[0] ? env : "/data/harmony/config/devices.json";
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        devices_file_problem(path, strerror(errno));
        return;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0) {
        devices_file_problem(path, strerror(errno));
        fclose(fp);
        return;
    }
    if (s_file_read && st.st_ino == s_file_st.st_ino && st.st_size == s_file_st.st_size &&
        st.st_mtim.tv_sec == s_file_st.st_mtim.tv_sec && st.st_mtim.tv_nsec == s_file_st.st_mtim.tv_nsec) {
        fclose(fp);
        return;
    }
    if (st.st_size <= 0 || st.st_size > DEVICES_FILE_MAX) {
        char what[64];
        snprintf(what, sizeof(what), st.st_size <= 0 ? "empty" : "larger than %ld MiB",
                 DEVICES_FILE_MAX / (1024 * 1024));
        devices_file_problem(path, what);
        fclose(fp);
        return;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) {
        devices_file_problem(path, "out of memory");
        fclose(fp);
        return;
    }
    size_t got = fread(buf, 1, sz, fp);
    fclose(fp);
    buf[got] = '\0';
    onkyo_dev_t tmp[MAX_DEVS];
    int nt = 0;
    int ok = parse_devices_json(buf, tmp, MAX_DEVS, &nt) == 0;
    free(buf);
    if (!ok) {
        devices_file_problem(path, "not a valid devices file");
        return;
    }
    s_file_problem[0] = '\0';
    s_file_read = 1;
    s_file_st = st;
    for (int i = 0; i < s_ndevs; i++) s_devs[i].seen_in_file = 0;
    for (int i = 0; i < nt; i++) {
        onkyo_dev_t *t = &tmp[i];
        if (!t->device_id[0]) continue;
        onkyo_dev_t *d = dev_find_by_id(t->device_id);
        if (!d) d = dev_add();
        if (!d) continue;
        int changed = !d->from_file || strcmp(d->host, t->host) != 0 || d->port != t->port;
        snprintf(d->device_id, sizeof(d->device_id), "%s", t->device_id);
        snprintf(d->host, sizeof(d->host), "%s", t->host);
        d->port = t->port;
        d->ninputs = t->ninputs;
        if (d->volume_scale_cfg != t->volume_scale_cfg || d->state_plugin != t->state_plugin) mark_dirty();
        d->state_plugin = t->state_plugin;
        d->volume_scale_cfg = t->volume_scale_cfg;
        memcpy(d->inputs, t->inputs, sizeof(d->inputs));
        memcpy(d->input_sel, t->input_sel, sizeof(d->input_sel));
        d->from_file = 1;
        d->seen_in_file = 1;
        if (changed) {
            /* reported even if it never connects: a receiver offline from the start is
             * announced as unavailable, not left out until another one connects */
            dev_close(d, 1);
            d->nnames = 0; /* another receiver has its own */
            d->last_connect_try_ms = 0;
            d->connect_fails = 0;
            mark_dirty();
        }
    }
    for (int i = 0; i < s_ndevs;) {
        if (s_devs[i].from_file && !s_devs[i].seen_in_file) {
            dev_close(&s_devs[i], 1);
            mark_dirty();
            s_devs[i] = s_devs[s_ndevs - 1];
            s_ndevs--;
        } else {
            i++;
        }
    }
}

/* The device a command is for, by id then by address, added when new. NULL when the
 * command names neither (nothing to add) or every slot is taken. A device read from
 * devices.json keeps the file's address: a command may spell it differently (host name
 * or IP), and taking it would make the next reload reconnect to the file's one. */
PLG_FN onkyo_dev_t *dev_upsert(const char *id, const char *host, int port) {
    if ((!id || !id[0]) && (!host || !host[0])) return NULL;
    onkyo_dev_t *d = id && id[0] ? dev_find_by_id(id) : NULL;
    if (!d && host && host[0]) d = dev_find_by_host(host, port);
    if (!d) {
        d = dev_add();
        if (!d) return NULL;
        snprintf(d->device_id, sizeof(d->device_id), "%s", id ? id : "");
        d->from_file = 0;
        if (d->device_id[0]) mark_dirty();
    }
    if (d->from_file) return d;
    if (host && host[0]) {
        int newport = port > 0 && port <= 65535 ? port : (d->port > 0 ? d->port : DEFAULT_PORT);
        if (!d->host[0] || strcmp(d->host, host) != 0 || d->port != newport) {
            dev_close(d, 1);
            d->nnames = 0;
            snprintf(d->host, sizeof(d->host), "%s", host);
            d->port = newport;
            d->last_connect_try_ms = 0;
            d->connect_fails = 0;
        }
    } else if (port > 0 && port <= 65535) {
        d->port = port;
    }
    return d;
}

/* ---------------------------------------------------------------- state reports */

PLG_FN void sb_add(char *b, size_t sz, size_t *pos, const char *fmt, ...) {
    if (*pos + 1 >= sz) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b + *pos, sz - *pos, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t left = sz - 1 - *pos;
    *pos += (size_t)n < left ? (size_t)n : left;
}

/* The states array of a report: the receivers whose state source is this plugin
 * (devices.json "stateSource": "plugin"); the Hub refuses an entry for any other device.
 * Returns how many it holds. */
PLG_FN int build_states(char *states, size_t states_sz) {
    size_t pos = 0;
    int count = 0;
    sb_add(states, states_sz, &pos, "[");
    int first = 1;
    for (int i = 0; i < s_ndevs; i++) {
        onkyo_dev_t *d = &s_devs[i];
        if (!d->device_id[0] || !d->state_plugin) continue;
        count++;
        char id_esc[96];
        plg_json_escape(d->device_id, id_esc, sizeof(id_esc));
        const char *comma = first ? "" : ",";
        first = 0;
        if (d->sock < 0) {
            sb_add(states, states_sz, &pos,
                   "%s{\"device\":\"%s\",\"available\":false,\"power\":\"unknown\"}", comma, id_esc);
            continue;
        }
        const char *power = d->power == 1 ? "on" : d->power == 0 ? "off" : "unknown";
        sb_add(states, states_sz, &pos,
               "%s{\"device\":\"%s\",\"available\":true,\"power\":\"%s\"", comma, id_esc, power);
        if (d->volume >= 0) {
            int milli = volume_milli(d);
            sb_add(states, states_sz, &pos, ",\"volume\":%d.%03d", milli / 1000, milli % 1000);
            /* the number on the receiver's display: MVL counts halves on a 0.5 dB-step one */
            if (dev_volume_scale(d) == VOLUME_SCALE) sb_add(states, states_sz, &pos, ",\"volumeText\":\"%d\"", d->volume);
            else sb_add(states, states_sz, &pos, ",\"volumeText\":\"%d%s\"", d->volume / 2, d->volume % 2 ? ".5" : "");
        }
        if (d->muted >= 0) {
            sb_add(states, states_sz, &pos, ",\"muted\":%s", d->muted ? "true" : "false");
        }
        if (d->signal[0]) {
            char esc[80];
            plg_json_escape(d->signal, esc, sizeof(esc));
            sb_add(states, states_sz, &pos, ",\"signal\":\"%s\"", esc);
        }
        if (d->mode[0]) {
            char esc[80];
            plg_json_escape(d->mode, esc, sizeof(esc));
            sb_add(states, states_sz, &pos, ",\"soundMode\":\"%s\"", esc);
        }
        if (d->selector >= 0) {
            char name[64];
            if (input_name_for(d, d->selector, name, sizeof(name)) == 0) {
                char esc[128];
                plg_json_escape(name, esc, sizeof(esc));
                sb_add(states, states_sz, &pos, ",\"input\":\"%s\"", esc);
            }
        }
        sb_add(states, states_sz, &pos, "}");
    }
    sb_add(states, states_sz, &pos, "]");
    return count;
}

PLG_FN void send_state_report(int hub_fd, uint64_t now) {
    char states[STATES_SIZE];
    if (build_states(states, sizeof(states)) == 0) {
        /* no receiver reports its state through this plugin: nothing to send */
        s_last_report_ms = now;
        s_report_dirty = 0;
        return;
    }
    if (plg_state_send(hub_fd, ID, s_session, ++s_seq, states) == 0) {
        s_last_report_ms = now;
        s_report_dirty = 0;
    }
}

PLG_FN void maybe_report(int hub_fd) {
    if (s_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (!s_report_dirty) {
        if (s_last_report_ms && now - s_last_report_ms >= REPORT_INTERVAL_MS) send_state_report(hub_fd, now);
        return;
    }
    if (s_last_report_ms && now - s_last_report_ms < REPORT_MIN_GAP_MS) return;
    if (now - s_dirty_last_ms < REPORT_SETTLE_MS && now - s_dirty_first_ms < REPORT_COALESCE_MS) return;
    send_state_report(hub_fd, now);
}

/* ---------------------------------------------------------------- commands */

static const struct { const char *cmd; const char *msg; } s_cmd_map[] = {
    {"InputVcr/Dvr", "SLI00"},
    {"InputCbl/Sat", "SLI01"},
    {"InputGame", "SLI02"},
    {"InputAux", "SLI03"},
    {"InputAux2", "SLI04"},
    {"InputPc", "SLI05"},
    {"InputPC", "SLI05"},
    {"InputBd/Dvd", "SLI10"},
    {"InputBluRay", "SLI10"},
    {"InputStrmBox", "SLI11"},
    {"InputTV", "SLI12"},
    {"InputTape", "SLI20"},
    {"InputPhono", "SLI22"},
    {"InputTv/Cd", "SLI23"},
    {"InputCable", "SLI01"},
    {"InputFm", "SLI24"},
    {"InputAm", "SLI25"},
    {"InputTuner", "SLI24"},
    {"InputMusicServer", "SLI27"},
    {"InputInternetRadio", "SLI28"},
    {"InputUsb", "SLI29"},
    {"InputNet", "SLI2B"},
    {"InputNetwork", "SLI2B"},
    {"InputPort", "SLI2C"},
    {"InputBluetooth", "SLI2E"},
    /* on-screen menu */
    {"Setup", "OSDMENU"},
    {"Menu", "OSDMENU"},
    {"QuickMenu", "OSDQUICK"},
    {"DirectionUp", "OSDUP"},
    {"DirectionDown", "OSDDOWN"},
    {"DirectionLeft", "OSDLEFT"},
    {"DirectionRight", "OSDRIGHT"},
    {"Enter", "OSDENTER"},
    {"Select", "OSDENTER"},
    {"Return", "OSDEXIT"},
    {"Back", "OSDEXIT"},
    {"Exit", "OSDEXIT"},
    /* listening modes */
    {"ListenModeUp", "LMDUP"},
    {"ListenModeDown", "LMDDOWN"},
    {"ModeMovie", "LMDMOVIE"},
    {"ModeMusic", "LMDMUSIC"},
    {"ModeGame", "LMDGAME"},
    {"ModeStereo", "LMD00"},
    {"ModeDirect", "LMD01"},
    {"ModeSurround", "LMD02"},
    {"ModeAllChStereo", "LMD0C"},
    {"ListenModeStraight", "LMD40"},
    {"ListenModeDolbyPLIIxMovie", "LMD80"},
    {"ListenModeDTSNeo6Cinema", "LMD82"},
    {"ListenModeTheaterDimensional", "LMD0D"},
    {"ListenModeMono", "LMD0F"},
    {"ListeningModeFullMono", "LMD13"},
    {"ListeningModeOrchestra", "LMD08"},
    {"ListeningModeUnplugged", "LMD09"},
    {"ListeningModeStudioMix", "LMD0A"},
    {"ListeningModeTVLogic", "LMD0B"},
    {"ListeningModeGameRPG", "LMD03"},
    {"ListeningModeGameAction", "LMD05"},
    {"ListeningModeGameRock", "LMD06"},
    {"ListeningModeGameSports", "LMD0E"},
};

PLG_FN const char *cmd_to_eiscp(const char *cmd) {
    for (size_t i = 0; i < sizeof(s_cmd_map) / sizeof(s_cmd_map[0]); i++) {
        if (plg_streq(s_cmd_map[i].cmd, cmd)) return s_cmd_map[i].msg;
    }
    return NULL;
}

PLG_FN int raw_eiscp_ok(const char *s) {
    size_t n = strlen(s);
    if (n < 3 || n > 48) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7e) return 0;
    }
    return 1;
}

/* 1 when connected. Otherwise the command waits for the connection (started now when none
 * is under way, whatever the retry interval) and runs, or is refused, when it is made or
 * fails; a key repeat does not wait. */
PLG_FN int dev_ready_for_command(onkyo_dev_t *d, int hub_fd, const plg_msg_t *m) {
    if (!d->host[0]) {
        plg_reply(hub_fd, m, 0, "no host configured");
        return 0;
    }
    if (d->sock >= 0) return 1;
    if (d->flushing || m->is_repeat || d->npending >= MAX_PENDING) {
        plg_reply(hub_fd, m, 0, "receiver did not answer");
        return 0;
    }
    d->pending[d->npending++] = *m;
    dev_connect_start(d);
    return 0;
}

/* What happened on the Hub without this plugin, such as an infrared command. Only questions
 * follow, never a command. */
PLG_FN void on_event(const char *name, const char *buf) {
    if (plg_streq(name, "config_changed") && plg_json_has(buf, "files", "devices")) s_last_reload_ms = 0;
    if (!plg_streq(name, "command_sent")) return;
    char id[64], power[8], input[64];
    plg_json_str(buf, "device", id, sizeof(id));
    plg_json_str(buf, "power", power, sizeof(power));
    plg_json_str(buf, "input", input, sizeof(input));
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        onkyo_dev_t *d = &s_devs[i];
        int own = id[0] && strcmp(id, d->device_id) == 0;
        /* a linked device counts with its power only: a TV can switch its receiver */
        if (!own && !(power[0] && plg_json_has(buf, "linkedTo", d->device_id))) continue;
        if (strcmp(power, "off") != 0) d->eager_until_ms = now + EAGER_MS;
        if (d->sock < 0 || (!power[0] && !input[0])) continue; /* the rest it notifies itself */
        d->event_ask_ms = now + EVENT_ASK_MS;
        d->event_still_ms = now + EVENT_STILL_MS;
    }
}

PLG_FN void handle_datagram(int hub_fd, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) { /* first: an event is never a command */
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.command[0]) return;
    if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "finish_pair")) return;
    int port = (int)plg_json_int(buf, "port", 0);
    if (port <= 0 || port > 65535) port = 0;
    onkyo_dev_t *d = dev_upsert(m.device_id, m.host, port);
    if (!d) {
        plg_reply(hub_fd, &m, 0, "no host configured");
        return;
    }
    /* a device of devices.json takes it from the file */
    long vs = plg_json_int(buf, "volume_scale", 0);
    if (!d->from_file && vs > 0) d->volume_scale_cfg = parse_volume_scale(vs);
    dev_command(d, hub_fd, &m);
}

PLG_FN void dev_command(onkyo_dev_t *d, int hub_fd, const plg_msg_t *m) {
    const char *cmd = m->command;

    /* Volume steps repeat while the key is held; the release does nothing */
    if (plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown")) {
        if (m->is_release) return;
        if (m->is_repeat && m->stale) return;
        if (!dev_ready_for_command(d, hub_fd, m)) return;
        int rc = dev_send(d, plg_streq(cmd, "VolumeUp") ? "MVLUP" : "MVLDOWN");
        plg_reply(hub_fd, m, rc == 0, rc == 0 ? NULL : "receiver did not accept the command");
        return;
    }
    /* the arrows of the on-screen menu repeat too, everything else acts once per button */
    if (!plg_once(m) && (!m->is_repeat || m->stale || !plg_prefix(cmd, "Direction"))) return;

    char local[64];
    const char *msg = NULL;
    int toggle = 0;
    if (plg_streq(cmd, "PowerOn")) {
        msg = "PWR01";
    } else if (plg_streq(cmd, "PowerOff")) {
        msg = "PWR00";
    } else if (plg_streq(cmd, "PowerToggle") || plg_streq(cmd, "Power")) {
        toggle = 1;
    } else if (plg_streq(cmd, "MuteOn") || plg_streq(cmd, "AudioMutingOn")) {
        msg = "AMT01";
    } else if (plg_streq(cmd, "MuteOff") || plg_streq(cmd, "AudioMutingOff")) {
        msg = "AMT00";
    } else if (plg_streq(cmd, "MuteToggle") || plg_streq(cmd, "Mute") || plg_streq(cmd, "VolumeMute") ||
               plg_streq(cmd, "AudioMutingToggle")) {
        msg = "AMTTG";
    } else if (plg_streq(cmd, "Volume") || plg_streq(cmd, "SetVolume")) {
        snprintf(local, sizeof(local), "MVL%02X", volume_to_mvl(d, m->value));
        msg = local;
    } else if ((msg = cmd_to_eiscp(cmd)) != NULL) {
        /* input selector, menu key or listening mode */
    } else if (plg_prefix(cmd, "eiscp:")) {
        const char *raw = cmd + 6;
        if (!raw_eiscp_ok(raw)) {
            plg_reply(hub_fd, m, 0, "invalid eISCP message");
            return;
        }
        snprintf(local, sizeof(local), "%s", raw);
        msg = local;
    } else {
        printf("[-] " ID ": unknown command '%s'\n", cmd);
        plg_reply(hub_fd, m, 0, "unknown command");
        return;
    }

    if (!dev_ready_for_command(d, hub_fd, m)) return;
    if (toggle) {
        /* power state not read yet: asked, and turned when the answer arrives */
        int known = d->power >= 0;
        int rc = dev_power_toggle(d);
        plg_reply(hub_fd, m, rc == 0, rc == 0 ? NULL : "receiver did not accept the command");
        if (rc == 0 && known) dev_send(d, "PWRQSTN");
        return;
    }
    int rc = dev_send(d, msg);
    plg_reply(hub_fd, m, rc == 0, rc == 0 ? NULL : "receiver did not accept the command");
    if (rc != 0) return;
    /* ask again for the state that the command changes: the receiver also notifies, but
     * some models only announce changes to all clients, not to the one that sent it */
    if (plg_streq(cmd, "PowerOn") || plg_streq(cmd, "PowerOff")) dev_send(d, "PWRQSTN");
    else if (plg_streq(cmd, "Volume") || plg_streq(cmd, "SetVolume")) dev_send(d, "MVLQSTN");
    else if (plg_streq(cmd, "MuteOn") || plg_streq(cmd, "MuteOff") || plg_streq(cmd, "MuteToggle") ||
             plg_streq(cmd, "Mute") || plg_streq(cmd, "VolumeMute") || plg_streq(cmd, "AudioMutingOn") ||
             plg_streq(cmd, "AudioMutingOff") || plg_streq(cmd, "AudioMutingToggle")) dev_send(d, "AMTQSTN");
    else if (plg_prefix(cmd, "Input")) dev_send(d, "SLIQSTN");
}

/* ---------------------------------------------------------------- main loop */

PLG_FN void tick_devices(void) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        onkyo_dev_t *d = &s_devs[i];
        if (d->sock < 0) {
            if (!d->host[0]) continue;
            if (d->connecting) {
                if (now >= d->connect_deadline_ms) {
                    dev_abort_connect(d);
                    dev_connect_failed(d);
                }
            } else if (!d->last_connect_try_ms ||
                       now - d->last_connect_try_ms >= (now < d->eager_until_ms ? CONNECT_RETRY_MS : connect_backoff_ms(d->connect_fails))) {
                dev_connect_start(d);
            }
        } else {
            if (d->tx_len && now - d->tx_since_ms >= SEND_STALL_MS) {
                printf("[-] " ID ": %s:%d stopped reading\n", d->host, d->port);
                dev_close(d, 1);
                continue;
            }
            dev_settle_power(d, now);
            if (d->event_ask_ms && now >= d->event_ask_ms) {
                d->event_ask_ms = 0;
                /* not later for a further command: that would put off noticing a dead connection */
                if (!d->event_answer_ms) d->event_answer_ms = now + EVENT_ANSWER_MS;
                d->last_poll_ms = now;
                dev_queries(d);
                if (d->sock < 0) continue;
            }
            if (d->event_answer_ms && now >= d->event_answer_ms) {
                printf("[-] " ID ": %s:%d stopped answering\n", d->host, d->port);
                dev_close(d, 1);
                continue;
            }
            /* not while an answer is due: the state from before the command may be old */
            if (d->event_still_ms && !d->event_answer_ms && now >= d->event_still_ms) {
                d->event_still_ms = 0;
                mark_dirty();
            }
            if (d->ask_signal_ms && now >= d->ask_signal_ms) {
                d->ask_signal_ms = 0;
                if (dev_send(d, "IFAQSTN") != 0) continue;
            }
            if (now - d->last_poll_ms >= POLL_MS) {
                d->last_poll_ms = now;
                dev_queries(d);
                if (d->sock < 0) continue;
            }
            if (now - d->last_names_ms >= NAMES_MS) {
                d->last_names_ms = now;
                if (dev_send(d, "NRIQSTN") != 0) continue;
            }
            if (now - d->last_rx_ms >= SILENCE_MS) {
                printf("[-] " ID ": %s:%d stopped answering\n", d->host, d->port);
                dev_close(d, 1);
            }
        }
    }
    if (!s_last_reload_ms || now - s_last_reload_ms >= RELOAD_MS) {
        s_last_reload_ms = now;
        load_devices_file();
    }
}

/* Every datagram from the Hub waiting now (a burst of key presses is not read one per
 * poll() round, behind the receivers' traffic), at most HUB_DRAIN_MAX in a row */
#define HUB_DRAIN_MAX 64
PLG_FN int drain_hub(int fd) {
    char buf[4096];
    int count = 0;
    while (count < HUB_DRAIN_MAX) {
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        buf[n] = '\0';
        handle_datagram(fd, buf);
        count++;
    }
    return count;
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_hub_fd = fd;
    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);
    load_devices_file();
    while (plg_running) {
        struct pollfd pfds[1 + MAX_DEVS];
        int fd_to_dev[1 + MAX_DEVS];
        int nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        fd_to_dev[0] = -1;
        for (int i = 0; i < s_ndevs; i++) {
            /* a connection under way is watched for writable (made) or error */
            if (s_devs[i].sock < 0 && !s_devs[i].connecting) continue;
            pfds[nfds].fd = s_devs[i].sock >= 0 ? s_devs[i].sock : s_devs[i].cfd;
            pfds[nfds].events = s_devs[i].sock < 0 ? POLLOUT : s_devs[i].tx_len ? POLLIN | POLLOUT : POLLIN;
            pfds[nfds].revents = 0;
            fd_to_dev[nfds] = i;
            nfds++;
        }
        int pr = poll(pfds, (nfds_t)nfds, 500);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0) {
            for (int k = 1; k < nfds; k++) {
                if (!(pfds[k].revents & (POLLIN | POLLOUT | POLLHUP | POLLERR))) continue;
                if (fd_to_dev[k] >= s_ndevs) continue;
                onkyo_dev_t *d = &s_devs[fd_to_dev[k]];
                if (d->connecting && d->cfd == pfds[k].fd) {
                    dev_connect_done(d);
                    continue;
                }
                if (d->sock != pfds[k].fd) continue;
                if ((pfds[k].revents & POLLOUT) && dev_flush_tx(d) != 0) continue;
                if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                char chunk[1024];
                ssize_t n = recv(d->sock, chunk, sizeof(chunk), 0);
                if (n <= 0) {
                    if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                    printf("[-] " ID ": %s:%d closed the connection\n", d->host, d->port);
                    dev_close(d, 1);
                    continue;
                }
                d->last_rx_ms = plg_mono_ms();
                d->event_answer_ms = 0; /* anything it sends shows that the connection works */
                dev_rx_feed(d, chunk, (size_t)n);
            }
            /* after the receivers' events: a command may close a socket or start a
             * connection, and a new descriptor can reuse the number of one just polled */
            if (pfds[0].revents & POLLIN) drain_hub(fd);
        }
        tick_devices();
        maybe_report(fd);
    }
    for (int i = 0; i < s_ndevs; i++) dev_close(&s_devs[i], 0);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
