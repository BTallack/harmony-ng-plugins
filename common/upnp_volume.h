/* Volume and mute of a UPnP media renderer (service RenderingControl:1), for the Samsung plugins.
 * Plain HTTP, one request at a time. Header only, needs plugin.h.
 *
 * Nothing here waits: a request runs inside the plugin's poll() loop, like the ones of samsung_ipc.h:
 *
 *   static upnp_t s_upnp;   upnp_init(&s_upnp) at the start
 *   upnp_find(&s_upnp, ip);                    where the service is: s_upnp.at, when it ends with UPNP_OK
 *   upnp_ask(&s_upnp, ip, &at, "GetVolume", NULL, 0);
 *   pfd = { .fd = s_upnp.fd, .events = s_upnp.events }, and wake up at upnp_due(&s_upnp)
 *   how = upnp_step(&s_upnp, pfd.revents);     0: still running
 *   upnp_num(&s_upnp, "CurrentVolume")
 *
 * The address of the service comes from the device's own description, never from a fixed text. The
 * description is on port 9197 on the Samsung devices known so far, else the device is searched for. */
#ifndef HNG_UPNP_VOLUME_H
#define HNG_UPNP_VOLUME_H

#include "plugin.h"

#define UPNP_RENDERER "urn:schemas-upnp-org:device:MediaRenderer:1"
#define UPNP_SERVICE "urn:schemas-upnp-org:service:RenderingControl:1"
#ifndef SSDP_ADDR
#define SSDP_ADDR "239.255.255.250"
#endif
#ifndef SSDP_PORT
#define SSDP_PORT 1900
#endif
#ifndef UPNP_CONNECT_MS
#define UPNP_CONNECT_MS 1500
#endif
#ifndef UPNP_ANSWER_MS
#define UPNP_ANSWER_MS 2000
#endif
#ifndef UPNP_SEARCH_MS
#define UPNP_SEARCH_MS 2500
#endif

enum { UPNP_OK = 1, UPNP_ERROR /* the device refused it: code */, UPNP_GONE /* no answer; or not found */ };
enum { UPNP_IDLE, UPNP_CONNECT, UPNP_ANSWER, UPNP_SEARCH };

typedef struct { int port; char path[120]; } upnp_at_t; /* port 0: not known */

typedef struct {
    int fd; /* for poll(): -1 when nothing runs */
    short events;
    int stage;
    struct in_addr ip;
    uint64_t deadline;
    int finding, searched; /* the request is for the description; the search was done */
    int code;              /* HTTP status */
    upnp_at_t at;          /* what upnp_find() found */
    int port;
    char path[120], out[1100], in[10240];
    size_t out_len, in_len;
} upnp_t;

PLG_FN void upnp_init(upnp_t *u) {
    memset(u, 0, sizeof(*u));
    u->fd = -1;
}

PLG_FN int upnp_busy(const upnp_t *u) {
    return u->stage != UPNP_IDLE;
}

PLG_FN uint64_t upnp_due(const upnp_t *u) {
    return u->stage != UPNP_IDLE ? u->deadline : UINT64_MAX;
}

PLG_FN void upnp_stop(upnp_t *u) {
    if (u->fd >= 0) close(u->fd);
    u->fd = -1;
    u->events = 0;
    u->stage = UPNP_IDLE;
}

/* ---- Searching (SSDP) ---- */

/* A socket that asked the network for devices of this type, -1 when that is not possible */
PLG_FN int ssdp_search(const char *type) {
    struct sockaddr_in to;
    char q[256];
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(SSDP_PORT);
    inet_pton(AF_INET, SSDP_ADDR, &to.sin_addr);
    int n = snprintf(q, sizeof(q), "M-SEARCH * HTTP/1.1\r\nHOST: " SSDP_ADDR ":%d\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: %s\r\n\r\n",
                     SSDP_PORT, type);
    /* twice: a datagram can get lost */
    if (sendto(fd, q, (size_t)n, 0, (struct sockaddr *)&to, sizeof(to)) != n) {
        close(fd);
        return -1;
    }
    sendto(fd, q, (size_t)n, 0, (struct sockaddr *)&to, sizeof(to));
    return fd;
}

