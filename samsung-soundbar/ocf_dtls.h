/* CoAP over DTLS 1.2 PSK for Samsung OCF devices (soundbars): the one suite they offer,
 * TLS_ECDHE_PSK_WITH_AES_128_CBC_SHA256 (0xC037), client side only, ported from
 * smartthings-local 0.1.27 (protocol/_dtls_psk.py, _dtls_base.py). The device runs Mbed TLS
 * 2.7.8 with MBEDTLS_LIGHT_DEVICE: MAC-then-encrypt, classic master secret, no resumption.
 *
 * Header only. Calls only names the Hub's libbearssl.so.0 exports (scripts/bearssl_exports.txt).
 * Blocking calls with a caller-given deadline; one session per ocf_t. */
#ifndef OCF_DTLS_H
#define OCF_DTLS_H

#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "bearssl.h"

#ifndef PLG_FN
#define PLG_FN static __attribute__((unused))
#endif

#define OCF_DGRAM 1500
#define OCF_HS_RTO_MS 400   /* the bar answers a handshake flight in under 100 ms; callers give 1 s or so */

typedef struct {
    int fd, up;
    uint16_t epoch;      /* our send epoch */
    uint64_t seq;        /* our next record sequence number */
    uint16_t msg_seq;    /* our next handshake message_seq */
    uint64_t rhi, rmap;  /* epoch 1 anti-replay window (RFC 6347 4.1.2.6) */
    int rany;
    unsigned char cmac[32], smac[32];
    br_aes_ct_cbcenc_keys enc;
    br_aes_ct_cbcdec_keys dec;
    br_hmac_drbg_context rng;
    uint16_t mid;
    uint32_t token;
    int refused;         /* our first packet got a fatal alert */
    const char *err;     /* why the last call failed; never holds key material */
} ocf_t;

PLG_FN uint64_t ocf_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

PLG_FN int ocf_eq(const unsigned char *a, const unsigned char *b, size_t n) {
    unsigned d = 0;
    while (n--) d |= a[n] ^ b[n];
    return d == 0;
}

PLG_FN void ocf_put24(unsigned char *p, size_t v) {
    p[0] = (unsigned char)(v >> 16); p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)v;
}

PLG_FN size_t ocf_get24(const unsigned char *p) {
    return (size_t)p[0] << 16 | (size_t)p[1] << 8 | p[2];
}

PLG_FN void ocf_prf(void *dst, size_t len, const void *secret, size_t slen, const char *label,
                    const void *s1, const void *s2) {
    br_tls_prf_seed_chunk seed[2] = {{s1, 32}, {s2, 32}};
    br_tls12_sha256_prf(dst, len, secret, slen, label, s2 ? 2 : 1, seed);
}

/* HMAC-SHA256 over epoch(2) || seq(6) || type || FEFD || len(2) || payload */
PLG_FN void ocf_mac(const unsigned char *key, const unsigned char *es8, int type,
                    const unsigned char *p, size_t n, unsigned char *out) {
    br_hmac_key_context kc;
    br_hmac_context hc;
    unsigned char h[13];
    memcpy(h, es8, 8);
    h[8] = (unsigned char)type; h[9] = 0xFE; h[10] = 0xFD;
    h[11] = (unsigned char)(n >> 8); h[12] = (unsigned char)n;
    br_hmac_key_init(&kc, &br_sha256_vtable, key, 32);
    br_hmac_init(&hc, &kc, 0);
    br_hmac_update(&hc, h, 13);
    br_hmac_update(&hc, p, n);
    br_hmac_out(&hc, out);
}

/* out = IV || AES-128-CBC(payload || MAC || padding); returns its length */
PLG_FN size_t ocf_protect(ocf_t *c, const unsigned char *es8, int type,
                          const unsigned char *p, size_t n, unsigned char *out) {
    unsigned char iv[16];
    size_t m = n + 32, pad = 15 - m % 16, tot = m + pad + 1;
    br_hmac_drbg_generate(&c->rng, out, 16);
    memmove(out + 16, p, n);
    ocf_mac(c->cmac, es8, type, out + 16, n, out + 16 + n);
    memset(out + 16 + m, (int)pad, pad + 1);
    memcpy(iv, out, 16);
    br_aes_ct_cbcenc_run(&c->enc, iv, out + 16, tot);
    return 16 + tot;
}

/* Decrypts a record fragment in place: the payload is at frag + 16. Returns its length, or -1
 * when padding or MAC is wrong (one combined result). shortcut: not Lucky-13 hardened; the
 * peer is one LAN appliance, as in smartthings-local. */
