/* Sonos speakers over their local UPnP control (SOAP over plain HTTP, port 1400).
 *
 * Volume ramps while a remote key is held: press/tap adds volume_step, each repeat adds
 * hold_step. At most one request is in flight; steps that arrive meanwhile are summed and sent
 * as one SetRelativeVolume when it completes, so a slow speaker lags but never overshoots.
 * Every other command acts once per button (tap or press). MuteToggle and PlayPause read the
 * speaker's state first, then send the inverse. Previous restarts the track when more than 3 s
 * of it has played, else goes to the previous track.
 *
 * SeekBack/SeekForward jump seek_step seconds, again on each repeat (summed like volume).
 * Rewind/FastForward: a tap skips track (Previous/Next); held, each repeat seeks instead. Which
 * one is known only at the first repeat or the release, so the skip goes out on release.
 *
 * One poll() loop with a non-blocking request: the receive loop never waits on the network. */
#include "plugin.h"

#define ID "sonos-upnp"
#ifndef SONOS_TIMEOUT_MS
#define SONOS_TIMEOUT_MS 2000 /* connect plus answer */
#endif
#define QUEUE_LEN 8

enum { OP_VOL_REL, OP_SET_VOL, OP_GET_MUTE, OP_SET_MUTE, OP_GET_TRANSPORT, OP_PLAY, OP_PAUSE, OP_STOP, OP_NEXT,
       OP_PREV, OP_GET_POSITION, OP_SEEK };
/* Previous restarts the track when it has played longer than this, as the Sonos app does */
#define RESTART_AFTER_S 3
/* A pressed Rewind/FastForward with no repeat or release for this long was a tap (lost release) */
#define SCAN_DEADLINE_MS PLG_HOLD_DEADLINE_MS

/* One SOAP action per op: its service (AVTransport or RenderingControl) and arguments after
 * InstanceID (%ld is the op's argument) */
static const struct { const char *action; int avt; const char *args; } s_ops[] = {
    [OP_VOL_REL] = {"SetRelativeVolume", 0, "<Channel>Master</Channel><Adjustment>%ld</Adjustment>"},
    [OP_SET_VOL] = {"SetVolume", 0, "<Channel>Master</Channel><DesiredVolume>%ld</DesiredVolume>"},
    [OP_GET_MUTE] = {"GetMute", 0, "<Channel>Master</Channel>"},
    [OP_SET_MUTE] = {"SetMute", 0, "<Channel>Master</Channel><DesiredMute>%ld</DesiredMute>"},
    [OP_GET_TRANSPORT] = {"GetTransportInfo", 1, ""},
    [OP_PLAY] = {"Play", 1, "<Speed>1</Speed>"},
    [OP_PAUSE] = {"Pause", 1, ""},
    [OP_STOP] = {"Stop", 1, ""},
    [OP_NEXT] = {"Next", 1, ""},
    [OP_PREV] = {"Previous", 1, ""},
    [OP_GET_POSITION] = {"GetPositionInfo", 1, ""},
    [OP_SEEK] = {"Seek", 1, ""}, /* arg: target in seconds, formatted in start() */
};

/* Remote command name to its first op (MuteToggle and PlayPause continue from the answer) */
static const struct { const char *name; int op; long arg; } s_cmds[] = {
    {"SetVolume", OP_SET_VOL, -1}, {"MuteToggle", OP_GET_MUTE, 0}, {"MuteOn", OP_SET_MUTE, 1},
    {"MuteOff", OP_SET_MUTE, 0},   {"PlayPause", OP_GET_TRANSPORT, 0}, {"Play", OP_PLAY, 0},
    {"Pause", OP_PAUSE, 0},        {"Stop", OP_STOP, 0},           {"Next", OP_NEXT, 0},
    {"Previous", OP_GET_POSITION, 0},      {NULL, 0, 0}};

typedef struct {
    char host[64];
    int port;
    int op;
    long arg;
} job_t;

static job_t s_queue[QUEUE_LEN]; /* one-shot commands waiting for the request in flight */
static int s_qhead, s_qlen;
static job_t s_vol;              /* summed volume steps not sent yet (arg 0: none) */
static job_t s_seek;             /* summed seek seconds not sent yet (arg 0: none) */
/* A Rewind/FastForward held down: skip is sent on release unless it scanned (had a repeat) */
static struct { job_t skip; int active, scanned; uint64_t last; } s_scan;

