/* A fake Samsung soundbar for test_fake_soundbar.py: the device side of DTLS 1.2 ECDHE-PSK
 * (HelloVerifyRequest cookie, then ServerHello, ServerKeyExchange with no signature,
 * ServerHelloDone; it checks the client's Finished) and CoAP over it, answering the four
 * resources the plugin uses with indefinite-length CBOR maps as the real bar does.
 * One client at a time; a new ClientHello replaces the session, as on the device.
 *
 *   fake_soundbar <udp port> <psk hex> [plain port]
 * On the plain port it answers /oic/res with its secure port, from another port as the real bar does.
 * Logs one line per event on stdout. SIGUSR1 forgets the session without a word (a reboot),
 * SIGHUP answers the next input write without switching (just powered on), SIGALRM loses the
 * answer to the next write, SIGVTALRM refuses the next write, SIGPROF refuses the next two handshakes,
 * SIGWINCH loses the next ClientHello, SIGXCPU toggles the audio resource away, SIGXFSZ answers
 * the next read after 1.2 s, SIGURG loses our next Finished. A record seen before is dropped, as by any
 * DTLS peer with replay protection. */
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include "soundbar.h"

static volatile sig_atomic_t s_forget;
static int s_fd;
static struct sockaddr_in s_peer;
static unsigned char s_psk[32];
static size_t s_psklen;

static ocf_t s;   /* cmac/enc: what we send (server keys); smac/dec: what we read (client keys) */
static int s_st;  /* 0 idle, 1 cookie sent, 2 our flight sent, 3 established */
static unsigned char s_crand[32], s_srand[32], s_ts[2048], s_master[48];
static size_t s_tsl;
static br_ec_private_key s_sk;
static unsigned char s_skb[BR_EC_KBUF_PRIV_MAX_SIZE];

static int s_power, s_mute, s_volume = 10;
static char s_mode[64] = "hdmi1", s_smode[64] = "adaptive sound";   /* as big as on_coap's t */

static void on_usr1(int sig) { (void)sig; s_forget = 1; }
static volatile sig_atomic_t s_slow;   /* SIGUSR2 toggles: answer after 300 ms, as the real bar */
static void on_usr2(int sig) { (void)sig; s_slow = !s_slow; }
static volatile sig_atomic_t s_deaf, s_lose, s_refuse, s_refuse_hs, s_lose_hs;
static void on_prof(int sig) { (void)sig; s_refuse_hs = 2; }
static volatile sig_atomic_t s_no_audio, s_late;
static void on_xfsz(int sig) { (void)sig; s_late = 1; }
static void on_xcpu(int sig) { (void)sig; s_no_audio = !s_no_audio; }
static volatile sig_atomic_t s_lose_fin;
static void on_urg(int sig) { (void)sig; s_lose_fin = 1; }
static void on_winch(int sig) { (void)sig; s_lose_hs = 1; }
static void on_vtalrm(int sig) { (void)sig; s_refuse = 1; }
static void on_hup(int sig) { (void)sig; s_deaf = 1; }
static void on_alrm(int sig) { (void)sig; s_lose = 1; }

static void say(const unsigned char *d, size_t n) {
    sendto(s_fd, d, n, 0, (struct sockaddr *)&s_peer, sizeof s_peer);
}

static void reset(void) {
    unsigned char seed[32];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, seed, sizeof seed) != (ssize_t)sizeof seed) exit(2);
    close(fd);
    memset(&s, 0, sizeof s);
    s.fd = -1;
    br_hmac_drbg_init(&s.rng, &br_sha256_vtable, seed, sizeof seed);
    s_st = 0;
}

static void append(const unsigned char *msg, size_t n) {
    if (s_tsl + n <= sizeof s_ts) { memcpy(s_ts + s_tsl, msg, n); s_tsl += n; }
}

