/* Mutation fuzzer for samsung-soundbar: the Hub's datagrams and device list through handle(),
 * listed() and idle(), against a
 * fake bar inside this process that completes the DTLS handshake with mutated messages and answers
 * each request with mutated CoAP and CBOR under a valid MAC, so mutations reach the parsers behind
 * the encryption. Built with ASan+UBSan by run.sh. No network and no waiting: sockets, name lookup
 * and the clock are stubbed. A crash prints the case's state; "fuzz 1 x<state>" runs it again. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/wait.h>
#include "bearssl.h"
#include <sanitizer/common_interface_defs.h>

#define HUBFD 1000000   /* the plugin's own socket; any other fd is the bar's */
#define NAMEFD 1000001  /* the pipe of a name lookup */
#define N(a) (sizeof(a) / sizeof((a)[0]))

static uint64_t rs = 88172645463325252ULL, case_rs, now_ms = 1000000;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static int one_in(unsigned n) { return rnd() % n == 0; }

static struct { size_t n; unsigned char b[1500]; } q[16];   /* datagrams from the bar */
static int qh, qn;
static char hubq[4096];                                     /* one waiting datagram from the Hub */
static long polls;
static br_aes_ct_cbcenc_keys srv_enc;
static void bar_answer(int fd, const unsigned char *p, size_t n);
static void bar_res(const unsigned char *ask);
static struct sockaddr_in res_from;

static int f_socket(int d, int t, int p) { (void)d; (void)t; (void)p; qn = 0; return open("/dev/null", O_RDWR); }
static int f_ok(void) { return 0; }
static int f_poll(struct pollfd *f, nfds_t n, int ms) {
    (void)n;
    if (++polls > 100000) { fprintf(stderr, "ERROR: a case never ends\n"); abort(); }
    f->revents = POLLIN;
    if (f->fd == NAMEFD ? !one_in(4) : f->fd == HUBFD ? hubq[0] != 0 : qn > 0) return 1;
    now_ms += ms > 0 ? (uint64_t)ms : 0;
    return 0;
}
static ssize_t f_recv(int fd, void *b, size_t n, int fl) {
    (void)fl;
    now_ms++;
    if (fd == HUBFD) {
        size_t l = strlen(hubq);
        if (l > n) l = n;
        memcpy(b, hubq, l);
        hubq[0] = 0;
        return (ssize_t)l;
    }
    if (!qn || one_in(200)) { errno = one_in(2) ? ECONNREFUSED : EINTR; return -1; }
    size_t l = q[qh].n < n ? q[qh].n : n;
    memcpy(b, q[qh].b, l);
    qh = (qh + 1) % (int)N(q);
    qn--;
    return (ssize_t)l;
}
static ssize_t f_send(int fd, const void *b, size_t n, int fl) {
    (void)fl;
    now_ms++;
    if (one_in(500)) { errno = ENETDOWN; return -1; }
    bar_answer(fd, b, n);
    return (ssize_t)n;
}
static ssize_t f_sendto(int fd, const void *b, size_t n, int fl, const struct sockaddr *a, socklen_t l) {
    (void)fd; (void)fl;
    if (n == 14 && l == sizeof res_from) { memcpy(&res_from, a, l); bar_res(b); }   /* the question for the port */
    return (ssize_t)n;
}
static ssize_t f_recvfrom(int fd, void *b, size_t n, int fl, struct sockaddr *a, socklen_t *l) {
    memcpy(a, &res_from, *l = sizeof res_from);
    if (one_in(20)) ((struct sockaddr_in *)a)->sin_addr.s_addr ^= 1;
    return f_recv(fd, b, n, fl);
}
static ssize_t f_read(int fd, void *b, size_t n) {   /* /dev/urandom, repeatable */
    if (fd == NAMEFD) {
        if (one_in(3)) return 0;
        memset(b, 0, n);
        snprintf(b, n, "192.0.2.%d", (int)(10 + rnd() % 6));
        return (ssize_t)n;
    }
    for (size_t i = 0; i < n; i++) ((unsigned char *)b)[i] = (unsigned char)rnd();
    return (ssize_t)n;
}
static int f_clock(clockid_t c, struct timespec *t) {
    (void)c;
    t->tv_sec = (time_t)(now_ms / 1000);
    t->tv_nsec = (long)(now_ms % 1000) * 1000000;
    return 0;
}
/* a name lookup's child process: it always "answers", with an address, rubbish or nothing */
static int f_pipe(int *p) { p[0] = NAMEFD; p[1] = NAMEFD; return 0; }
static int f_close(int fd) { return fd == NAMEFD ? 0 : close(fd); }