static struct {
    int fd;                      /* -1: nothing in flight */
    job_t job;
    char out[1400];
    size_t out_len, out_off;
    char in[2048];
    size_t in_len;
    uint64_t deadline;
} s_req = {.fd = -1};

static int push(const job_t *j) {
    if (s_qlen == QUEUE_LEN) {
        printf("[-] " ID ": queue full, %s dropped\n", s_ops[j->op].action);
        return -1;
    }
    s_queue[(s_qhead + s_qlen++) % QUEUE_LEN] = *j;
    return 0;
}

/* The text of <tag>...</tag> in xml, empty when missing */
static void xml_tag(const char *xml, const char *tag, char *out, size_t sz) {
    char open[64];
    snprintf(open, sizeof(open), "<%s>", tag);
    const char *p = strstr(xml, open);
    size_t i = 0;
    if (p)
        for (p += strlen(open); *p && *p != '<' && i + 1 < sz; p++) out[i++] = *p;
    out[i] = '\0';
}

static void fail(const char *why) {
    printf("[-] " ID ": %s to %s:%d %s", s_ops[s_req.job.op].action, s_req.job.host, s_req.job.port, why);
    /* a speaker that is not answering gets no late burst when it comes back */
    if (s_qlen || s_vol.arg || s_seek.arg)
        printf(", %d queued command(s), volume %+ld and seek %+ld s dropped", s_qlen, s_vol.arg, s_seek.arg);
    printf("\n");
    s_qlen = 0;
    s_vol.arg = s_seek.arg = 0;
}

static void finish(void) {
    close(s_req.fd);
    s_req.fd = -1;
}

static void start(const job_t *j) {
    s_req.job = *j;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)j->port);
    /* shortcut: a host name is looked up with a blocking getaddrinfo (an IP address is not);
     * resolve it ahead in the loop if host names on a slow DNS ever matter */
    if (plg_resolve_ipv4(j->host, &sin.sin_addr) != 0) {
        printf("[-] " ID ": '%s' is not an IPv4 address or a host name the Hub can resolve\n", j->host);
        return;
    }
    char args[128], body[900];
    const char *svc = s_ops[j->op].avt ? "AVTransport" : "RenderingControl";
    if (j->op == OP_SEEK)
        snprintf(args, sizeof(args), "<Unit>REL_TIME</Unit><Target>%ld:%02ld:%02ld</Target>", j->arg / 3600,
                 j->arg / 60 % 60, j->arg % 60);
    else
        snprintf(args, sizeof(args), s_ops[j->op].args, j->arg);
    int blen = snprintf(body, sizeof(body),
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope "
                        "xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s "
                        "xmlns:u=\"urn:schemas-upnp-org:service:%s:1\"><InstanceID>0</InstanceID>%s</u:%s>"
                        "</s:Body></s:Envelope>",
                        s_ops[j->op].action, svc, args, s_ops[j->op].action);
    int n = snprintf(s_req.out, sizeof(s_req.out),
                     "POST /MediaRenderer/%s/Control HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n"
                     "Content-Type: text/xml; charset=\"utf-8\"\r\n"
                     "SOAPACTION: \"urn:schemas-upnp-org:service:%s:1#%s\"\r\n"
                     "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
                     svc, j->host, j->port, svc, s_ops[j->op].action, blen, body);
    if (n <= 0 || (size_t)n >= sizeof(s_req.out)) return;
    s_req.out_len = (size_t)n;
    s_req.out_off = s_req.in_len = 0;
    s_req.deadline = plg_mono_ms() + SONOS_TIMEOUT_MS;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        s_req.fd = fd;
        fail(strerror(errno));
        finish();
        return;
    }
    s_req.fd = fd;
}

/* <tag>H:MM:SS</tag> in xml as seconds, -1 when missing or not a time */
static long hms(const char *xml, const char *tag) {
    char v[32];
    int h, m, s;
    xml_tag(xml, tag, v, sizeof(v));
    return sscanf(v, "%d:%d:%d", &h, &m, &s) == 3 ? h * 3600L + m * 60L + s : -1;
}