static void finished(const char *label, unsigned char out[12]) {
    unsigned char h[32];
    br_sha256_context c;
    br_sha256_init(&c);
    br_sha256_update(&c, s_ts, s_tsl);
    br_sha256_out(&c, h);
    ocf_prf(out, 12, s_master, 48, label, h, NULL);
}

/* One handshake message as a record, appended to the transcript when ts is set */
static size_t hs(unsigned char *out, int type, const unsigned char *body, size_t n, unsigned char *ts) {
    unsigned char m[12 + 320];
    size_t l = ocf_hs_msg(&s, m, type, body, n);
    if (ts) append(m, l);
    return ocf_record(&s, out, 22, m, l);
}

/* ChangeCipherSpec and Finished; again (with new sequence numbers) when the client repeats its flight */
static void send_finished(void) {
    static unsigned char fin[24];
    unsigned char out[256], v[12];
    uint64_t seq = s.epoch ? s.seq : 0;
    size_t o;
    if (!s.epoch) {
        finished("server finished", v);
        ocf_hs_msg(&s, fin, 20, v, 12);
    }
    s.epoch = 0;
    o = ocf_record(&s, out, 20, (const unsigned char *)"\x01", 1);
    s.epoch = 1;
    s.seq = seq;
    o += ocf_record(&s, out + o, 22, fin, sizeof fin);
    if (s_lose_fin) { s_lose_fin = 0; printf("lost our Finished\n"); return; }
    say(out, o);
}

static void on_handshake(const unsigned char *m, size_t n) {
    unsigned char out[1024], b[256];
    size_t o = 0, k = 0, ml = ocf_get24(m + 1);
    const unsigned char *body = m + 12;
    if (ml + 12 > n) return;
    if (m[0] == 1) {                                   /* ClientHello */
        size_t sid = body[34], cl = body[35 + sid];
        if (s_lose_hs) { s_lose_hs = 0; printf("lost a ClientHello\n"); return; }
        if (s_refuse_hs) {
            s_refuse_hs--;
            reset();
            printf("refused a handshake\n");
            say(out, ocf_record(&s, out, 21, (const unsigned char *)"\x02\x28", 2));
            return;
        }
        if (cl == 0) {                                 /* no cookie: ask for one */
            reset();
            memcpy(b, "\xFE\xFD\x03" "abc", 6);
            o = hs(out, 3, b, 6, NULL);
            say(out, o);
            s_st = 1;
            return;
        }
        if (s_st != 1 || cl != 3 || memcmp(body + 36 + sid, "abc", 3)) return;
        printf("handshake from port %d\n", ntohs(s_peer.sin_port));
        memcpy(s_crand, body + 2, 32);
        s_tsl = 0;
        append(m, 12 + ml);
        br_hmac_drbg_generate(&s.rng, s_srand, 32);
        b[k++] = 0xFE; b[k++] = 0xFD;
        memcpy(b + k, s_srand, 32); k += 32;
        b[k++] = 0;                                    /* session id */
        b[k++] = 0xC0; b[k++] = 0x37; b[k++] = 0;      /* suite, no compression */
        o = hs(out, 2, b, k, s_ts);
        k = 0;
        b[k++] = 0; b[k++] = 0;                        /* empty psk_identity_hint */
        b[k++] = 3; b[k++] = 0; b[k++] = 0x17; b[k++] = 65;
        br_ec_keygen(&s.rng.vtable, &br_ec_p256_m15, &s_sk, s_skb, BR_EC_secp256r1);
        {
            br_ec_public_key pk;
            unsigned char pkb[BR_EC_KBUF_PUB_MAX_SIZE];
            br_ec_compute_pub(&br_ec_p256_m15, &pk, pkb, &s_sk);
            memcpy(b + k, pkb, 65); k += 65;
        }
        o += hs(out + o, 12, b, k, s_ts);
        o += hs(out + o, 14, b, 0, s_ts);
        say(out, o);
        s_st = 2;
    } else if (m[0] == 16 && s_st == 2) {              /* ClientKeyExchange */
        size_t il = (size_t)body[0] << 8 | body[1];
        unsigned char pt[65], pre[70], kb[96];
        if (2 + il + 66 > ml || body[2 + il] != 65) return;
        append(m, 12 + ml);
        memcpy(pt, body + 3 + il, 65);
        if (!br_ec_p256_m15.mul(pt, 65, s_sk.x, s_sk.xlen, BR_EC_secp256r1)) return;
        pre[0] = 0; pre[1] = 32;
        memcpy(pre + 2, pt + 1, 32);
        pre[34] = 0; pre[35] = (unsigned char)s_psklen;
        memcpy(pre + 36, s_psk, s_psklen);
        ocf_prf(s_master, 48, pre, 36 + s_psklen, "master secret", s_crand, s_srand);
        ocf_prf(kb, 96, s_master, 48, "key expansion", s_srand, s_crand);
        memcpy(s.smac, kb, 32);
        memcpy(s.cmac, kb + 32, 32);
        br_aes_ct_cbcdec_init(&s.dec, kb + 64, 16);
        br_aes_ct_cbcenc_init(&s.enc, kb + 80, 16);
    } else if (m[0] == 20 && s_st == 2) {              /* client Finished, decrypted */
        unsigned char want[12];
        finished("client finished", want);
        if (ml != 12 || memcmp(want, body, 12)) { printf("bad client Finished\n"); s_st = 0; return; }
        append(m, 12 + ml);
        send_finished();
        s_st = 3;
        printf("established\n");
    } else if (m[0] == 20 && s_st == 3) {
        printf("the client repeats its Finished\n");
        send_finished();
    }
}

