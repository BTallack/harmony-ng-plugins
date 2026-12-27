/* Samsung's IP Control, for TVs (HTTPS on port 1516, up to about 2019 on 1515) and newer soundbars
 * (1516): JSON-RPC 2.0, one request at a time. This file knows the connection, the token and the
 * errors, not the commands: a TV and a soundbar have different ones. Header only, needs plugin.h
 * and tls.h (manifest: "requires_libs": ["libbearssl.so.0"]).
 *
 * Nothing here waits. A request runs inside the plugin's poll() loop:
 *
 *   static ipc_t s_ipc;   ipc_init(&s_ipc) at the start
 *   ipc_start(&s_ipc, ip, port, pin_path, 0, "getTVStates", "", token, IPC_ANSWER_MS);
 *   pfd = { .fd = s_ipc.fd, .events = s_ipc.events }, and wake up at ipc_due(&s_ipc)
 *   how = ipc_step(&s_ipc, pfd.revents);   0: still running, else one of IPC_OK...
 *
 * The answer of a 2019 TV takes about 50 ms, half of it the Hub's work for the TLS handshake: that TV
 * closes the connection after each answer. One that keeps it open gets the next request on it. */
#ifndef HNG_SAMSUNG_IPC_H
#define HNG_SAMSUNG_IPC_H

#include <ctype.h>
#include "plugin.h"
#include "tls.h"

#define IPC_CONNECT_MS 1500
#define IPC_ANSWER_MS 2000   /* TLS handshake and answer */
#ifndef IPC_REST_MS
#define IPC_REST_MS 10000    /* after a failure: a key must not wait for a dead port again and again */
#endif
#define IPC_IDLE_MS 15000    /* an open connection without a request is closed after this */

/* How a request ended */
enum {
    IPC_OK = 1,  /* "result": ipc_str() reads it */
    IPC_ERROR,   /* the device refused it: code, 0 when the answer was no JSON-RPC (http says more) */
    IPC_TOKEN,   /* the token is not (or no longer) valid */
    IPC_GONE     /* no connection, another certificate, or no answer; sent says whether the request went out */
};

/* Error codes (JSON-RPC and Samsung's own) */
#define IPC_E_NO_METHOD (-32601)     /* also: not at the moment, or a value is missing */
#define IPC_E_PARAMS (-32602)
#define IPC_E_NOT_SUPPORTED (-32001)
#define IPC_E_FAILED (-32002)
#define IPC_E_REFUSED (-32003)       /* this value, or not in this state */

enum { IPC_IDLE, IPC_CONNECT, IPC_TALK };

typedef struct {
    int fd;           /* for poll(): -1 when there is no connection */
    short events;
    int stage;
    struct in_addr ip;
    int port;
    uint64_t deadline;
    /* the request, and how it ended */
    int sent, reused, once, trust, wait_ms;
    int code, http;
    char method[48], pin[200];
    char out[1024];
    size_t out_len, out_off;
    char in[4096];
    size_t in_len;
    /* devices that did not answer */
    struct { struct in_addr ip; uint64_t until; } rest[8];
    br_ssl_client_context sc;
    tls_x509_t x;
    unsigned char iobuf[BR_SSL_BUFSIZE_MONO];
} ipc_t;

/* No initializer: the buffer would become part of the program's file */
PLG_FN void ipc_init(ipc_t *c) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

/* A header line of the answer, "\r\nname:" in any case; NULL when there is none. (The Hub's C library
 * has no strcasestr().) */
PLG_FN const char *ipc_header(const ipc_t *c, const char *line) {
    const char *end = c->in_len ? strstr(c->in, "\r\n\r\n") : NULL;
    for (const char *p = c->in; end && p < end; p++) if (*p == '\r' && plg_prefix(p, line)) return p + strlen(line);
    return NULL;
}

PLG_FN void ipc_close(ipc_t *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->events = 0;
}