PLG_FN long ocf_unprotect(ocf_t *c, const unsigned char *hdr, unsigned char *frag, size_t n) {
    unsigned char iv[16], mac[32], *p = frag + 16;
    size_t m = n - 16, i, pl;
    unsigned pad, bad = 0;
    if (n < 16 + 48 || n % 16) return -1;
    memcpy(iv, frag, 16);
    br_aes_ct_cbcdec_run(&c->dec, iv, p, m);
    pad = p[m - 1];
    if (pad + 1 + 32 > m) { bad = 1; pad = 0; }
    for (i = 0; i <= pad; i++) bad |= p[m - 1 - i] ^ pad;
    pl = m - pad - 1 - 32;
    ocf_mac(c->smac, hdr + 3, hdr[0], p, pl, mac);
    bad |= !ocf_eq(mac, p + pl, 32);
    return bad ? -1 : (long)pl;
}

PLG_FN int ocf_replayed(ocf_t *c, uint64_t s) {
    if (!c->rany || s > c->rhi) return 0;
    return c->rhi - s >= 64 || (c->rmap >> (c->rhi - s) & 1);
}

PLG_FN void ocf_accept(ocf_t *c, uint64_t s) {
    if (!c->rany || s > c->rhi) {
        uint64_t d = c->rany ? s - c->rhi : 64;
        c->rmap = d >= 64 ? 1 : c->rmap << d | 1;
        c->rhi = s;
        c->rany = 1;
    } else {
        c->rmap |= 1ULL << (c->rhi - s);
    }
}

/* Writes one record (encrypted at epoch 1) to out; returns its length */
PLG_FN size_t ocf_record(ocf_t *c, unsigned char *out, int type, const unsigned char *p, size_t n) {
    size_t fl, i;
    out[0] = (unsigned char)type; out[1] = 0xFE; out[2] = 0xFD;
    out[3] = (unsigned char)(c->epoch >> 8); out[4] = (unsigned char)c->epoch;
    for (i = 0; i < 6; i++) out[5 + i] = (unsigned char)(c->seq >> (40 - 8 * i));
    if (c->epoch) {
        fl = ocf_protect(c, out + 3, type, p, n, out + 13);
    } else {
        memmove(out + 13, p, n);
        fl = n;
    }
    out[11] = (unsigned char)(fl >> 8); out[12] = (unsigned char)fl;
    c->seq++;
    return 13 + fl;
}

/* One unfragmented handshake message, not yet in a record; returns its length */
PLG_FN size_t ocf_hs_msg(ocf_t *c, unsigned char *m, int type, const unsigned char *body, size_t n) {
    m[0] = (unsigned char)type;
    ocf_put24(m + 1, n);
    m[4] = (unsigned char)(c->msg_seq >> 8); m[5] = (unsigned char)c->msg_seq;
    ocf_put24(m + 6, 0);
    ocf_put24(m + 9, n);
    memcpy(m + 12, body, n);
    c->msg_seq++;
    return 12 + n;
}

/* Sends our flight, the n bytes of handshake messages at m: a ClientHello, or ClientKeyExchange and
 * Finished with the ChangeCipherSpec between them. The records are made anew each time: a repeat needs
 * its own sequence numbers (RFC 6347 4.2.2), a device with replay protection drops it otherwise.
 * seq holds the next one of each epoch. 0, or -1. */
PLG_FN int ocf_flight(ocf_t *c, uint64_t seq[2], const unsigned char *m, size_t n) {
    unsigned char d[600];
    size_t first = 12 + ocf_get24(m + 1), len;
    c->epoch = 0;
    c->seq = seq[0];
    len = ocf_record(c, d, 22, m, first);
    if (n > first) {
        len += ocf_record(c, d + len, 20, (const unsigned char *)"\x01", 1);
        seq[0] = c->seq;
        c->epoch = 1;
        c->seq = seq[1];
        len += ocf_record(c, d + len, 22, m + first, n - first);
    }
    seq[c->epoch] = c->seq;
    return send(c->fd, d, len, 0) < 0 ? -1 : 0;
}