static size_t state(const char *path, unsigned char *o) {
    size_t n = 0;
    o[n++] = 0xBF;
    if (!strcmp(path, SB_SWITCH)) {
        n += ocf_cbor_text(o + n, "value");
        o[n++] = s_power ? 0xF5 : 0xF4;
    } else if (!strcmp(path, SB_AUDIO)) {
        n += ocf_cbor_text(o + n, "mute");
        o[n++] = s_mute ? 0xF5 : 0xF4;
        n += ocf_cbor_text(o + n, "volume");
        n += ocf_cbor_put(o + n, 0, (unsigned)s_volume);
    } else if (!strcmp(path, SB_MODE)) {
        n += ocf_cbor_text(o + n, "mode");
        n += ocf_cbor_text(o + n, s_mode);
    } else if (!strcmp(path, SB_SOUNDMODE)) {
        n += ocf_cbor_text(o + n, SB_SOUNDMODE_KEY);
        n += ocf_cbor_text(o + n, s_smode);
    } else {
        return 0;
    }
    o[n++] = 0xFF;
    return n;
}

static int text(const unsigned char *v, const unsigned char *end, char *out, size_t cap) {
    uint64_t l;
    if (!v || ocf_cbor_head(&v, end, &l) != 3 || l >= cap || (uint64_t)(end - v) < l) return -1;
    memcpy(out, v, l);
    out[l] = 0;
    return 0;
}