/* the server's write key, and a server Finished the fake bar knows */
static void f_decinit(br_aes_ct_cbcdec_keys *k, const void *key, size_t n) {
    br_aes_ct_cbcenc_init(&srv_enc, key, n);
    br_aes_ct_cbcdec_init(k, key, n);
}
static void f_prf(void *dst, size_t len, const void *s, size_t sl, const char *label, size_t sn,
                  const br_tls_prf_seed_chunk *sc) {
    br_tls12_sha256_prf(dst, len, s, sl, label, sn, sc);
    if (!strcmp(label, "server finished")) memset(dst, 'F', len);
}

#define socket f_socket
#define bind(a, b, c) f_ok()
#define connect(a, b, c) f_ok()
#define getaddrinfo(a, b, c, d) (-1)
#define pipe f_pipe
#define close f_close
#define fork() 1
#define kill(a, b) ((void)(a))
#define waitpid(a, b, c) (a)
#define poll f_poll
#define recv f_recv
#define send f_send
#define sendto f_sendto
#define recvfrom f_recvfrom
#define read f_read
#define clock_gettime f_clock
#define br_aes_ct_cbcdec_init f_decinit
#define br_tls12_sha256_prf f_prf
#define main plugin_main
#include "samsung_soundbar.c"
#undef main

static sb_t *cur;   /* the session the fake bar answers */

#define S(s) {(const unsigned char *)(s), sizeof(s) - 1}
typedef struct { const unsigned char *b; size_t n; } seed_t;
/* config values are made up */
#define CFG "\"config\":{\"host\":\"192.0.2.10\",\"port\":51879,\"identity\":\"00112233-4455-6677-8899-aabbccddeeff\"," \
            "\"psk\":\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\"}}"
#define MSG(c, a, x) S("{\"id\":\"7\",\"plugin_id\":\"samsung-soundbar\",\"device_id\":\"4\",\"command\":\"" c \
                       "\",\"action\":\"" a "\",\"host\":\"192.0.2.10\"," x CFG)
static const seed_t json[] = {
    MSG("PowerOn", "tap", ""), MSG("PowerOff", "tap", ""), MSG("PowerToggle", "press", ""), MSG("Mute", "tap", ""),
    MSG("MuteOn", "tap", ""), MSG("VolumeUp", "press", ""), MSG("VolumeUp", "repeat", ""), MSG("VolumeDown", "repeat", ""),
    MSG("VolumeUp", "release", ""), MSG("Volume", "tap", "\"value\":30,"), MSG("InputHDMI1", "tap", ""),
    MSG("InputBluetooth", "tap", ""), MSG("SoundAdaptive", "tap", ""), MSG("VolumeUp", "press", "\"ts\":999000,"),
    S("{\"device_id\":\"4\",\"command\":\"VolumeUp\",\"action\":\"repeat\",\"host\":\"192.0.2.10\"," CFG),
    S("{\"id\":\"8\",\"device_id\":\"4\",\"command\":\"PowerOn\",\"host\":\"bar.lan\"," CFG),
    S("{\"command\":\"Mute\",\"host\":\"a-host-name-that-is-longer-than-the-sixty-three-characters-plg-parse-keeps\"," CFG)};