PLG_FN size_t ocf_client_hello(ocf_t *c, unsigned char *out, const unsigned char *rnd,
                               const unsigned char *cookie, size_t clen) {
    static const unsigned char tail[] = {
        0x00, 0x02, 0xC0, 0x37,                         /* suites: C037 */
        0x01, 0x00,                                     /* null compression */
        0x00, 0x0E,                                     /* extensions */
        0x00, 0x0A, 0x00, 0x04, 0x00, 0x02, 0x00, 0x17, /* supported_groups: secp256r1 */
        0x00, 0x0B, 0x00, 0x02, 0x01, 0x00};            /* ec_point_formats: uncompressed */
    unsigned char b[2 + 32 + 1 + 1 + 255 + sizeof tail];
    size_t n = 0;
    b[n++] = 0xFE; b[n++] = 0xFD;
    memcpy(b + n, rnd, 32); n += 32;
    b[n++] = 0;                               /* session id */
    b[n++] = (unsigned char)clen;
    memcpy(b + n, cookie, clen); n += clen;
    memcpy(b + n, tail, sizeof tail); n += sizeof tail;
    return ocf_hs_msg(c, out, 1, b, n);
}

PLG_FN void ocf_drop(ocf_t *c, const char *why) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->up = 0;
    c->err = why;
}

/* Ends a handshake we give up on with a fatal handshake_failure at epoch 0: the firmware then
 * frees our peer entry at once (smartthings-local _abandon), else a retry from this port fails */
PLG_FN int ocf_abandon(ocf_t *c, const char *why) {
    unsigned char a[2] = {2, 40}, r[32];
    if (c->fd >= 0 && c->epoch == 0) {
        size_t n = ocf_record(c, r, 21, a, 2);
        (void)send(c->fd, r, n, 0);
    }
    ocf_drop(c, why);
    return -1;
}

/* Handshake with host:port from UDP source port srcport (0: any). Use a fixed srcport per host:
 * the firmware's peer table has no idle timeout, and a ClientHello from the same ip:port
 * replaces the stale entry. Returns 0, or -1 with c->err set. */