/* One CoAP request: apply it, log it, answer with a piggybacked ACK */
static void on_coap(const unsigned char *d, size_t n) {
    char path[256] = "", t[64];
    unsigned char r[600], body[200], rec[800];
    const unsigned char *pl = NULL, *end = d + n;
    size_t i, k = 0, bl = 0;
    int tkl = d[0] & 15, num = 0, code = 0x84;
    if (n < 4 || (d[0] >> 4 & 3) != 0) return;
    for (i = 4 + (size_t)tkl; i < n && d[i] != 0xFF;) {
        int dl = d[i] >> 4;
        size_t ln = d[i] & 15;
        i++;
        if (dl == 13) dl = d[i++] + 13;
        if (ln == 13) ln = d[i++] + 13u;
        num += dl;
        if (num == 11 && strlen(path) + ln + 2 < sizeof path) {
            strcat(path, "/");
            strncat(path, (const char *)d + i, ln);
        }
        i += ln;
    }
    if (i < n) pl = d + i + 1;
    if (d[1] == 1) {                                   /* GET */
        printf("GET %s\n", path);
        bl = s_no_audio && !strcmp(path, SB_AUDIO) ? 0 : state(path, body);
        code = bl ? 0x45 : 0x84;
        if (s_late) { s_late = 0; printf("late\n"); usleep(1200000); }
    } else if (d[1] == 2 && pl) {                      /* POST */
        const unsigned char *v;
        long x;
        int ok = 0;
        if (s_refuse) {
            s_refuse = 0;
            printf("POST %s refused\n", path);
        } else if (!strcmp(path, SB_SWITCH) && (x = ocf_cbor_bool(ocf_cbor_get(pl, (size_t)(end - pl), "value"))) >= 0) {
            s_power = (int)x;
            ok = printf("POST %s value=%s\n", path, x ? "true" : "false");
        } else if (!strcmp(path, SB_AUDIO) && (x = ocf_cbor_bool(ocf_cbor_get(pl, (size_t)(end - pl), "mute"))) >= 0) {
            s_mute = (int)x;
            ok = printf("POST %s mute=%s\n", path, x ? "true" : "false");
        } else if (!strcmp(path, SB_AUDIO) && (x = ocf_cbor_uint(ocf_cbor_get(pl, (size_t)(end - pl), "volume"), end)) >= 0
                   && x <= 100) {
            s_volume = (int)x;
            ok = printf("POST %s volume=%ld\n", path, x);
        } else if (!strcmp(path, SB_VOLSTEP) && (v = ocf_cbor_get(pl, (size_t)(end - pl), SB_VOLSTEP_KEY))
                   && !text(v, end, t, sizeof t)) {
            int up = !strcmp(t, "volumeUp");
            if (up || !strcmp(t, "volumeDown")) {   /* anything else: 2.04 and no change, as the bar */
                s_volume += up ? (s_volume < 100) : -(s_volume > 0);
                s_mute = 0;
            }
            ok = printf("POST %s %s\n", path, t);
        } else if (!strcmp(path, SB_MODE) && (v = ocf_cbor_get(pl, (size_t)(end - pl), "mode")) && !text(v, end, t, sizeof t)) {
            if (!s_deaf) snprintf(s_mode, sizeof s_mode, "%s", t);
            s_deaf = 0;
            ok = printf("POST %s mode=%s\n", path, t);
        } else if (!strcmp(path, SB_SOUNDMODE) && (v = ocf_cbor_get(pl, (size_t)(end - pl), SB_SOUNDMODE_KEY))
                   && !text(v, end, t, sizeof t)) {
            snprintf(s_smode, sizeof s_smode, "%s", t);
            ok = printf("POST %s soundmode=%s\n", path, t);
        } else {
            printf("POST %s refused\n", path);
        }
        code = ok ? 0x44 : 0x80;
        if (s_lose) { s_lose = 0; return; }
    }
    if (s_slow) usleep(300000);
    r[k++] = (unsigned char)(0x60 | tkl);             /* ACK, same message ID and token */
    r[k++] = (unsigned char)code;
    memcpy(r + k, d + 2, 2 + (size_t)tkl);
    k += 2 + (size_t)tkl;
    if (bl) {
        r[k++] = 0xC1; r[k++] = 60;                    /* Content-Format: CBOR */
        r[k++] = 0xFF;
        memcpy(r + k, body, bl);
        k += bl;
    }
    say(rec, ocf_record(&s, rec, 23, r, k));
}

