/* A key of the soundbar's own remote, sent by the Hub's infrared blasters: POST /api/ir-send on loopback, which
 * needs no token there. One at a time, nothing waits for it. Part of samsung_soundbar.c, needs hub_devices.h. */

#define IR_MAX 3000 /* a learned key can hold many frames: 1249 characters were seen */

static struct {
    int fd, sent;
    size_t len, got;
    uint64_t deadline;
    char out[IR_MAX + 300], in[16];
} s_key = {.fd = -1};

static void key_stop(void) {
    if (s_key.fd >= 0) close(s_key.fd);
    s_key.fd = -1;
}

/* code: Harmony's (G:... or a learned F...) or Pronto hex. 0, or an HTTP status when it cannot begin */
static int key_start(const char *code) {
    struct sockaddr_in sin;
    char body[IR_MAX + 100];
    for (const char *p = code; *p; p++) if (!isalnum((unsigned char)*p) && !strchr(" :()_.,-", *p)) return 400;
    int n = snprintf(body, sizeof(body), "{\"pronto\":\"%s\"}", code);
    if (n >= (int)sizeof(body)) return 400;
    s_key.len = (size_t)snprintf(s_key.out, sizeof(s_key.out), "POST /api/ir-send HTTP/1.0\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                 "Content-Length: %d\r\nConnection: close\r\n\r\n%s", n, body);
    s_key.sent = 0;
    s_key.got = 0;
    s_key.deadline = plg_mono_ms() + 3000;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(HUB_API_PORT);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    s_key.fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s_key.fd < 0) return 503;
    fcntl(s_key.fd, F_SETFL, fcntl(s_key.fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(s_key.fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 || errno == EINPROGRESS) return 0;
    key_stop();
    return 503;
}

/* Goes on after poll() (POLLOUT until sent, then POLLIN). 0: not yet, else the HTTP status */
static int key_step(short revents) {
    int status = 503;
    if (s_key.fd < 0) return 0;
    if (plg_mono_ms() < s_key.deadline) {
        if (!revents) return 0;
        if (!s_key.sent) { /* the request fits the empty send buffer */
            s_key.sent = send(s_key.fd, s_key.out, s_key.len, MSG_NOSIGNAL) == (ssize_t)s_key.len;
            if (s_key.sent) return 0;
        } else {
            char rest[256]; /* the answer is read to its end, only its first line counts */
            int full = s_key.got == sizeof(s_key.in) - 1;
            ssize_t n = recv(s_key.fd, full ? rest : s_key.in + s_key.got, full ? sizeof(rest) : sizeof(s_key.in) - 1 - s_key.got, 0);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
            if (n > 0 && !full) s_key.got += (size_t)n;
            if (n > 0) return 0;
            s_key.in[s_key.got] = '\0';
            if (s_key.got >= 12 && strncmp(s_key.in, "HTTP/1.", 7) == 0) status = atoi(s_key.in + 9);
        }
    }
    key_stop();
    return status > 0 ? status : 503;
}