static const seed_t cbor[] = {
    S("\xBF\x65value\xF5\xFF"), S("\xA1\x65value\xF4"), S("\xBF\x66volume\x18\x1E\x64mute\xF4\xFF"),
    S("\xA2\x64mute\xF5\x66volume\x08"), S("\xBF\x64mode\x65hdmi1\x6esupportedModes\x9F\x65hdmi1\x62" "bt\xFF\xFF"),
    S("\xBF\x64mode\x62" "bt\xFF"), S("\xBF\x64mode\x68wifiidle\xFF"),
    S("\xBF\x61x\xBF\x61y\x82\x01\xC1\x1A\x00\x01\x02\x03\xFF\x66volume\x19\x00\x64\x64mute\xF5\xFF")};
#define DEV(id, h, x) "{\"id\":\"" id "\",\"name\":\"Bar {\\\"\",\"plugin\":\"samsung-soundbar\",\"stateSource\":\"plugin\"," x \
    "\"config\":{\"host\":\"" h "\",\"identity\":\"00112233-4455-6677-8899-aabbccddeeff\",\"psk\":\"000102030405060708090a0b0c0d0e0f\"}," \
    "\"commands\":[{\"name\":\"InputHDMI1\",\"keyCode\":\"P:}]\"}]}"
#define INPUTS "[{\"name\":\"Fire {TV} \\\\\",\"command\":\"InputHDMI1\"},{\"name\":\"Caf\\u00e9 \\\"2\\\"\",\"command\":\"InputHDMI2\"},{\"name\":\"Bluetooth\"}]"
#define HEAD "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n{\"devices\": ["
static const seed_t lists[] = {
    S(HEAD DEV("4", "192.0.2.10", "") "]}"), S(HEAD DEV("4", "192.0.2.10", "\"inputs\":" INPUTS ",") "]}"),
    S(HEAD DEV("4", "192.0.2.10", "") "," DEV("5", "192.0.2.11", "\"inputs\":" INPUTS ",") "," DEV("6", "192.0.2.10", "") "]}"),
    S(HEAD DEV("5", "192.0.2.12", "") "," DEV("6", "192.0.2.13", "") "," DEV("7", "192.0.2.14", "") "," DEV("8", "192.0.2.15", "") ","
      DEV("9", "192.0.2.16", "") "]}")};
static const seed_t inputs[] = {S(INPUTS), S("[]"), S("[{\"name\":\"HDMI 1\"},{\"command\":\"Input WiFi\",\"name\":\"\"}]")};
static const char *toks[] = {"\"", "\\", "\\u00e9", "\\u2019", "{", "}", ":", ",", "\"host\":\"", "\"device_id\":\"", "\"psk\":\"",
    "\"value\":", "\"ts\":", "[", "]", "\"inputs\":[", "\"name\":\"", "\"command\":\"Input", "\"id\":\"", "-1", "99999999999999999999", "\"press\"", "\"repeat\"", "%s%n", "\xBF", "\xFF", "\x7F", "\x9F",
    "\x5B\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", "\x7B\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", "\xBB\x80", "\x64mode", "\x66volume",
    "\x64mute", "\x65value", "\x78\x20", "\x1B\xFF", "\xC1"};

static size_t mutate(unsigned char *b, size_t n, size_t cap, unsigned most) {
    for (unsigned m = 1 + (unsigned)(rnd() % most); m; m--) {
        size_t pos = rnd() % (n + 1), l;
        switch (rnd() % 6) {
        case 0: if (n) b[rnd() % n] = (unsigned char)rnd(); break;
        case 1: if (n) b[rnd() % n] ^= (unsigned char)(1u << rnd() % 8); break;
        case 2: l = 1 + rnd() % 32; if (l > n - pos) l = n - pos; memmove(b + pos, b + pos + l, n - pos - l); n -= l; break;
        case 3: { const char *t = toks[rnd() % N(toks)]; l = strlen(t);
                if (n + l <= cap) { memmove(b + pos + l, b + pos, n - pos); memcpy(b + pos, t, l); n += l; } } break;
        case 4: l = 1 + rnd() % 200; if (l > n - pos) l = n - pos;   /* repeat a part */
                if (n + l <= cap) { memmove(b + pos + l, b + pos, n - pos); n += l; } break;
        default: if (one_in(4)) n = pos; break;
        }
    }
    return n;
}