/* Gives up the request that is running */
PLG_FN void ipc_stop(ipc_t *c) {
    ipc_close(c);
    c->stage = IPC_IDLE;
}

PLG_FN int ipc_busy(const ipc_t *c) {
    return c->stage != IPC_IDLE;
}

/* When ipc_step() has to be called without an event */
PLG_FN uint64_t ipc_due(const ipc_t *c) {
    return c->stage != IPC_IDLE || c->fd >= 0 ? c->deadline : UINT64_MAX;
}

/* 1 when the device did not answer within the last IPC_REST_MS */
PLG_FN int ipc_resting(const ipc_t *c, struct in_addr ip) {
    for (size_t i = 0; i < sizeof(c->rest) / sizeof(c->rest[0]); i++) {
        if (c->rest[i].ip.s_addr == ip.s_addr && plg_mono_ms() < c->rest[i].until) return 1;
    }
    return 0;
}

PLG_FN void ipc_rest(ipc_t *c, struct in_addr ip, int ms) {
    size_t slot = 0;
    for (size_t i = 0; i < sizeof(c->rest) / sizeof(c->rest[0]); i++) {
        if (c->rest[i].ip.s_addr == ip.s_addr) { slot = i; break; }
        if (c->rest[i].until < c->rest[slot].until) slot = i;
    }
    c->rest[slot].ip = ip;
    c->rest[slot].until = ms ? plg_mono_ms() + (uint64_t)ms : 0;
}