/* The next answer: 1 with the sender's address, and port and path of its description; 0: none is there */
PLG_FN int ssdp_answer(int fd, struct in_addr *from, int *port, char *path, size_t path_sz) {
    char buf[1500];
    struct sockaddr_in src;
    socklen_t len = sizeof(src);
    ssize_t n;
    while ((n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &len)) >= 0 || errno == EINTR) {
        len = sizeof(src);
        if (n <= 0) continue;
        buf[n] = '\0';
        for (char *l = strchr(buf, '\n'); l; l = strchr(l, '\n')) {
            l++;
            if (!plg_prefix(l, "location:")) continue;
            l += strcspn(l, "/\r\n");
            if (strncmp(l, "//", 2) != 0) break;
            l += 2;
            l[strcspn(l, " \r\n")] = '\0';
            char *slash = strchr(l, '/'), *colon = strchr(l, ':');
            *port = colon && (!slash || colon < slash) ? atoi(colon + 1) : 80;
            snprintf(path, path_sz, "%s", slash ? slash : "/");
            *from = src.sin_addr; /* the address in the text is the device's word only */
            if (*port > 0 && *port < 65536) return 1;
            break;
        }
    }
    return 0;
}

/* ---- Requests ---- */

PLG_FN void upnp_dial(upnp_t *u, int port) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = u->ip;
    upnp_stop(u);
    u->port = port;
    u->stage = UPNP_CONNECT;
    u->events = POLLOUT;
    u->deadline = plg_mono_ms() + UPNP_CONNECT_MS;
    u->in_len = 0;
    u->in[0] = '\0';
    u->code = 0;
    u->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (u->fd < 0) return; /* upnp_step() ends it */
    fcntl(u->fd, F_SETFL, fcntl(u->fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(u->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        close(u->fd);
        u->fd = -1;
        u->deadline = 0;
    }
}

PLG_FN void upnp_describe(upnp_t *u, int port, const char *path) {
    char ip[16] = "";
    inet_ntop(AF_INET, &u->ip, ip, sizeof(ip));
    int n = snprintf(u->out, sizeof(u->out), "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", path, ip, port);
    u->out_len = n > 0 && (size_t)n < sizeof(u->out) ? (size_t)n : 0;
    u->finding = 1;
    upnp_dial(u, port);
}

/* Another request to such a device, without a body. upnp_step() then gives UPNP_OK for HTTP 200, UPNP_ERROR
 * for another code, and the answer is in "in". */
PLG_FN void upnp_http(upnp_t *u, struct in_addr ip, int port, const char *method, const char *path) {
    char host[16] = "";
    inet_ntop(AF_INET, &ip, host, sizeof(host));
    int n = snprintf(u->out, sizeof(u->out), "%s %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", method, path, host, port);
    u->out_len = n > 0 && (size_t)n < sizeof(u->out) ? (size_t)n : 0;
    u->ip = ip;
    u->finding = 0;
    upnp_dial(u, port);
}

/* Looks for the volume service of the device at ip */
PLG_FN void upnp_find(upnp_t *u, struct in_addr ip) {
    u->ip = ip;
    u->searched = 0;
    memset(&u->at, 0, sizeof(u->at));
    upnp_describe(u, 9197, "/dmr");
}

/* Starts an action: name NULL, or an argument with its number. -1: something runs already, or the
 * service is not known. */
PLG_FN int upnp_ask(upnp_t *u, struct in_addr ip, const upnp_at_t *at, const char *action, const char *name, int value) {
    char body[600], arg[80] = "", host[16] = "";
    if (upnp_busy(u) || !at->port) return -1;
    if (name) snprintf(arg, sizeof(arg), "<%s>%d</%s>", name, value, name);
    int n = snprintf(body, sizeof(body), "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                     "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"" UPNP_SERVICE "\">"
                     "<InstanceID>0</InstanceID><Channel>Master</Channel>%s</u:%s></s:Body></s:Envelope>", action, arg, action);
    if (n < 0 || (size_t)n >= sizeof(body)) return -1;
    inet_ntop(AF_INET, &ip, host, sizeof(host));
    n = snprintf(u->out, sizeof(u->out), "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
                 "SOAPACTION: \"" UPNP_SERVICE "#%s\"\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", at->path, host, at->port, action, n, body);
    if (n < 0 || (size_t)n >= sizeof(u->out)) return -1;
    u->out_len = (size_t)n;
    u->ip = ip;
    u->finding = 0;
    upnp_dial(u, at->port);
    return 0;
}

/* The text of the first <tag> of the answer, -1 when it has no such number */
PLG_FN int upnp_num(const upnp_t *u, const char *tag) {
    char open[48];
    snprintf(open, sizeof(open), "<%s>", tag);
    const char *p = strstr(u->in, open);
    if (!p) return -1;
    p += strlen(open);
    while (*p == ' ' || *p == '\n' || *p == '\r') p++;
    if (plg_prefix(p, "true")) return 1;
    if (plg_prefix(p, "false")) return 0;
    return *p >= '0' && *p <= '9' ? atoi(p) : -1;
}

/* controlURL of the volume service in a description. It may be a path or a whole address, of
 * which the device's own word for its address does not count. */
PLG_FN int upnp_parse(upnp_t *u) {
    const char *s = strstr(u->in, UPNP_SERVICE "<"), *end = s ? strstr(s, "</service>") : NULL;
    const char *c = s ? strstr(s, "<controlURL>") : NULL;
    if (!c || (end && c > end)) return 0;
    c += strlen("<controlURL>");
    while (*c == ' ' || *c == '\n' || *c == '\r') c++;
    size_t n = strcspn(c, "< \r\n");
    int port = u->port;
    if (plg_prefix(c, "http://")) {
        const char *h = c + 7, *slash = memchr(h, '/', n - 7), *colon = memchr(h, ':', n - 7);
        if (!slash) return 0;
        port = colon && colon < slash ? atoi(colon + 1) : 80;
        n -= (size_t)(slash - c);
        c = slash;
    }
    if (!n || n + 2 > sizeof(u->at.path) || port <= 0 || port > 65535) return 0;
    snprintf(u->at.path, sizeof(u->at.path), "%s%.*s", *c == '/' ? "" : "/", (int)n, c);
    u->at.port = port;
    return 1;
}

PLG_FN int upnp_end(upnp_t *u, int how) {
    int finding = u->finding;
    upnp_stop(u);
    if (!finding) return how;
    if (how == UPNP_OK && upnp_parse(u)) return UPNP_OK;
    if (u->searched) return UPNP_GONE;
    /* not on the usual port */
    u->searched = 1;
    u->fd = ssdp_search(UPNP_RENDERER);
    if (u->fd < 0) return UPNP_GONE;
    u->stage = UPNP_SEARCH;
    u->events = POLLIN;
    u->deadline = plg_mono_ms() + UPNP_SEARCH_MS;
    return 0;
}

/* The answer is complete: Content-Length is reached. Without one it ends with the connection. */
PLG_FN int upnp_whole(const upnp_t *u) {
    const char *b = strstr(u->in, "\r\n\r\n");
    for (const char *p = u->in; b && p < b; p++) {
        if (*p == '\n' && plg_prefix(p + 1, "content-length:")) return u->in_len - (size_t)(b + 4 - u->in) >= strtoul(p + 16, NULL, 10); /* no sum: it could wrap */
    }
    return 0;
}

/* Call after poll() with the events of u->fd, and at upnp_due(). 0 while it runs (or when nothing
 * does), else how it ended. */
PLG_FN int upnp_step(upnp_t *u, short revents) {
    int over = plg_mono_ms() >= u->deadline;
    if (u->stage == UPNP_IDLE) return 0;
    if (u->fd < 0) return upnp_end(u, UPNP_GONE);
    if (!revents) return over ? upnp_end(u, UPNP_GONE) : 0;
    if (u->stage == UPNP_SEARCH) {
        struct in_addr from;
        char path[120];
        int port;
        while (ssdp_answer(u->fd, &from, &port, path, sizeof(path))) {
            if (from.s_addr != u->ip.s_addr) continue; /* another device */
            upnp_describe(u, port, path);
            return 0;
        }
        return over ? upnp_end(u, UPNP_GONE) : 0;
    }
    if (u->stage == UPNP_CONNECT) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(u->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err ||
            send(u->fd, u->out, u->out_len, MSG_NOSIGNAL) != (ssize_t)u->out_len) return upnp_end(u, UPNP_GONE);
        u->stage = UPNP_ANSWER;
        u->events = POLLIN;
        u->deadline = plg_mono_ms() + UPNP_ANSWER_MS;
        return 0;
    }
    ssize_t n = recv(u->fd, u->in + u->in_len, sizeof(u->in) - 1 - u->in_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n > 0) u->in[u->in_len += (size_t)n] = '\0';
    if (n > 0 && u->in_len < sizeof(u->in) - 1 && !upnp_whole(u)) return 0;
    const char *sp = strchr(u->in, ' ');
    if (strncmp(u->in, "HTTP/", 5) != 0 || !sp) return upnp_end(u, UPNP_GONE);
    u->code = atoi(sp + 1);
    return upnp_end(u, u->code == 200 ? UPNP_OK : UPNP_ERROR);
}

#endif