static size_t pick(const seed_t *s, size_t ns, unsigned char *b, size_t cap, unsigned clean) {
    const seed_t *x = &s[rnd() % ns];
    memcpy(b, x->b, x->n);
    return one_in(clean) ? x->n : mutate(b, x->n, cap, 6);
}

/* --- the fake bar --- */
static uint64_t srv_seq;
static int hs_clean;   /* this case's handshake is not mutated */

static size_t bar_record(unsigned char *o, int type, int epoch, const unsigned char *p, size_t n) {
    size_t i, l = n;
    o[0] = (unsigned char)type; o[1] = 0xFE; o[2] = 0xFD; o[3] = 0; o[4] = (unsigned char)epoch;
    for (i = 0; i < 6; i++) o[5 + i] = (unsigned char)(srv_seq >> (40 - 8 * i));
    srv_seq += one_in(20) ? rnd() % 100 : 1;
    memcpy(o + 13 + (epoch ? 16 : 0), p, n);
    if (epoch) {
        unsigned char iv[16];
        size_t pad = 15 - (n + 32) % 16;
        memset(o + 13, 0x5A, 16);
        memset(iv, 0x5A, 16);
        ocf_mac(cur->c.smac, o + 3, type, p, n, o + 29 + n);
        memset(o + 29 + n + 32, (int)pad, pad + 1);
        br_aes_ct_cbcenc_run(&srv_enc, iv, o + 29, n + 32 + pad + 1);
        l = 16 + n + 32 + pad + 1;
    }
    o[11] = (unsigned char)(l >> 8); o[12] = (unsigned char)l;
    return 13 + l;
}

static void push(const unsigned char *b, size_t n) {
    if (qn == (int)N(q) || n > sizeof q[0].b) return;
    int i = (qh + qn++) % (int)N(q);
    memcpy(q[i].b, b, n);
    q[i].n = n;
}

/* one handshake message, now and then in two fragments, mutated or cut */
static void bar_hs(int type, int seq, int epoch, const unsigned char *body, size_t n) {
    unsigned char m[12 + 700], d[1500];
    size_t cut = !hs_clean && one_in(4) && n ? rnd() % n : 0, off = 0, l = 0;
    do {
        size_t fl = cut && !off ? cut : n - off, ml;
        m[0] = (unsigned char)type;
        ocf_put24(m + 1, n);
        m[4] = 0; m[5] = (unsigned char)seq;
        ocf_put24(m + 6, off); ocf_put24(m + 9, fl);
        memcpy(m + 12, body + off, fl);
        ml = 12 + fl;
        if (!hs_clean && one_in(4)) ml = mutate(m, ml, sizeof m, 2);
        l += bar_record(d + l, 22, epoch, m, ml);
        off += fl;
    } while (off < n);
    if (!hs_clean && one_in(10)) l = mutate(d, l, sizeof d, 2);
    push(d, l);
}

