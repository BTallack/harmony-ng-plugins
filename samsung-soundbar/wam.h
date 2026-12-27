/* The HTTP and XML API ("WAM") of older Samsung soundbars and Wi-Fi speakers: one connection, for a
 * command or for the events. Header only, needs plugin.h.
 *
 * Nothing here waits: a connection runs inside the plugin's poll() loop.
 *   wam_open(&w, ip, port, "UIC", "<name>GetVolume</name>", "")
 *   pfd = { .fd = w.fd, .events = w.events }, and wake up at w.deadline while w.stage is not WAM_IDLE
 *   wam_step(&w, pfd.revents); while (wam_next(&w, msg, sizeof(msg))) ...
 *
 * The first message is not always the answer: the soundbar sends its changes to every open connection,
 * and some commands get two messages. Which one counts is the caller's matter. */
#ifndef HNG_WAM_H
#define HNG_WAM_H

#include <ctype.h>
#include "plugin.h"

#ifndef WAM_CONNECT_MS
#define WAM_CONNECT_MS 1500
#endif
#define WAM_MSG 2600 /* the longest known message has 1200 */

enum { WAM_IDLE, WAM_CONNECT, WAM_OPEN };

typedef struct {
    int fd; /* for poll(): -1 when closed */
    short events;
    int stage;
    int refused;       /* the last end: the soundbar itself said no, or closed the connection */
    uint64_t deadline; /* for the connection. The caller sets the one for the answer. */
    char out[1500], in[WAM_MSG + 700];
    size_t out_len, in_len;
} wam_t;

PLG_FN void wam_close(wam_t *w) {
    if (w->stage != WAM_IDLE && w->fd >= 0) close(w->fd);
    w->fd = -1;
    w->events = 0;
    w->stage = WAM_IDLE;
    w->deadline = UINT64_MAX;
}

/* xml goes URL-encoded into the query. head: "" or header lines, each with its "\r\n". 0 when it was
 * started; every other end is seen in stage. */
PLG_FN int wam_open(wam_t *w, struct in_addr ip, int port, const char *endpoint, const char *xml, const char *head) {
    struct sockaddr_in sin;
    char host[16] = "";
    int one = 1;
    wam_close(w);
    w->in_len = 0;
    w->in[0] = '\0';
    w->refused = 0;
    inet_ntop(AF_INET, &ip, host, sizeof(host));
    size_t n = (size_t)snprintf(w->out, sizeof(w->out), "GET /%s?cmd=", endpoint);
    for (const char *p = xml; *p; p++) {
        if (n + 4 >= sizeof(w->out)) return -1;
        if (isalnum((unsigned char)*p) || strchr("-_./", *p)) w->out[n++] = *p;
        else n += (size_t)snprintf(w->out + n, sizeof(w->out) - n, "%%%02X", (unsigned char)*p);
    }
    int k = snprintf(w->out + n, sizeof(w->out) - n, " HTTP/1.1\r\nHost: %s:%d\r\n%s\r\n", host, port, head);
    if (k < 0 || n + (size_t)k >= sizeof(w->out)) return -1;
    w->out_len = n + (size_t)k;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = ip;
    w->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (w->fd < 0) return -1;
    setsockopt(w->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(w->fd, F_SETFL, fcntl(w->fd, F_GETFL, 0) | O_NONBLOCK);
    w->stage = WAM_CONNECT;
    w->events = POLLOUT;
    w->deadline = plg_mono_ms() + WAM_CONNECT_MS;
    if (connect(w->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        w->refused = errno == ECONNREFUSED;
        wam_close(w);
        return -1;
    }
    return 0;
}

/* Call after poll(). 1: the request went out just now. */
PLG_FN int wam_step(wam_t *w, short revents) {
    if (w->stage == WAM_CONNECT) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (!revents && plg_mono_ms() < w->deadline) return 0;
        if (!revents || getsockopt(w->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err ||
            send(w->fd, w->out, w->out_len, MSG_NOSIGNAL) != (ssize_t)w->out_len) {
            w->refused = err == ECONNREFUSED;
            wam_close(w);
            return 0;
        }
        w->stage = WAM_OPEN;
        w->events = POLLIN;
        w->deadline = UINT64_MAX;
        return 1;
    }
    if (w->stage != WAM_OPEN || !revents) return 0;
    if (w->in_len == sizeof(w->in) - 1) w->in_len = 0; /* no message is that long */
    ssize_t n = recv(w->fd, w->in + w->in_len, sizeof(w->in) - 1 - w->in_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n <= 0) {
        w->refused = 1;
        close(w->fd);
        w->fd = -1;
        w->events = 0;
        w->stage = WAM_IDLE; /* what is in the buffer can still be read */
        w->deadline = UINT64_MAX;
        return 0;
    }
    for (ssize_t i = 0; i < n; i++) if (!w->in[w->in_len + (size_t)i]) w->in[w->in_len + (size_t)i] = ' ';
    w->in[w->in_len += (size_t)n] = '\0';
    return 0;
}

/* The next whole message (<UIC>...</UIC> or <CPM>...</CPM>), 0 when there is none */
PLG_FN int wam_next(wam_t *w, char *msg, size_t sz) {
    char *u = strstr(w->in, "<UIC>"), *c = strstr(w->in, "<CPM>");
    char *start = !u || (c && c < u) ? c : u;
    if (!w->in_len || !start) return 0;
    char *end = strstr(start, start == u ? "</UIC>" : "</CPM>");
    if (!end) {
        if (start != w->in) { /* room for the rest of it */
            w->in_len -= (size_t)(start - w->in);
            memmove(w->in, start, w->in_len + 1);
        }
        return 0;
    }
    snprintf(msg, sz, "%.*s", (int)(end - start), start);
    w->in_len -= (size_t)(end + 6 - w->in);
    memmove(w->in, end + 6, w->in_len + 1);
    return 1;
}

/* The text of the first <tag> inside <response>, or of <method>. 1 when the message has it. */
PLG_FN int wam_get(const char *msg, const char *tag, char *out, size_t sz) {
    static const char *const ent[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
    char open[48];
    size_t o = 0;
    out[0] = '\0';
    snprintf(open, sizeof(open), "<%s>", tag);
    const char *p = strcmp(tag, "method") == 0 ? msg : strstr(msg, "<response");
    p = p ? strstr(p, open) : NULL;
    if (!p) return 0;
    p += strlen(open);
    int raw = strncmp(p, "<![CDATA[", 9) == 0;
    if (raw) p += 9;
    while (*p && (raw ? strncmp(p, "]]>", 3) != 0 : *p != '<') && o + 1 < sz) {
        size_t skip = 1;
        out[o] = *p;
        for (size_t i = 0; !raw && *p == '&' && i < sizeof(ent) / sizeof(ent[0]); i++) {
            if (strncmp(p, ent[i][0], strlen(ent[i][0])) != 0) continue;
            out[o] = ent[i][1][0];
            skip = strlen(ent[i][0]);
        }
        o++;
        p += skip;
    }
    out[o] = '\0';
    return 1;
}

/* The soundbar refused the command: result="ng" */
PLG_FN int wam_ng(const char *msg) {
    return strstr(msg, "result=\"ng\"") != NULL;
}

#endif