/* The answer is complete: log it, and start the second step of a toggle */
static void done(void) {
    const job_t *j = &s_req.job;
    s_req.in[s_req.in_len] = '\0';
    int code = strncmp(s_req.in, "HTTP/", 5) == 0 && strchr(s_req.in, ' ') ? atoi(strchr(s_req.in, ' ') + 1) : -1;
    if (code != 200) {
        char err[16];
        xml_tag(s_req.in, "errorCode", err, sizeof(err));
        printf("[-] " ID ": %s answered HTTP %d%s%s\n", s_ops[j->op].action, code, err[0] ? ", UPnP error " : "", err);
        return;
    }
    char v[32];
    job_t next = *j;
    switch (j->op) {
    case OP_VOL_REL:
        xml_tag(s_req.in, "NewVolume", v, sizeof(v));
        printf("[*] " ID ": volume %+ld -> %s\n", j->arg, v);
        break;
    case OP_GET_MUTE:
        xml_tag(s_req.in, "CurrentMute", v, sizeof(v));
        next.op = OP_SET_MUTE;
        next.arg = strcmp(v, "1") != 0;
        start(&next);
        break;
    case OP_GET_TRANSPORT:
        xml_tag(s_req.in, "CurrentTransportState", v, sizeof(v));
        next.op = strcmp(v, "PLAYING") == 0 || strcmp(v, "TRANSITIONING") == 0 ? OP_PAUSE : OP_PLAY;
        printf("[*] " ID ": PlayPause: %s\n", v);
        start(&next);
        break;
    case OP_GET_POSITION: {
        /* arg 0: Previous; else seek by arg seconds. A stream has no position (NOT_IMPLEMENTED) */
        long pos = hms(s_req.in, "RelTime"), dur = hms(s_req.in, "TrackDuration");
        if (!j->arg) {
            next.op = pos > RESTART_AFTER_S ? OP_SEEK : OP_PREV;
            next.arg = 0;
        } else if (pos < 0) {
            printf("[-] " ID ": nothing to seek in (no track position)\n");
            break;
        } else {
            next.op = OP_SEEK;
            next.arg = pos + j->arg < 0 ? 0 : pos + j->arg;
            if (dur > 1 && next.arg >= dur) next.arg = dur - 1; /* past the end Sonos refuses the seek */
        }
        start(&next);
        break;
    }
    case OP_SEEK:
        printf("[*] " ID ": Seek to %ld:%02ld:%02ld\n", j->arg / 3600, j->arg / 60 % 60, j->arg % 60);
        break;
    default:
        if (strstr(s_ops[j->op].args, "%ld"))
            printf("[*] " ID ": %s %ld\n", s_ops[j->op].action, j->arg);
        else
            printf("[*] " ID ": %s\n", s_ops[j->op].action);
    }
}

/* Moves the request in flight on (revents from poll, 0 when poll timed out) */
static void step(short revents) {
    if (plg_mono_ms() >= s_req.deadline) {
        fail(s_req.out_off < s_req.out_len ? "timed out connecting" : "timed out waiting for an answer");
        finish();
        return;
    }
    if (!revents) return;
    if (s_req.out_off < s_req.out_len) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(s_req.fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err) {
            fail(strerror(err));
            finish();
            return;
        }
        ssize_t n = send(s_req.fd, s_req.out + s_req.out_off, s_req.out_len - s_req.out_off, MSG_NOSIGNAL);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            fail(strerror(errno));
            finish();
        } else if (n > 0) {
            s_req.out_off += (size_t)n;
        }
        return;
    }
    ssize_t n = recv(s_req.fd, s_req.in + s_req.in_len, sizeof(s_req.in) - 1 - s_req.in_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0) s_req.in_len += (size_t)n;
    s_req.in[s_req.in_len] = '\0';
    /* Sonos closes the connection after the answer; the envelope's end also completes it */
    if (n <= 0 || strstr(s_req.in, "</s:Envelope>") || s_req.in_len == sizeof(s_req.in) - 1) {
        close(s_req.fd);
        s_req.fd = -1;
        done(); /* may start the second step */
    }
}

/* Adds d to the summed steps acc (volume or seek) for the speaker of j */
static void add(job_t *acc, const job_t *j, int op, long d) {
    if (acc->arg && (strcmp(acc->host, j->host) != 0 || acc->port != j->port)) {
        push(acc); /* steps still owed to another speaker go out as they are */
        acc->arg = 0;
    }
    snprintf(acc->host, sizeof(acc->host), "%s", j->host);
    acc->port = j->port;
    acc->op = op;
    acc->arg += d;
}

