/* Sky Q local protocol (see skyq_protocol.h) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "skyq_protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

typedef struct {
    const char *name;
    int code;
} skyq_key_t;

/* pyskyqremote COMMANDS, then the Harmony names of the same keys */
static const skyq_key_t KEYS[] = {
    {"power", 0}, {"select", 1}, {"backup", 2}, {"dismiss", 2}, {"channelup", 6}, {"channeldown", 7},
    {"interactive", 8}, {"sidebar", 8}, {"help", 9}, {"services", 10}, {"search", 10}, {"tvguide", 11},
    {"home", 11}, {"i", 14}, {"text", 15}, {"up", 16}, {"down", 17}, {"left", 18}, {"right", 19},
    {"red", 32}, {"green", 33}, {"yellow", 34}, {"blue", 35}, {"play", 64}, {"pause", 65}, {"stop", 66},
    {"record", 67}, {"fastforward", 69}, {"rewind", 71}, {"boxoffice", 240}, {"sky", 241},
    /* Harmony spellings */
    {"PowerToggle", 0}, {"OK", 1}, {"Enter", 1}, {"Back", 2}, {"Exit", 2}, {"Cancel", 2},
    {"ChannelPrev", 2}, {"Guide", 11}, {"Menu", 11}, {"Info", 14}, {"Teletext", 15},
    {"DirectionUp", 16}, {"DirectionDown", 17}, {"DirectionLeft", 18}, {"DirectionRight", 19},
    {"Ff", 69}, {"Fwd", 69}, {"Rw", 71}, {"Rev", 71}, {"PlayPause", 64},
    {"Number0", 48}, {"Number1", 49}, {"Number2", 50}, {"Number3", 51}, {"Number4", 52},
    {"Number5", 53}, {"Number6", 54}, {"Number7", 55}, {"Number8", 56}, {"Number9", 57},
    {NULL, 0}};

int skyq_key_code(const char *name) {
    if (!name || !name[0]) return -1;
    if (name[0] >= '0' && name[0] <= '9' && name[1] == '\0') return 48 + (name[0] - '0');
    for (const skyq_key_t *k = KEYS; k->name; k++)
        if (strcasecmp(k->name, name) == 0) return k->code;
    return -1;
}

const char *skyq_power_name(skyq_power_t s) {
    return s == SKYQ_ON ? "on" : s == SKYQ_STANDBY ? "off" : "offline";
}

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

int skyq_port_ok(int port) {
    return port >= 1 && port <= 65535;
}

/* Waits for events on fd until the deadline end (mono_ms). 1 ready, 0 deadline, -1 error or a
 * signal (EINTR: a stop signal ends the wait), -2 abort_fd (>= 0) readable. */
static int wait_fd(int fd, short events, long long end, int abort_fd) {
    for (;;) {
        long long left = end - mono_ms();
        if (left <= 0) return 0;
        struct pollfd pfd[2] = {{.fd = fd, .events = events}, {.fd = abort_fd, .events = POLLIN}};
        int r = poll(pfd, abort_fd >= 0 ? 2 : 1, (int)left);
        if (r < 0) return -1;
        if (r == 0) return 0;
        if (abort_fd >= 0 && (pfd[1].revents & POLLIN)) return -2;
        if (pfd[0].revents) return 1;
    }
}

/* Non-blocking TCP connection to host:port, connected before the deadline. -1 on error, -2 aborted. */
static int tcp_connect(const char *host, int port, long long end, int abort_fd) {
    if (!host || !host[0] || !skyq_port_ok(port)) return -1;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &sin.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
        sin.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        int w = errno == EINPROGRESS ? wait_fd(fd, POLLOUT, end, abort_fd) : -1;
        int err = 0;
        socklen_t len = sizeof(err);
        if (w != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            close(fd);
            return w == -2 ? -2 : -1;
        }
    }
    return fd;
}

/* All of buf before the deadline. 0 ok, -1 error or deadline, -2 aborted. */
static int send_all(int fd, const void *buf, size_t len, long long end, int abort_fd) {
    const char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int w = wait_fd(fd, POLLOUT, end, abort_fd);
            if (w == 1) continue;
            return w == -2 ? -2 : -1;
        }
        return -1;
    }
    return 0;
}

/* What has arrived, waiting for it until the deadline. Bytes read, 0 closed, -1 error or
 * deadline, -2 aborted. */
static ssize_t recv_some(int fd, void *buf, size_t len, long long end, int abort_fd) {
    for (;;) {
        ssize_t n = recv(fd, buf, len, 0);
        if (n >= 0) return n;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        int w = wait_fd(fd, POLLIN, end, abort_fd);
        if (w != 1) return w == -2 ? -2 : -1;
    }
}