static void bar_handshake(const unsigned char *p, size_t n) {
    unsigned char b[700];
    size_t l = 0, gl;
    if (p[0] != 22 || n < 13 + 12) return;
    if (!hs_clean && one_in(20)) {
        unsigned char d[16], a[2] = {(unsigned char)(1 + rnd() % 2), (unsigned char)(one_in(2) ? 40 : rnd())};
        push(d, bar_record(d, 21, 0, a, 2));
    }
    if (p[13] == 1 && !p[13 + 12 + 35]) {          /* ClientHello, no cookie: HelloVerifyRequest */
        b[0] = 0xFE; b[1] = 0xFF;
        b[2] = (unsigned char)(1 + rnd() % 255);
        memset(b + 3, 'c', b[2]);
        srv_seq = 0;
        bar_hs(3, 0, 0, b, 3u + b[2]);
    } else if (p[13] == 1) {                       /* ServerHello, ServerKeyExchange, ServerHelloDone */
        memset(b, 1, 34);
        b[0] = 0xFE; b[1] = 0xFD;
        b[34] = 32;
        memset(b + 35, 2, 32);
        l = 67;
        b[l++] = 0xC0; b[l++] = 0x37; b[l++] = 0;
        bar_hs(2, 1, 0, b, l);
        const unsigned char *g = br_ec_p256_m15.generator(BR_EC_secp256r1, &gl);
        l = one_in(3) ? rnd() % 300 : 0;           /* the PSK hint */
        memset(b + 2, 'h', l);
        b[0] = (unsigned char)(l >> 8); b[1] = (unsigned char)l;
        l += 2;
        b[l++] = 3; b[l++] = 0; b[l++] = 0x17; b[l++] = 65;
        memcpy(b + l, g, gl);
        bar_hs(12, 2, 0, b, l + gl);
        bar_hs(14, 3, 0, b, !hs_clean && one_in(8) ? rnd() % 700 : 0);
    } else if (p[13] == 16) {                      /* our flight: ChangeCipherSpec, Finished */
        unsigned char d[64];
        push(d, bar_record(d, 20, 0, (const unsigned char *)"\x01", 1));
        srv_seq = 0;
        memset(b, 'F', 12);
        bar_hs(20, 4, 1, b, 12);
    }
}

static void bar_answer(int fd, const unsigned char *p, size_t n) {
    unsigned char m[1300], d[1500];
    size_t l = 0;
    for (bar_t *b = s_bar; b < s_bar + MAX_BARS; b++) if (b->sb.c.fd == fd) cur = &b->sb;
    if (!cur->c.up) { bar_handshake(p, n); return; }
    if (p[0] != 23 || one_in(30)) return;          /* an alert, or the answer is lost */
    if (one_in(60)) {
        unsigned char a[2] = {(unsigned char)(rnd() % 3), (unsigned char)(rnd() % 50)};
        push(d, bar_record(d, 21, 1, a, rnd() % 3));
        return;
    }
    int separate = one_in(8);
    if (separate) {                                /* an empty ACK, the answer as a CON after it */
        m[0] = 0x60; m[1] = 0; m[2] = (unsigned char)(cur->c.mid >> 8); m[3] = (unsigned char)cur->c.mid;
        push(d, bar_record(d, 23, 1, m, 4));
    }
    m[l++] = separate ? 0x44 : 0x64;
    m[l++] = one_in(12) ? (unsigned char)rnd() : one_in(2) ? 0x45 : 0x44;
    if (p && !one_in(8)) m[1] = 0x45;
    m[l++] = (unsigned char)(cur->c.mid >> 8); m[l++] = (unsigned char)cur->c.mid;
    memcpy(m + l, &cur->c.token, 4); l += 4;
    if (one_in(3)) { memcpy(m + l, "\xC1\x3C\xD1\xE4\x01\xE1\x01\x00\x07", 9); l += one_in(4) ? rnd() % 10 : 9; }
    if (one_in(20)) l = 8 + mutate(m + 8, l - 8, 100, 3);
    m[l++] = 0xFF;
    l += pick(cbor, N(cbor), m + l, 1100, 3);
    if (one_in(15)) l = mutate(m, l, 1300, 3);
    l = bar_record(d, 23, 1, m, l);
    if (one_in(30)) l = mutate(d, l, sizeof d, 2);
    push(d, l);
}