/* A held Rewind/FastForward ends (release, another press, or no frame for a while): it skips
 * track unless it scanned */
static void scan_end(void) {
    if (s_scan.active && !s_scan.scanned) push(&s_scan.skip);
    s_scan.active = 0;
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (m.stale || !m.command[0] || !m.host[0]) return;
    job_t j;
    memset(&j, 0, sizeof(j));
    snprintf(j.host, sizeof(j.host), "%s", m.host);
    j.port = (int)plg_json_int(buf, "port", 1400);
    if (j.port <= 0 || j.port > 65535) j.port = 1400;

    int up = plg_streq(m.command, "VolumeUp");
    if (up || plg_streq(m.command, "VolumeDown")) {
        if (m.is_release) return;
        long st = plg_json_int(buf, m.is_repeat ? "hold_step" : "volume_step", 2);
        if (st < 1 || st > 100) st = 2;
        add(&s_vol, &j, OP_VOL_REL, up ? st : -st);
        return;
    }
    long seek = plg_json_int(buf, "seek_step", 10);
    if (seek < 1 || seek > 3600) seek = 10;
    int fwd = plg_streq(m.command, "SeekForward");
    if (fwd || plg_streq(m.command, "SeekBack")) {
        if (!m.is_release) add(&s_seek, &j, OP_GET_POSITION, fwd ? seek : -seek);
        return;
    }
    fwd = plg_streq(m.command, "FastForward");
    if (fwd || plg_streq(m.command, "Rewind")) {
        j.op = fwd ? OP_NEXT : OP_GET_POSITION; /* the skip: Next, or Previous (arg 0) */
        if (m.is_tap) {
            push(&j);
        } else if (m.is_release) {
            scan_end();
        } else {
            if (m.is_press || !s_scan.active) { /* a repeat with no press: its press was lost */
                scan_end();
                s_scan.skip = j;
                s_scan.active = 1;
                s_scan.scanned = 0;
            }
            if (m.is_repeat) {
                s_scan.scanned = 1;
                add(&s_seek, &j, OP_GET_POSITION, fwd ? seek : -seek);
            }
            s_scan.last = plg_mono_ms();
        }
        return;
    }
    if (!plg_once(&m)) return; /* everything else acts once per button */
    for (int i = 0; s_cmds[i].name; i++) {
        if (!plg_streq(m.command, s_cmds[i].name)) continue;
        j.op = s_cmds[i].op;
        j.arg = s_cmds[i].arg < 0 ? (m.value < 0 ? 0 : m.value > 100 ? 100 : m.value) : s_cmds[i].arg;
        push(&j);
        return;
    }
    printf("[-] " ID ": unknown command '%s'\n", m.command);
}

/* Nothing in flight: send the next one-shot, else the summed volume steps, else the seek */
static void next(void) {
    while (s_req.fd < 0 && (s_qlen || s_vol.arg || s_seek.arg)) {
        job_t j;
        if (s_qlen) {
            j = s_queue[s_qhead];
            s_qhead = (s_qhead + 1) % QUEUE_LEN;
            s_qlen--;
        } else {
            job_t *acc = s_vol.arg ? &s_vol : &s_seek;
            j = *acc;
            acc->arg = 0;
        }
        start(&j);
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    char buf[4096];
    while (plg_running) {
        if (s_scan.active && plg_mono_ms() - s_scan.last > SCAN_DEADLINE_MS) scan_end();
        next();
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = s_req.fd, .events = 0}};
        int timeout = s_scan.active ? SCAN_DEADLINE_MS / 4 : -1; /* room for the scan deadline */
        if (s_req.fd >= 0) {
            p[1].events = s_req.out_off < s_req.out_len ? POLLOUT : POLLIN;
            uint64_t now = plg_mono_ms();
            int left = s_req.deadline > now ? (int)(s_req.deadline - now) : 0;
            if (timeout < 0 || left < timeout) timeout = left;
        }
        int r = poll(p, s_req.fd >= 0 ? 2 : 1, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (p[0].revents & POLLIN) {
            ssize_t n;
            while ((n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0'; /* an empty datagram is ignored */
                handle(buf);
            }
        }
        if (s_req.fd >= 0) step(p[1].revents);
    }
    if (s_req.fd >= 0) close(s_req.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