PLG_FN void ipc_dial(ipc_t *c) {
    struct sockaddr_in sin;
    int one = 1;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)c->port);
    sin.sin_addr = c->ip;
    ipc_close(c);
    c->stage = IPC_CONNECT;
    c->events = POLLOUT;
    c->reused = 0;
    c->out_off = c->in_len = 0;
    c->deadline = plg_mono_ms() + IPC_CONNECT_MS;
    c->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (c->fd < 0) return; /* ipc_step() ends it */
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(c->fd, F_SETFL, fcntl(c->fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(c->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        ipc_close(c);
        c->deadline = 0; /* no network: ipc_step() ends it at once */
    }
}

/* Starts a request. params: "" or the inside of "params" without the token, e.g.
 * "\"power\":\"powerOn\"". token: NULL for a method that takes none (createAccessToken); such a
 * request is never sent twice, because a TV asks its user. pin_path holds the device's key
 * (tls.h); trust: take a new key too, for a pairing the user started. 0 when it runs: every
 * other end comes from ipc_step(). -1: one is running already, or it is too long. */
PLG_FN int ipc_start(ipc_t *c, struct in_addr ip, int port, const char *pin_path, int trust, const char *method,
                     const char *params, const char *token, int wait_ms) {
    if (ipc_busy(c)) return -1;
    char body[640], tok[200], host[16] = "";
    int n;
    plg_json_escape(token ? token : "", tok, sizeof(tok));
    if (token) {
        n = snprintf(body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":{\"AccessToken\":\"%s\"%s%s}}",
                     method, tok, params[0] ? "," : "", params);
    } else {
        n = snprintf(body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\"}", method);
    }
    if (n < 0 || (size_t)n >= sizeof(body)) return -1;
    inet_ntop(AF_INET, &ip, host, sizeof(host));
    n = snprintf(c->out, sizeof(c->out), "POST / HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/json\r\n"
                 "Accept: application/json\r\nContent-Length: %d\r\n\r\n%s", host, port, n, body);
    if (n < 0 || (size_t)n >= sizeof(c->out)) return -1;
    c->out_len = (size_t)n;
    int open = c->fd >= 0 && c->ip.s_addr == ip.s_addr && c->port == port && token && !trust;
    c->ip = ip;
    c->port = port;
    c->once = !token;
    c->trust = trust;
    c->wait_ms = wait_ms;
    c->sent = c->code = c->http = 0;
    snprintf(c->method, sizeof(c->method), "%s", method);
    snprintf(c->pin, sizeof(c->pin), "%s", pin_path ? pin_path : "");
    if (!open) {
        ipc_dial(c);
        return 0;
    }
    c->reused = 1;
    c->out_off = c->in_len = 0;
    c->stage = IPC_TALK;
    c->events = POLLOUT;
    c->deadline = plg_mono_ms() + (uint64_t)wait_ms;
    return 0;
}

/* The JSON of the answer, "" before it is there */
PLG_FN const char *ipc_body(const ipc_t *c) {
    const char *b = c->in_len ? strstr(c->in, "\r\n\r\n") : NULL;
    b = b ? strchr(b, '{') : NULL;
    return b ? b : "";
}

/* A value of "result" as text, "" when it is not there */
PLG_FN void ipc_str(const ipc_t *c, const char *key, char *out, size_t out_sz) {
    const char *r = strstr(ipc_body(c), "\"result\"");
    plg_json_str(r ? r : "", key, out, out_sz);
}

/* The answer is complete: its JSON is closed, or its Content-Length is reached (an answer without
 * JSON). A device that sends chunks is fine too, as long as the JSON fits into one. */
PLG_FN int ipc_whole(const ipc_t *c) {
    const char *b = strstr(c->in, "\r\n\r\n"), *len = ipc_header(c, "\r\ncontent-length:");
    if (!b) return 0;
    if (len && c->in_len - (size_t)(b + 4 - c->in) >= strtoul(len, NULL, 10)) return 1; /* no sum: a huge length must not wrap */
    int depth = 0, in_str = 0;
    for (b = ipc_body(c); *b; b++) {
        if (in_str) {
            if (*b == '\\' && b[1]) b++;
            else if (*b == '"') in_str = 0;
        } else if (*b == '"') {
            in_str = 1;
        } else if (*b == '{' || *b == '[') {
            depth++;
        } else if ((*b == '}' || *b == ']') && --depth == 0) {
            return 1;
        }
    }
    return 0;
}

/* The request is over. how: IPC_GONE, or 0 for "see what the answer says" */
PLG_FN int ipc_end(ipc_t *c, int how) {
    if (!how) {
        const char *b = ipc_body(c), *e = strstr(b, "\"error\""), *sp = strchr(c->in, ' ');
        char v[16];
        c->http = sp ? atoi(sp + 1) : 0;
        plg_json_str(e ? e : b, "code", v, sizeof(v));
        c->code = atoi(v);
        if (strstr(b, "\"result\"") && !e) how = IPC_OK;
        /* a rejected token: -32010, -32700 beside "jsonrpc" instead of inside "error" (a TV), or
         * HTTP 400 without JSON (some soundbars) */
        else if (c->code == -32010 || (c->code == -32700 && !e) || (c->http == 400 && !*b && !c->once)) how = IPC_TOKEN;
        else how = IPC_ERROR;
    }
    c->stage = IPC_IDLE;
    /* A device that keeps the connection open gets the next request on it */
    if (how == IPC_GONE || c->http != 200 || ipc_header(c, "\r\nconnection: close")) ipc_close(c);
    c->events = c->fd >= 0 ? POLLIN : 0;
    c->deadline = plg_mono_ms() + IPC_IDLE_MS;
    if (!c->once) ipc_rest(c, c->ip, how == IPC_GONE ? IPC_REST_MS : 0);
    return how;
}

PLG_FN int ipc_gone(ipc_t *c) {
    /* an open connection that the device had closed: once more on a new one */
    if (c->reused && !c->in_len && !c->once) {
        ipc_dial(c);
        return 0;
    }
    return ipc_end(c, IPC_GONE);
}

PLG_FN void ipc_hello(ipc_t *c) {
    memset(&c->x, 0, sizeof(c->x));
    c->x.vtable = &tls_x_vtable;
    if (c->pin[0] && !c->trust) plg_read_file(c->pin, c->x.expect, sizeof(c->x.expect));
    tls_client_init(&c->sc);
    br_ssl_engine_set_x509(&c->sc.eng, &c->x.vtable);
    br_ssl_engine_set_buffer(&c->sc.eng, c->iobuf, sizeof(c->iobuf), 0);
    br_ssl_client_reset(&c->sc, NULL, 0);
    c->stage = IPC_TALK;
    c->deadline = plg_mono_ms() + (uint64_t)c->wait_ms;
}

/* Moves bytes until the socket has to be waited for. 0: go on after poll() */
PLG_FN int ipc_talk(ipc_t *c) {
    br_ssl_engine_context *eng = &c->sc.eng;
    size_t len;
    for (;;) {
        unsigned st = br_ssl_engine_current_state(eng);
        if (st == BR_SSL_CLOSED) {
            int err = br_ssl_engine_last_error(eng);
            if (err == BR_ERR_X509_NOT_TRUSTED) {
                printf("[-] IP Control: the device shows another key than the pinned one: refused (pair again to trust the new key)\n");
            } else if (err != BR_ERR_OK) {
                printf("[-] IP Control: TLS failed (BearSSL error %d)\n", err);
            }
            return c->in_len && strstr(c->in, "\r\n\r\n") ? ipc_end(c, 0) : ipc_gone(c);
        }
        if (st & BR_SSL_SENDREC) {
            unsigned char *b = br_ssl_engine_sendrec_buf(eng, &len);
            ssize_t n = send(c->fd, b, len, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) {
                c->events = POLLOUT;
                return 0;
            }
            if (n <= 0) return ipc_gone(c);
            br_ssl_engine_sendrec_ack(eng, (size_t)n);
            continue;
        }
        if (st & BR_SSL_RECVAPP) {
            unsigned char *b = br_ssl_engine_recvapp_buf(eng, &len);
            size_t room = sizeof(c->in) - 1 - c->in_len, k = len < room ? len : room;
            memcpy(c->in + c->in_len, b, k);
            c->in[c->in_len += k] = '\0';
            br_ssl_engine_recvapp_ack(eng, len);
            if (ipc_whole(c) || c->in_len == sizeof(c->in) - 1) return ipc_end(c, 0);
            continue;
        }
        if ((st & BR_SSL_SENDAPP) && c->out_off < c->out_len) {
            if (!c->out_off && !c->reused && c->pin[0] && !c->x.expect[0]) plg_write_file(c->pin, c->x.got, 0644);
            unsigned char *b = br_ssl_engine_sendapp_buf(eng, &len);
            if (len > c->out_len - c->out_off) len = c->out_len - c->out_off;
            memcpy(b, c->out + c->out_off, len);
            br_ssl_engine_sendapp_ack(eng, len);
            c->out_off += len;
            if (c->out_off == c->out_len) {
                br_ssl_engine_flush(eng, 0);
                c->sent = 1;
            }
            continue;
        }
        if (st & BR_SSL_RECVREC) {
            unsigned char *b = br_ssl_engine_recvrec_buf(eng, &len);
            ssize_t n = recv(c->fd, b, len, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) {
                c->events = POLLIN;
                return 0;
            }
            /* closed: also the end of an answer without a length */
            if (n <= 0) return c->in_len && strstr(c->in, "\r\n\r\n") ? ipc_end(c, 0) : ipc_gone(c);
            br_ssl_engine_recvrec_ack(eng, (size_t)n);
            continue;
        }
        return ipc_gone(c); /* neither reading nor writing: does not happen */
    }
}

/* Call after poll() with the events of c->fd, and at ipc_due(). 0 while the request runs (or when
 * there is none), else how it ended. */
PLG_FN int ipc_step(ipc_t *c, short revents) {
    int over = plg_mono_ms() >= c->deadline;
    if (c->stage == IPC_IDLE) {
        if (c->fd >= 0 && (revents || over)) ipc_close(c); /* the device closed it, or nobody needs it */
        return 0;
    }
    if (c->stage == IPC_CONNECT) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (c->fd >= 0 && !revents && !over) return 0;
        if (c->fd < 0 || !revents || getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err) return ipc_gone(c);
        ipc_hello(c);
        return ipc_talk(c);
    }
    if (revents) {
        int how = ipc_talk(c);
        if (how || c->stage == IPC_CONNECT) return how;
    }
    return plg_mono_ms() >= c->deadline ? ipc_end(c, IPC_GONE) : 0;
}