/* the plain answer to "which port", mutated */
static void bar_res(const unsigned char *ask) {
    static const char links[] = "\xFF\x81\xBF\x63sec\xF4\xFF\xBF\x63sec\xF5\x64port\x19\xBD\x78\xFF";
    unsigned char m[300] = {0x62, 0x45};
    size_t n = 6 + sizeof links - 1;
    memcpy(m + 2, ask + 2, 4);
    memcpy(m + 6, links, sizeof links - 1);
    if (!one_in(3)) n = 6 + mutate(m + 6, n - 6, sizeof m - 6, 3);
    if (one_in(10)) n = mutate(m, n, sizeof m, 3);
    push(m, n);
}

/* --- a case --- */
static bar_t up_bar;           /* a bar with a session opened once: each case starts from it */
static br_aes_ct_cbcenc_keys up_enc;
static uint64_t up_seq;
static long opened;

static void reset(void) {
    for (bar_t *b = s_bar; b < s_bar + MAX_BARS; b++) {
        if (b->sb.c.fd > 0) close(b->sb.c.fd);
        b->sb.c.fd = -1;
        b->sb.c.up = 0;
        bar_free(b);
    }
    if (up_bar.dev[0]) {
        s_bar[0] = up_bar;
        s_bar[0].sb.c.fd = f_socket(0, 0, 0);
    }
    cur = &s_bar[0].sb;
    srv_enc = up_enc;
    srv_seq = up_seq;
    memset(&s_inv, 0, sizeof s_inv);
    s_npend = qh = qn = s_dirty = 0;
    hubq[0] = 0;
    s_seq = s_sent_at = 0;
    now_ms = 1000000;
    polls = 0;
}

/* the readers on a buffer of the exact size, where ASan sees one byte too many */
static void parsers(void) {
    static volatile long sink;   /* else the compiler drops the reads */
    static const char *const keys[] = {"value", "mode", "volume", "mute", "", "supportedModes"};
    unsigned char b[1200], out[64];
    size_t n = pick(cbor, N(cbor), b, sizeof b, 20);
    if (one_in(2)) n = rnd() % (n + 1);
    unsigned char *x = malloc(n ? n : 1);
    memcpy(x, b, n);
    for (size_t k = 0; n && k < N(keys); k++) {
        const unsigned char *v = ocf_cbor_get(x, n, keys[k]);
        uint64_t u;
        sink += ocf_cbor_bool(v);
        sink += ocf_cbor_uint(v, x + n);
        if (v) sink += ocf_cbor_head(&v, x + n, &u);
    }
    if (n >= 1) ocf_unprotect(&cur->c, (const unsigned char *)"\x17\xFE\xFD\0\1\0\0\0\0\0\1\0\0", x, n);
    free(x);
    b[n < sizeof b ? n : n - 1] = 0;
    sb_hex((char *)b, out, rnd() % sizeof out);
}

/* the Hub's device list, mutated */
static void device_list(void) {
    unsigned char b[8192];
    size_t n = pick(lists, N(lists), b, sizeof b, 3), i;
    memset(&s_inv, 0, sizeof s_inv);
    for (bar_t *x = s_bar; x < s_bar + MAX_BARS; x++) x->seen = 0;
    for (i = 0; i < n && !s_inv.ok; i++) inv_char(&s_inv, (char)b[i], listed);
    if (s_inv.ok)
        for (bar_t *x = s_bar; x < s_bar + MAX_BARS; x++) if (x->dev[0] && !x->seen) bar_free(x);
    n = pick(inputs, N(inputs), b, sizeof b, 4);
    if (one_in(4)) {   /* an entry longer than the plugin keeps, with quotes and escapes in it */
        size_t at = rnd() % (n + 1), l = 300 + rnd() % 500, k;
        memmove(b + at + l, b + at, n - at);
        for (k = 0; k < l; k++) b[at + k] = one_in(40) ? (unsigned char)"\\\"{}"[rnd() % 4] : 'x';
        n += l;
    }
    char *x = malloc(n + 1);
    memcpy(x, b, n);
    x[n] = 0;
    read_inputs(&s_bar[rnd() % MAX_BARS], x);
    free(x);
}