/* The first block of /oic/res: a link without a secure port, then one with it */
static void on_res(int fd, int from, int port) {
    unsigned char d[OCF_DGRAM], r[128];
    struct sockaddr_in p;
    socklen_t al = sizeof p;
    size_t k = 6;
    ssize_t n = recvfrom(fd, d, sizeof d, 0, (struct sockaddr *)&p, &al);
    if (n != 14 || memcmp(d + 6, "\xB3oic\x03res", 8)) return;
    r[0] = 0x62; r[1] = 0x45;
    memcpy(r + 2, d + 2, 4);
    r[k++] = 0xFF;
    memcpy(r + k, "\xBF\x63sec\xF4\x64port\x01\xFF\xBF\x63sec\xF5\x64port", 24); k += 24;
    k += ocf_cbor_put(r + k, 0, (unsigned)port);
    sendto(from, r, k, 0, (struct sockaddr *)&p, al);
}

int main(int argc, char **argv) {
    struct sockaddr_in a;
    int res = -1, from = -1;
    unsigned char dg[OCF_DGRAM];
    if (argc < 3 || argc > 4 || !(s_psklen = sb_hex(argv[2], s_psk, sizeof s_psk))) {
        fprintf(stderr, "usage: fake_soundbar <port> <psk hex> [plain port]\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGUSR1, on_usr1);
    signal(SIGUSR2, on_usr2);
    signal(SIGHUP, on_hup);
    signal(SIGALRM, on_alrm);
    signal(SIGVTALRM, on_vtalrm);
    signal(SIGPROF, on_prof);
    signal(SIGWINCH, on_winch);
    signal(SIGXCPU, on_xcpu);
    signal(SIGXFSZ, on_xfsz);
    signal(SIGURG, on_urg);
    s_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(argv[1]));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s_fd, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 2; }
    if (argc == 4) {
        res = socket(AF_INET, SOCK_DGRAM, 0);
        from = socket(AF_INET, SOCK_DGRAM, 0);
        a.sin_port = htons((uint16_t)atoi(argv[3]));
        if (bind(res, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 2; }
        a.sin_port = 0;
        if (bind(from, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 2; }
    }
    reset();
    printf("listening\n");
    for (;;) {
        struct pollfd pf[2] = {{s_fd, POLLIN, 0}, {res, POLLIN, 0}};
        socklen_t al = sizeof s_peer;
        ssize_t n;
        size_t off = 0;
        if (s_forget) { s_forget = 0; reset(); printf("forgot the session\n"); }
        if (poll(pf, 2, 100) <= 0) continue;
        if (pf[1].revents) on_res(res, from, atoi(argv[1]));
        if (!pf[0].revents) continue;
        n = recvfrom(s_fd, dg, sizeof dg, 0, (struct sockaddr *)&s_peer, &al);
        while (n > 0 && off + 13 <= (size_t)n) {
            unsigned char *r = dg + off, *p = r + 13;
            size_t rl = (size_t)r[11] << 8 | r[12];
            long pl = (long)rl;
            off += 13 + rl;
            if (off > (size_t)n) break;
            if (r[4] == 1) {                           /* epoch 1 */
                uint64_t seq = 0;
                int i;
                for (i = 0; i < 6; i++) seq = seq << 8 | r[5 + i];
                if (s_st >= 2 && ocf_replayed(&s, seq)) { printf("dropped a replayed record\n"); continue; }
                if (s_st < 2 || (pl = ocf_unprotect(&s, r, p, rl)) < 0) {
                    if (s_st == 2) {                   /* the client's keys differ: wrong PSK */
                        unsigned char al2[2] = {2, 20}, out[32];
                        printf("bad record MAC in handshake\n");
                        say(out, ocf_record(&s, out, 21, al2, 2));
                        s_st = 0;
                    } else if (s_st < 2) {
                        printf("no session\n");
                    }
                    continue;
                }
                ocf_accept(&s, seq);
                p += 16;
            }
            if (r[0] == 22) on_handshake(p, (size_t)pl);
            else if (r[0] == 23 && s_st == 3) on_coap(p, (size_t)pl);
            else if (r[0] == 21 && pl >= 2 && p[1] == 0) { printf("close_notify\n"); reset(); }
        }
    }
}