/* Text of a device for a report or a line of a file: without control characters and broken UTF-8, which a
 * cut in the middle of a character leaves */
PLG_FN void ipc_text(char *s) {
    char *out = s;
    while (*s) {
        unsigned char c = (unsigned char)*s;
        int n = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0, k = 1;
        while (k < n && ((unsigned char)s[k] & 0xc0) == 0x80) k++;
        if (!n || k < n || c < 0x20 || c == 0x7f || (c == 0xc2 && (unsigned char)s[1] < 0xa0) || (c == 0xe0 && (unsigned char)s[1] < 0xa0) ||
            (c == 0xed && (unsigned char)s[1] > 0x9f) || (c == 0xf0 && (unsigned char)s[1] < 0x90) || (c == 0xf4 && (unsigned char)s[1] > 0x8f)) {
            s++;
            continue;
        }
        while (k--) *out++ = *s++;
    }
    *out = '\0';
}

/* ---- Commands the user writes ---- */

/* "name":value for params: a whole number and true/false as such, anything else as text. 0 when it is too long. */
PLG_FN int ipc_param(char *out, size_t sz, const char *name, const char *value) {
    char esc[160], *end;
    strtol(value, &end, 10);
    plg_json_escape(value, esc, sizeof(esc));
    const char *digits = value + (value[0] == '-');
    int number = isdigit((unsigned char)digits[0]) && !*end && (digits[0] != '0' || !digits[1]);
    int bare = number || !strcmp(value, "true") || !strcmp(value, "false");
    int n = snprintf(out, sz, bare ? "\"%s\":%s" : "\"%s\":\"%s\"", name, esc);
    return n > 0 && (size_t)n < sz ? n : 0;
}