/* a report of every slot in any state, with ids and names as long as they get */
static void any_report(void) {
    for (bar_t *x = s_bar; x < s_bar + MAX_BARS; x++) {
        char fill = "a\"\\\x01\xC3"[rnd() % 5];
        if (!x->dev[0] || one_in(2)) memset(x->dev, fill, 1 + rnd() % (sizeof x->dev - 1));
        size_t i = rnd() % N_INPUTS;
        memset(x->names[i], fill, rnd() % sizeof x->names[i]);
        snprintf(x->mode, sizeof x->mode, "%s", sb_inputs[i]);
        x->avail = (int)(rnd() % 5) - 1; x->power = one_in(2); x->mute = one_in(2); x->vol = (int)(rnd() % 101);
        x->report = !one_in(8);
    }
    report(HUBFD);
}

static void run_case(void) {
    unsigned char b[4096];
    char *x;
    size_t n;
    reset();
    hs_clean = one_in(3);
    parsers();
    if (one_in(8)) sb_close(&s_bar[0].sb);         /* this case opens its own session */
    for (int k = 1 + (int)(rnd() % 4); k; k--) {
        if (one_in(4)) {   /* a held key with its next repeat waiting */
            handle(HUBFD, (const char *)json[one_in(2) ? 5 : 6].b);
            memcpy(hubq, json[N(json) - 3].b, json[N(json) - 3].n + 1);
            if (one_in(2)) s_bar[0].sb.vol = -1;
            handle(HUBFD, (const char *)json[5].b);
        }
        if (one_in(3)) device_list();
        if (one_in(3)) { n = pick(json, N(json), b, sizeof hubq - 1, 2); memcpy(hubq, b, n); hubq[n] = 0; }
        n = pick(json, N(json), b, sizeof b - 1, 3);
        b[n] = 0;
        x = strdup((char *)b);
        handle(HUBFD, x);
        free(x);
        if (s_npend) { s_npend = 0; handle(HUBFD, s_pend); }
        for (int i = (int)(rnd() % (one_in(8) ? 60 : 12)); i; i--) {   /* long enough to read every bar */
            now_ms += rnd() % 3000;
            if (one_in(6)) now_ms += SB_IDLE_MS;
            for (bar_t *a = s_bar; a < s_bar + MAX_BARS; a++) idle(a);
            if (s_dirty) report(HUBFD);
        }
        if (s_bar[0].sb.c.up) opened++;
    }
    any_report();
}

static void on_death(void) { fprintf(stderr, "case state x%llx\n", (unsigned long long)case_rs); }

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "fuzz <cases> <seed | x<state>>\n"); return 2; }
    setenv("HARMONY_HUB_SOCKET", "/nowhere", 1);
    __sanitizer_set_death_callback(on_death);
    signal(SIGABRT, SIG_DFL);
    if (!freopen("/dev/null", "w", stdout)) return 2;
    s_session = 1;
    hs_clean = 1;                                  /* one clean session, the same in every run */
    while (!s_bar[0].sb.c.up) { reset(); handle(HUBFD, (const char *)json[0].b); }
    up_enc = srv_enc; up_seq = srv_seq;
    up_bar = s_bar[0];
    s_bar[0].sb.c.fd = -1;
    if (argv[2][0] == 'x') rs = strtoull(argv[2] + 1, NULL, 16);
    else rs ^= strtoull(argv[2], NULL, 10) * 0x9E3779B97F4A7C15ULL;
    long cases = atol(argv[1]);
    for (long i = 0; i < cases; i++) { case_rs = rs; run_case(); }
    fprintf(stderr, "ok %ld cases, session still open after %ld datagrams\n", cases, opened);
    return 0;
}
