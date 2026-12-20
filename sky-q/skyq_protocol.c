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

/* TCP connect bounded by timeout_ms; reads and writes bounded by the same time. -1 on error. */
static int tcp_connect(const char *host, int port, int timeout_ms) {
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
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int r = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (r != 0 && errno == EINPROGRESS) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        int err = 0;
        socklen_t len = sizeof(err);
        if (poll(&pfd, 1, timeout_ms) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) r = 0;
    }
    if (r != 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, flags);
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static int send_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* The box opens with a short version string, short security frames and then a ServerInit of 24
 * bytes or more. Every short frame is echoed: its first 12 bytes the first time, then 1 byte.
 * After the ServerInit the key goes as a key-down frame, then the same frame with byte 1 = 0. */
int skyq_send_key(const char *host, int port, int code, int timeout_ms) {
    if (code < 0 || code > 255) return -1;
    int fd = tcp_connect(host, port, timeout_ms);
    if (fd < 0) return -1;
    unsigned char cmd[8] = {4, 1, 0, 0, 0, 0, (unsigned char)(224 + code / 16), (unsigned char)(code % 16)};
    unsigned char data[1024];
    size_t echo = 12;
    long long end = mono_ms() + timeout_ms;
    int rc = -1;
    while (mono_ms() < end) {
        ssize_t n = recv(fd, data, sizeof(data), 0);
        if (n <= 0) break; /* EINTR too: a stop signal ends the wait */
        if (n < 24) {
            if (send_all(fd, data, (size_t)n < echo ? (size_t)n : echo) != 0) break;
            echo = 1;
            continue;
        }
        if (send_all(fd, cmd, sizeof(cmd)) == 0) {
            cmd[1] = 0;
            if (send_all(fd, cmd, sizeof(cmd)) == 0) rc = 0;
        }
        break;
    }
    close(fd);
    return rc;
}

skyq_power_t skyq_power_state(const char *host, int port, int timeout_ms) {
    int fd = tcp_connect(host, port, timeout_ms);
    if (fd < 0) return SKYQ_OFFLINE;
    char req[256];
    int n = snprintf(req, sizeof(req),
                     "GET /as/system/information HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n"
                     "Accept: application/json\r\nConnection: close\r\n\r\n", host, port);
    if (n <= 0 || (size_t)n >= sizeof(req) || send_all(fd, req, (size_t)n) != 0) {
        close(fd);
        return SKYQ_OFFLINE;
    }
    static char buf[16384];
    size_t got = 0;
    long long end = mono_ms() + timeout_ms;
    while (got < sizeof(buf) - 1 && mono_ms() < end) {
        ssize_t r = recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
        if (r <= 0) break; /* EINTR too: a stop signal ends the wait */
        got += (size_t)r;
        buf[got] = '\0';
        if (strstr(buf, "\"activeStandby\"") && strchr(strstr(buf, "\"activeStandby\""), ',')) break;
    }
    close(fd);
    buf[got] = '\0';
    if (strncmp(buf, "HTTP/", 5) != 0) return SKYQ_OFFLINE;
    const char *sp = strchr(buf, ' ');
    if (!sp || (sp[1] != '2')) return SKYQ_OFFLINE;
    const char *p = strstr(buf, "\"activeStandby\"");
    if (!p) return SKYQ_OFFLINE;
    p += strlen("\"activeStandby\"");
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (strncmp(p, "true", 4) == 0) return SKYQ_STANDBY;
    if (strncmp(p, "false", 5) == 0) return SKYQ_ON;
    return SKYQ_OFFLINE;
}