PLG_FN int ipc_word(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i])) return 0;
    return n > 0 && n < 48;
}

/* "<method> <name>=<value> ...": a value may have spaces, it ends before the next <name>=. params:
 * at least 1 byte. 0 when it is wrong. */
PLG_FN int ipc_command(const char *s, char *method, size_t method_sz, char *params, size_t params_sz) {
    size_t n = strcspn(s, " "), used = 0;
    params[0] = '\0';
    if (!ipc_word(s, n)) return 0;
    snprintf(method, method_sz, "%.*s", (int)n, s);
    for (s += n; *s == ' ';) {
        while (*s == ' ') s++;
        if (!*s) break;
        char name[48], value[128];
        n = strcspn(s, "=");
        if (s[n] != '=' || !ipc_word(s, n)) return 0;
        snprintf(name, sizeof(name), "%.*s", (int)n, s);
        s += n + 1;
        const char *end = s + strlen(s);
        for (const char *p = strchr(s, ' '); p; p = strchr(p + 1, ' ')) {
            size_t w = strcspn(p + 1, "= ");
            if (p[1 + w] == '=' && ipc_word(p + 1, w)) {
                end = p;
                break;
            }
        }
        if ((size_t)(end - s) >= sizeof(value)) return 0;
        snprintf(value, sizeof(value), "%.*s", (int)(end - s), s);
        if (used) params[used++] = ',';
        int k = used < params_sz ? ipc_param(params + used, params_sz - used, name, value) : 0;
        if (!k) return 0;
        used += (size_t)k;
        s = end;
        if (used + 1 >= params_sz) return 0;
    }
    return 1;
}

#endif