PLG_FN int ocf_connect(ocf_t *c, const char *host, int port, int srcport,
                       const unsigned char *id, size_t idlen,
                       const unsigned char *psk, size_t psklen, int timeout_ms) {
    const br_ec_impl *ec = &br_ec_p256_m15;
    /* ts, the transcript: a ClientHello (323 at most), three messages of hm's size, our 168 */
    unsigned char crand[32], srand[32], cookie[255] = {0}, ts[2304], peer[65], seed[48],
        dg[OCF_DGRAM], hm[512], master[48];
    size_t tsl = 0, clen = 0, fl_at = 0, flen, hlen = 0, hfill = 0;   /* our last flight: ts + fl_at, flen */
    uint64_t txseq[2] = {0, 0};
    int st = 0, htype = -1, one = 1, fd;
    unsigned rto = OCF_HS_RTO_MS;
    uint16_t next_rx = 0;
    uint64_t deadline = ocf_ms() + (uint64_t)timeout_ms, next_tx;
    struct sockaddr_in sa;

    memset(c, 0, sizeof *c);
    c->fd = -1;
    if (idlen < 1 || idlen > 64 || (psklen != 16 && psklen != 32)) return ocf_abandon(c, "bad credential length");
    fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, seed, sizeof seed) != (ssize_t)sizeof seed) {
        if (fd >= 0) close(fd);
        return ocf_abandon(c, "no entropy");
    }
    close(fd);
    br_hmac_drbg_init(&c->rng, &br_sha256_vtable, seed, sizeof seed);
    /* random first message ID and token: a reconnect from the same port must not reuse the
     * last session's, which a device may still hold as duplicates (RFC 7252 4.5) */
    br_hmac_drbg_generate(&c->rng, &c->mid, sizeof c->mid);
    br_hmac_drbg_generate(&c->rng, &c->token, sizeof c->token);

    c->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (c->fd < 0) return ocf_abandon(c, "socket failed");
    setsockopt(c->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)srcport);
    if (srcport && bind(c->fd, (struct sockaddr *)&sa, sizeof sa) < 0) return ocf_abandon(c, "bind failed (source port in use)");
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) return ocf_abandon(c, "host is not an IPv4 address");
    if (connect(c->fd, (struct sockaddr *)&sa, sizeof sa) < 0) return ocf_abandon(c, "connect failed");

    br_hmac_drbg_generate(&c->rng, crand, 32);
    flen = tsl = ocf_client_hello(c, ts, crand, cookie, 0);
    if (ocf_flight(c, txseq, ts, flen)) return ocf_abandon(c, "send failed");
    next_tx = ocf_ms() + rto;

    while (!c->up) {
        uint64_t now = ocf_ms(), until = next_tx < deadline ? next_tx : deadline;
        struct pollfd pf = {c->fd, POLLIN, 0};
        long n;
        size_t off = 0;
        if (now >= deadline) return ocf_abandon(c, st == 4 ? "no answer to our key exchange (wrong PSK or identity?)"
                                                            : "handshake timed out (wrong host or port?)");
        if (poll(&pf, 1, (int)(until > now ? until - now : 0)) <= 0) {
            if (ocf_ms() >= next_tx) {   /* resend our last flight, RFC 6347 4.2.4 backoff */
                if (ocf_flight(c, txseq, ts + fl_at, flen)) return ocf_abandon(c, "send failed");
                rto = rto < 8000 ? rto * 2 : rto;
                next_tx = ocf_ms() + rto;
            }
            continue;
        }
        n = recv(c->fd, dg, sizeof dg, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return ocf_abandon(c, "recv failed (port closed?)");
        }
        while (off + 13 <= (size_t)n) {   /* each record in the datagram */
            unsigned char *r = dg + off, *p = r + 13;
            int type = r[0], epoch = r[3] << 8 | r[4];
            size_t rl = (size_t)r[11] << 8 | r[12], hoff = 0;
            long pl = (long)rl;
            uint64_t seq = 0;
            int i;
            off += 13 + rl;
            if (off > (size_t)n) break;
            for (i = 0; i < 6; i++) seq = seq << 8 | r[5 + i];
            /* HelloVerifyRequest may carry version FEFF */
            if (!(r[1] == 0xFE && (r[2] == 0xFD || (r[2] == 0xFF && type == 22 && epoch == 0)))) continue;
            if (epoch == 1) {
                if (st < 5 || ocf_replayed(c, seq)) continue;
                pl = ocf_unprotect(c, r, p, rl);
                if (pl < 0) continue;
                ocf_accept(c, seq);
                p += 16;
            } else if (epoch != 0) {
                continue;
            }
            if (type == 21) {
                if (pl >= 2 && p[0] == 2) c->refused = st == 0;
                if (pl >= 2 && p[0] == 2) return ocf_abandon(c, p[1] == 40 || p[1] == 115 || st >= 4
                    ? "device refused the handshake (wrong PSK or identity?)" : "device sent a fatal alert");
                continue;
            }
            if (type == 20) {
                if (st == 4 && pl == 1 && p[0] == 1) st = 5;
                continue;
            }
            if (type != 22) continue;
            while (hoff + 12 <= (size_t)pl) {   /* each handshake fragment in the record */
                unsigned char *h = p + hoff, *body = h + 12;
                int mt = h[0];
                size_t ml = ocf_get24(h + 1), foff = ocf_get24(h + 6), fl = ocf_get24(h + 9);
                uint16_t ms = (uint16_t)(h[4] << 8 | h[5]);
                hoff += 12 + fl;
                if (hoff > (size_t)pl || foff + fl > ml) break;
                if (mt == 3 && foff == 0 && st <= 1) {   /* HelloVerifyRequest */
                    size_t cl = fl >= 3 ? body[2] : 0;
                    if (fl < 3 || cl > fl - 3 || (st == 1 && cl == clen && !memcmp(cookie, body + 3, cl))) continue;
                    memcpy(cookie, body + 3, cl);
                    clen = cl;
                    next_rx = (uint16_t)(ms + 1);
                    /* the transcript starts at the ClientHello with the cookie */
                    flen = tsl = ocf_client_hello(c, ts, crand, cookie, clen);
                    if (ocf_flight(c, txseq, ts, flen)) return ocf_abandon(c, "send failed");
                    rto = OCF_HS_RTO_MS;
                    next_tx = ocf_ms() + rto;
                    st = 1;
                    continue;
                }
                /* shortcut: reassembles only the next message, from in-order fragments; anything
                 * else is dropped and comes back on the next retransmit. Fine for these small
                 * flights; keep per-seq buffers if a device ever fragments out of order. */
                if (ms != next_rx) continue;
                if (foff == 0) {
                    if (ml > sizeof hm) return ocf_abandon(c, "handshake message too large");
                    htype = mt; hlen = ml; hfill = 0;
                }
                if (mt != htype || ml != hlen || foff != hfill) continue;   /* keeps every copy inside hm */
                memcpy(hm + foff, body, fl);
                hfill += fl;
                if (hfill < hlen) continue;
                next_rx++;
                htype = -1;
                if (mt != 20) {   /* the transcript holds each message in unfragmented form */
                    if (tsl + 12 + hlen > sizeof ts) return ocf_abandon(c, "transcript overflow");
                    ts[tsl] = (unsigned char)mt;
                    ocf_put24(ts + tsl + 1, hlen);
                    ts[tsl + 4] = (unsigned char)(ms >> 8); ts[tsl + 5] = (unsigned char)ms;
                    ocf_put24(ts + tsl + 6, 0);
                    ocf_put24(ts + tsl + 9, hlen);
                    memcpy(ts + tsl + 12, hm, hlen);
                }
                if (mt == 2 && st <= 1) {                       /* ServerHello */
                    size_t o;
                    if (hlen < 38 || hm[0] != 0xFE || hm[1] != 0xFD) return ocf_abandon(c, "bad ServerHello");
                    memcpy(srand, hm + 2, 32);
                    o = 35 + hm[34];
                    if (o + 3 > hlen || hm[o] != 0xC0 || hm[o + 1] != 0x37 || hm[o + 2] != 0)
                        return ocf_abandon(c, "device chose another cipher suite");
                    tsl += 12 + hlen;
                    st = 2;
                } else if (mt == 12 && st == 2) {               /* ServerKeyExchange, no signature */
                    size_t o = 2 + ((size_t)hm[0] << 8 | hm[1]);
                    if (o + 4 + 65 > hlen || hm[o] != 3 || hm[o + 1] != 0 || hm[o + 2] != 0x17 || hm[o + 3] != 65)
                        return ocf_abandon(c, "bad ServerKeyExchange");
                    memcpy(peer, hm + o + 4, 65);
                    tsl += 12 + hlen;
                    st = 3;
                } else if (mt == 14 && st == 3) {               /* ServerHelloDone: our flight */
                    br_ec_private_key sk;
                    br_ec_public_key pk;
                    unsigned char skb[BR_EC_KBUF_PRIV_MAX_SIZE], pkb[BR_EC_KBUF_PUB_MAX_SIZE],
                        cke[2 + 64 + 1 + 65], pre[2 + 32 + 2 + 32], kb[96], hash[32], verify[12];
                    br_sha256_context sh;
                    size_t k = 0;
                    tsl += 12 + hlen;
                    if (!br_ec_keygen(&c->rng.vtable, ec, &sk, skb, BR_EC_secp256r1)
                        || br_ec_compute_pub(ec, &pk, pkb, &sk) != 65
                        || !ec->mul(peer, 65, sk.x, sk.xlen, BR_EC_secp256r1))
                        return ocf_abandon(c, "ECDH failed (bad device point?)");
                    cke[k++] = (unsigned char)(idlen >> 8); cke[k++] = (unsigned char)idlen;
                    memcpy(cke + k, id, idlen); k += idlen;
                    cke[k++] = 65;
                    memcpy(cke + k, pkb, 65); k += 65;
                    /* premaster = len(Z) || Z || len(psk) || psk (ssl_tls.c:1136) */
                    pre[0] = 0; pre[1] = 32;
                    memcpy(pre + 2, peer + 1, 32);
                    pre[34] = 0; pre[35] = (unsigned char)psklen;
                    memcpy(pre + 36, psk, psklen);
                    ocf_prf(master, 48, pre, 36 + psklen, "master secret", crand, srand);
                    ocf_prf(kb, 96, master, 48, "key expansion", srand, crand);
                    memcpy(c->cmac, kb, 32);
                    memcpy(c->smac, kb + 32, 32);
                    br_aes_ct_cbcenc_init(&c->enc, kb + 64, 16);
                    br_aes_ct_cbcdec_init(&c->dec, kb + 80, 16);
                    fl_at = tsl;
                    tsl += ocf_hs_msg(c, ts + tsl, 16, cke, k);
                    br_sha256_init(&sh);
                    br_sha256_update(&sh, ts, tsl);
                    br_sha256_out(&sh, hash);
                    ocf_prf(verify, 12, master, 48, "client finished", hash, NULL);
                    tsl += ocf_hs_msg(c, ts + tsl, 20, verify, 12);
                    flen = tsl - fl_at;
                    memset(skb, 0, sizeof skb); memset(pre, 0, sizeof pre); memset(kb, 0, sizeof kb);
                    if (ocf_flight(c, txseq, ts + fl_at, flen)) return ocf_abandon(c, "send failed");
                    rto = OCF_HS_RTO_MS;
                    next_tx = ocf_ms() + rto;
                    st = 4;
                } else if (mt == 20 && st == 5) {               /* server Finished, at epoch 1 */
                    unsigned char hash[32], expect[12];
                    br_sha256_context sh;
                    br_sha256_init(&sh);
                    br_sha256_update(&sh, ts, tsl);
                    br_sha256_out(&sh, hash);
                    ocf_prf(expect, 12, master, 48, "server finished", hash, NULL);
                    if (hlen != 12 || !ocf_eq(expect, hm, 12)) return ocf_abandon(c, "server Finished did not verify");
                    c->up = 1;
                }
            }
        }
    }
    memset(master, 0, sizeof master);
    return 0;
}