/* Exactly len bytes before the deadline: 0 ok, -1 error, closed or deadline */
static int recv_exact(int fd, void *buf, size_t len, long long end) {
    unsigned char *p = buf;
    while (len) {
        ssize_t n = recv_some(fd, p, len, end, -1);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* The box's RFB-style handshake, read by its frame lengths (seen on a Sky Q, Q370 software):
 *   box: version "SKY 000.001\n" (12)       client: the same 12 bytes
 *   box: n, then n security types (1 + n)   client: the first type (1 byte)
 *   box: security result (4, 0 = ok)        client: ClientInit, shared flag 0 (1 byte)
 *   box: ServerInit (24, its last 4 bytes the length of a name that follows)
 * The answers are what pyskyqremote sends (it echoes the first byte of each short frame; on the
 * box the security frame is 01 01 and the result 00 00 00 00, so the bytes are the same). Frames
 * split or merged on the way are read the same. 0 when the box is ready for keys. */
static int handshake(int fd, long long end) {
    unsigned char b[256];
    if (recv_exact(fd, b, 12, end) != 0 || send_all(fd, b, 12, end, -1) != 0) return -1;
    if (recv_exact(fd, b, 1, end) != 0 || b[0] == 0) return -1; /* 0 types: refused */
    unsigned n = b[0];
    if (recv_exact(fd, b, n, end) != 0 || send_all(fd, b, 1, end, -1) != 0) return -1;
    if (recv_exact(fd, b, 4, end) != 0 || (b[0] | b[1] | b[2] | b[3])) return -1;
    b[0] = 0;
    if (send_all(fd, b, 1, end, -1) != 0) return -1;
    if (recv_exact(fd, b, 24, end) != 0) return -1;
    unsigned long name = (unsigned long)b[20] << 24 | (unsigned long)b[21] << 16 | (unsigned long)b[22] << 8 | b[23];
    if (name > 4096) return -1;
    while (name) {
        size_t k = name < sizeof(b) ? name : sizeof(b);
        if (recv_exact(fd, b, k, end) != 0) return -1;
        name -= k;
    }
    return 0;
}

int skyq_probe_remote(const char *host, int port, int timeout_ms) {
    long long end = mono_ms() + timeout_ms;
    int fd = tcp_connect(host, port, end, -1);
    if (fd < 0) return -1;
    int rc = handshake(fd, end);
    close(fd);
    return rc;
}

/* After the handshake the key goes as a key-down frame, then the same frame with byte 1 = 0 */
int skyq_send_key(const char *host, int port, int code, int timeout_ms) {
    if (code < 0 || code > 255) return -1;
    long long end = mono_ms() + timeout_ms;
    int fd = tcp_connect(host, port, end, -1);
    if (fd < 0) return -1;
    unsigned char cmd[8] = {4, 1, 0, 0, 0, 0, (unsigned char)(224 + code / 16), (unsigned char)(code % 16)};
    int rc = -1;
    if (handshake(fd, end) == 0 && send_all(fd, cmd, sizeof(cmd), end, -1) == 0) {
        cmd[1] = 0;
        if (send_all(fd, cmd, sizeof(cmd), end, -1) == 0) rc = 0;
    }
    close(fd);
    return rc;
}

skyq_power_t skyq_power_state(const char *host, int port, int timeout_ms) {
    return skyq_power_state_ex(host, port, timeout_ms, -1);
}

skyq_power_t skyq_power_state_ex(const char *host, int port, int timeout_ms, int abort_fd) {
    long long end = mono_ms() + timeout_ms;
    int fd = tcp_connect(host, port, end, abort_fd);
    if (fd < 0) return fd == -2 ? SKYQ_ABORTED : SKYQ_OFFLINE;
    char req[256];
    int n = snprintf(req, sizeof(req),
                     "GET /as/system/information HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n"
                     "Accept: application/json\r\nConnection: close\r\n\r\n", host, port);
    int sent = n > 0 && (size_t)n < sizeof(req) ? send_all(fd, req, (size_t)n, end, abort_fd) : -1;
    if (sent != 0) {
        close(fd);
        return sent == -2 ? SKYQ_ABORTED : SKYQ_OFFLINE;
    }
    /* The box's answer is about 1.5 KB: the field comes long before the end of this buffer */
    char buf[8192];
    size_t got = 0;
    const char *field = NULL;
    int aborted = 0;
    buf[0] = '\0';
    while (got < sizeof(buf) - 1) {
        ssize_t r = recv_some(fd, buf + got, sizeof(buf) - 1 - got, end, abort_fd);
        if (r == -2) aborted = 1;
        if (r <= 0) break;
        got += (size_t)r;
        buf[got] = '\0';
        if (!field) field = strstr(buf, "\"activeStandby\"");
        /* its value is complete once a ',' or '}' follows it */
        if (field && strpbrk(field + 15, ",}")) break;
    }
    close(fd);
    if (aborted) return SKYQ_ABORTED;
    if (strncmp(buf, "HTTP/", 5) != 0) return SKYQ_OFFLINE;
    const char *sp = strchr(buf, ' ');
    if (!sp || sp[1] != '2' || !field) return SKYQ_OFFLINE;
    const char *p = field + strlen("\"activeStandby\"");
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (strncmp(p, "true", 4) == 0) return SKYQ_STANDBY;
    if (strncmp(p, "false", 5) == 0) return SKYQ_ON;
    return SKYQ_OFFLINE;
}