/* Sends close_notify and closes the socket: a peer left open stays in the device's table */
PLG_FN void ocf_close(ocf_t *c) {
    unsigned char r[128], a[2] = {1, 0};
    if (c->fd >= 0 && c->up) {
        size_t n = ocf_record(c, r, 21, a, 2);
        (void)send(c->fd, r, n, 0);
    }
    ocf_drop(c, "closed");
}

PLG_FN int ocf_send(ocf_t *c, const unsigned char *p, size_t n) {
    unsigned char d[OCF_DGRAM];
    size_t l;
    if (!c->up || n > 1200) return -1;
    l = ocf_record(c, d, 23, p, n);
    if (send(c->fd, d, l, 0) != (ssize_t)l) { ocf_drop(c, "send failed"); return -1; }
    return 0;
}

/* Waits up to wait_ms for one datagram; copies its first application record to out. Returns
 * its length, 0 for nothing useful, -1 when the session ended (c->up is then 0).
 * shortcut: one application record per datagram, which is how the device sends CoAP. */
PLG_FN long ocf_recv(ocf_t *c, unsigned char *out, size_t cap, int wait_ms) {
    unsigned char dg[OCF_DGRAM];
    struct pollfd pf = {c->fd, POLLIN, 0};
    long n, got = 0;
    size_t off = 0;
    if (!c->up) return -1;
    if (poll(&pf, 1, wait_ms) <= 0) return 0;
    n = recv(c->fd, dg, sizeof dg, 0);
    if (n < 0) { ocf_drop(c, "recv failed"); return -1; }
    while (off + 13 <= (size_t)n) {
        unsigned char *r = dg + off;
        size_t rl = (size_t)r[11] << 8 | r[12];
        uint64_t seq = 0;
        long pl;
        int i;
        off += 13 + rl;
        if (off > (size_t)n) break;
        if (r[1] != 0xFE || r[2] != 0xFD || r[3] != 0 || r[4] != 1) continue;
        for (i = 0; i < 6; i++) seq = seq << 8 | r[5 + i];
        if (ocf_replayed(c, seq) || (pl = ocf_unprotect(c, r, r + 13, rl)) < 0) continue;
        ocf_accept(c, seq);
        if (r[0] == 21 && pl >= 2 && (r[30] == 0 || r[29] == 2)) {   /* close_notify or fatal */
            ocf_drop(c, r[30] == 0 ? "device closed the session" : "device sent a fatal alert");
            return -1;
        }
        if (r[0] == 23 && !got && (size_t)pl <= cap) {
            memcpy(out, r + 29, (size_t)pl);
            got = pl;
        }
    }
    return got;
}

/* --- CoAP (RFC 7252) --- */

PLG_FN size_t ocf_coap_opt(unsigned char *m, size_t n, int *last, int num, const void *v, size_t len) {
    int d = num - *last;
    size_t i = n++;
    int dn = d < 13 ? d : d < 269 ? 13 : 14, ln = len < 13 ? (int)len : len < 269 ? 13 : 14;
    *last = num;
    m[i] = (unsigned char)(dn << 4 | ln);
    if (dn == 13) m[n++] = (unsigned char)(d - 13);
    else if (dn == 14) { m[n++] = (unsigned char)((d - 269) >> 8); m[n++] = (unsigned char)(d - 269); }
    if (ln == 13) m[n++] = (unsigned char)(len - 13);
    else if (ln == 14) { m[n++] = (unsigned char)((len - 269) >> 8); m[n++] = (unsigned char)(len - 269); }
    memcpy(m + n, v, len);
    return n + len;
}

/* A confirmable GET (body NULL) or POST of CBOR to path ("/a/b") into m (600 bytes), with the
 * session's next message ID and token. Returns its length, 0 when path or body is too long. */
PLG_FN size_t ocf_coap_build(ocf_t *c, unsigned char *m, const char *path,
                             const unsigned char *body, size_t blen) {
    unsigned char cf = 60;
    size_t n = 0;
    int last = 0;
    const char *s = path;
    uint16_t mid = ++c->mid;
    uint32_t tok = ++c->token;

    if (strlen(path) > 200 || blen > 256) return 0;
    m[n++] = 0x44;   /* ver 1, CON, token length 4 */
    m[n++] = body ? 0x02 : 0x01;
    m[n++] = (unsigned char)(mid >> 8); m[n++] = (unsigned char)mid;
    memcpy(m + n, &tok, 4); n += 4;
    while (*s) {
        const char *e;
        if (*s == '/') { s++; continue; }
        e = strchr(s, '/');
        if (!e) e = s + strlen(s);
        n = ocf_coap_opt(m, n, &last, 11, s, (size_t)(e - s));   /* Uri-Path */
        s = e;
    }
    if (body) n = ocf_coap_opt(m, n, &last, 12, &cf, 1);         /* Content-Format: CBOR */
    n = ocf_coap_opt(m, n, &last, 17, &cf, 1);                   /* Accept: CBOR */
    if (body) { m[n++] = 0xFF; memcpy(m + n, body, blen); n += blen; }
    return n;
}

/* Sends ocf_coap_build's request and waits for its answer, retransmitting it with the same
 * message ID after rto_ms (then twice that, and so on). Copies the response payload to out
 * (*outlen) and returns the response code (0x44 = 2.04, 0x45 = 2.05), or -1 with c->err set. */
PLG_FN int ocf_request(ocf_t *c, const char *path, const unsigned char *body, size_t blen,
                       unsigned char *out, size_t cap, size_t *outlen, int timeout_ms, int rto_ms) {
    unsigned char m[600], d[OCF_DGRAM];
    size_t n = ocf_coap_build(c, m, path, body, blen);
    int acked = 0;
    unsigned tries = 0;
    uint16_t mid = c->mid;
    uint32_t tok = c->token;
    uint64_t deadline = ocf_ms() + (uint64_t)timeout_ms, next_tx;

    if (!n) { c->err = "path or body too long"; return -1; }
    if (ocf_send(c, m, n)) return -1;
    next_tx = ocf_ms() + (uint64_t)rto_ms;

    for (;;) {
        uint64_t now = ocf_ms(), until = next_tx < deadline ? next_tx : deadline;
        long r;
        size_t i;
        int type, tkl;
        uint16_t rmid;
        if (now >= deadline) { c->err = "request timed out"; return -1; }
        if (now >= next_tx) {   /* CON retransmit, RFC 7252 4.2 */
            if (!acked && ocf_send(c, m, n)) return -1;
            next_tx = now + ((uint64_t)rto_ms << ++tries);
            continue;
        }
        r = ocf_recv(c, d, sizeof d, (int)(until - now));
        if (r < 0) return -1;
        if (r < 4 || d[0] >> 6 != 1) continue;
        type = d[0] >> 4 & 3;
        tkl = d[0] & 15;
        rmid = (uint16_t)(d[2] << 8 | d[3]);
        if (type == 2 && rmid == mid && d[1] == 0) { acked = 1; continue; }   /* separate response follows */
        if (type == 0) {   /* a CON from the device gets an empty ACK */
            unsigned char ack[4] = {0x60, 0, d[2], d[3]};
            if (ocf_send(c, ack, 4)) return -1;
        }
        if (tkl != 4 || (size_t)r < 8 || memcmp(d + 4, &tok, 4) || type > 2 || d[1] == 0) continue;
        i = 8;
        while (i < (size_t)r && d[i] != 0xFF) {   /* skip options */
            int dn = d[i] >> 4;
            size_t ln = d[i] & 15;
            i++;
            if (dn == 13) i += 1; else if (dn == 14) i += 2; else if (dn == 15) break;
            if (ln == 13) { if (i >= (size_t)r) break; ln = d[i++] + 13u; }
            else if (ln == 14) { if (i + 1 >= (size_t)r) break; ln = ((size_t)d[i] << 8 | d[i + 1]) + 269; i += 2; }
            else if (ln == 15) break;
            i += ln;
        }
        *outlen = 0;
        if (i < (size_t)r && d[i] == 0xFF && (size_t)r - i - 1 <= cap) {
            *outlen = (size_t)r - i - 1;
            memcpy(out, d + i + 1, *outlen);
        }
        return d[1];
    }
}

/* --- CBOR, just what the soundbar resources need --- */

#define OCF_CBOR_INDEF UINT64_MAX   /* *v of an indefinite-length array or map (the soundbar's maps) */

/* Reads one item head; returns its major type and *v (value or length), or -1.
 * shortcut: indefinite-length strings are refused; the device sends none. */
PLG_FN int ocf_cbor_head(const unsigned char **p, const unsigned char *end, uint64_t *v) {
    int ib, ai, k;
    if (*p >= end) return -1;
    ib = *(*p)++;
    ai = ib & 31;
    if (ai < 24) {
        *v = (uint64_t)ai;
    } else if (ai <= 27) {
        k = 1 << (ai - 24);
        if (end - *p < k) return -1;
        *v = 0;
        while (k--) *v = *v << 8 | *(*p)++;
    } else if (ai == 31 && (ib >> 5 == 4 || ib >> 5 == 5)) {
        *v = OCF_CBOR_INDEF;
    } else {
        return -1;
    }
    return ib >> 5;
}

PLG_FN int ocf_cbor_skip(const unsigned char **p, const unsigned char *end, int depth) {
    uint64_t v, k;
    int mt = ocf_cbor_head(p, end, &v);
    if (mt < 0 || depth > 8) return -1;
    if (mt == 2 || mt == 3) {
        if ((uint64_t)(end - *p) < v) return -1;
        *p += v;
    } else if ((mt == 4 || mt == 5) && v == OCF_CBOR_INDEF) {
        while (*p < end && **p != 0xFF)
            if (ocf_cbor_skip(p, end, depth + 1) || (mt == 5 && ocf_cbor_skip(p, end, depth + 1))) return -1;
        if (*p >= end) return -1;
        (*p)++;
    } else if (mt == 4 || mt == 5) {
        for (k = mt == 5 ? v * 2 : v; k; k--)
            if (ocf_cbor_skip(p, end, depth + 1)) return -1;
    } else if (mt == 6) {
        return ocf_cbor_skip(p, end, depth + 1);
    }
    return 0;
}

/* The value of text key in a top-level map, or NULL; never the end of b, so a reader of the
 * value's first byte stays inside it */
PLG_FN const unsigned char *ocf_cbor_get(const unsigned char *b, size_t n, const char *key) {
    const unsigned char *p = b, *end = b + n, *k;
    uint64_t cnt, l;
    size_t kl = strlen(key);
    if (ocf_cbor_head(&p, end, &cnt) != 5) return NULL;
    while (cnt == OCF_CBOR_INDEF ? p < end && *p != 0xFF : cnt-- > 0) {
        k = p;
        if (ocf_cbor_head(&p, end, &l) == 3 && l == kl && (uint64_t)(end - p) > l && !memcmp(p, key, kl))
            return p + kl;
        p = k;
        if (ocf_cbor_skip(&p, end, 0) || ocf_cbor_skip(&p, end, 0)) return NULL;
    }
    return NULL;
}

/* 1/0 for a CBOR true/false, else -1 */
PLG_FN int ocf_cbor_bool(const unsigned char *v) {
    return !v ? -1 : *v == 0xF5 ? 1 : *v == 0xF4 ? 0 : -1;
}

/* An unsigned integer value, else -1 */
PLG_FN long ocf_cbor_uint(const unsigned char *v, const unsigned char *end) {
    uint64_t x;
    if (!v || ocf_cbor_head(&v, end, &x) != 0 || x > 0x7FFFFFFF) return -1;
    return (long)x;
}

PLG_FN size_t ocf_cbor_put(unsigned char *o, int mt, unsigned v) {   /* v < 65536 */
    if (v < 24) { o[0] = (unsigned char)(mt << 5 | v); return 1; }
    if (v < 256) { o[0] = (unsigned char)(mt << 5 | 24); o[1] = (unsigned char)v; return 2; }
    o[0] = (unsigned char)(mt << 5 | 25); o[1] = (unsigned char)(v >> 8); o[2] = (unsigned char)v;
    return 3;
}

PLG_FN size_t ocf_cbor_text(unsigned char *o, const char *s) {
    size_t l = strlen(s), n = ocf_cbor_put(o, 3, (unsigned)l);
    memcpy(o + n, s, l);
    return n + l;
}

/* {key: true/false} */
PLG_FN size_t ocf_cbor_map_bool(unsigned char *o, const char *key, int v) {
    size_t n = 1;
    o[0] = 0xA1;
    n += ocf_cbor_text(o + n, key);
    o[n++] = v ? 0xF5 : 0xF4;
    return n;
}

/* {key: unsigned} */
PLG_FN size_t ocf_cbor_map_uint(unsigned char *o, const char *key, unsigned v) {
    size_t n = 1;
    o[0] = 0xA1;
    n += ocf_cbor_text(o + n, key);
    return n + ocf_cbor_put(o + n, 0, v);
}

/* {key: "text"} */
PLG_FN size_t ocf_cbor_map_text(unsigned char *o, const char *key, const char *v) {
    size_t n = 1;
    o[0] = 0xA1;
    n += ocf_cbor_text(o + n, key);
    return n + ocf_cbor_text(o + n, v);
}

#endif
