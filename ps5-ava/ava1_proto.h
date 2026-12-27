/* AVA1 wire codec, CRC32C frame framing, Noise_XX_25519_ChaChaPoly_BLAKE2b,
 * CPace PAKE, and ps5upload management RPC constants.
 *
 * Follows phantomptr/ava1 spec/SPEC.md (v1) and phantomptr/ps5upload
 * protocol/ps5upload-ava1/app.toml. All wire integers are little-endian
 * regardless of host endianness (safe on big-endian MIPS32). */
#ifndef AVA1_PROTO_H
#define AVA1_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "third_party/monocypher/monocypher.h"

#define AVA1_PROTOCOL_VERSION 1u
#define AVA1_DEFAULT_PORT     9120

#define AVA1_HEADER_LEN       16u
#define AVA1_TAG_LEN          16u
#define AVA1_MAX_BODY         (16u * 1024u * 1024u)
#define AVA1_CTRL_MAX         (256u * 1024u + 1024u)
#define AVA1_RPC_REQ_MAX      (56u * 1024u)
#define AVA1_RPC_TEXT_MAX     262128u
#define AVA1_NONCE_CEILING    0xFFFFFFFFFFFFFFFEULL

#define AVA1_FLAG_SEALED      0x01u
#define AVA1_FLAG_IGNORABLE   0x02u

/* Core frame types (ava1.toml) */
#define AVA1_TYPE_HS1              0x01u
#define AVA1_TYPE_HS2              0x02u
#define AVA1_TYPE_HS3              0x03u
#define AVA1_TYPE_WELCOME          0x04u
#define AVA1_TYPE_PAIR_CONFIRM     0x05u
#define AVA1_TYPE_PAIR_RESULT      0x06u
#define AVA1_TYPE_JOIN             0x07u
#define AVA1_TYPE_JOIN_ACK         0x08u
#define AVA1_TYPE_PING             0x09u
#define AVA1_TYPE_PONG             0x0Au
#define AVA1_TYPE_ERROR            0x0Bu
#define AVA1_TYPE_BYE              0x0Cu
#define AVA1_TYPE_PAIR_PAKE_CLIENT 0x0Du
#define AVA1_TYPE_PAIR_PAKE_SERVER 0x0Eu
#define AVA1_TYPE_RPC_REQUEST      0x60u
#define AVA1_TYPE_RPC_RESPONSE     0x61u

/* Status / Error codes */
#define AVA1_STATUS_OK                0u
#define AVA1_ERR_NOT_PAIRED           1u
#define AVA1_ERR_PAIRING_CLOSED       2u
#define AVA1_ERR_UNSUPPORTED_VERSION  3u
#define AVA1_ERR_PROTOCOL             4u
#define AVA1_ERR_BAD_JOIN             5u
#define AVA1_ERR_UNKNOWN_METHOD       6u
#define AVA1_ERR_INTERNAL             7u
#define AVA1_ERR_BUSY                 8u

/* ServerInfo.caps bits */
#define AVA1_CAP_DATA_PLANE   1ULL
#define AVA1_CAP_MGMT         2ULL
#define AVA1_CAP_SHARED_JOBS  4ULL
#define AVA1_CAP_READBACK     8ULL
#define AVA1_CAP_JOB_RECOVERY 16ULL

/* Core & ps5upload management RPC method IDs (ava1.toml + app.toml) */
#define AVA1_METHOD_NODE_INFO          1u
#define AVA1_METHOD_PAIRING_OPEN       2u
#define AVA1_METHOD_NODE_STATUS        4u
#define AVA1_METHOD_NODE_SHUTDOWN      5u
#define AVA1_METHOD_APP_LAUNCH         50u
#define AVA1_METHOD_APP_LIST           51u
#define AVA1_METHOD_APP_LAUNCH_BROWSER 52u
#define AVA1_METHOD_APP_LIFECYCLE      53u
#define AVA1_METHOD_APP_DB_QUERY       56u
#define AVA1_METHOD_PROC_FOCUS         57u
#define AVA1_METHOD_PROC_KILL          60u
#define AVA1_METHOD_POWER_CONTROL      80u
#define AVA1_METHOD_TOAST_SEND         125u

/* Codec error codes */
#define AVA1_E_SHORT    (-1)
#define AVA1_E_TRAILING (-2)
#define AVA1_E_UTF8     (-3)
#define AVA1_E_DUP_EXT  (-4)
#define AVA1_E_SPACE    (-5)
#define AVA1_E_MAGIC    (-6)
#define AVA1_E_CRC      (-7)
#define AVA1_E_TOOLONG  (-8)
#define AVA1_E_IO       (-9)
#define AVA1_E_TAG      (-10)
#define AVA1_E_PROTO    (-11)
#define AVA1_E_TIMEOUT  (-13)

/* -------------------------------------------------------------------------
 * Little-endian wire encoder / decoder (ava1_wire)
 * ------------------------------------------------------------------------- */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    int err;
} ava1_w_t;

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    int err;
} ava1_r_t;

static inline void ava1_w_init(ava1_w_t *w, uint8_t *buf, size_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->err = 0;
}

static inline void ava1_w_put(ava1_w_t *w, const void *p, size_t n) {
    if (w->err || n == 0) return;
    if (n > w->cap - w->len) {
        w->err = AVA1_E_SPACE;
        return;
    }
    memcpy(w->buf + w->len, p, n);
    w->len += n;
}

static inline void ava1_w_u8(ava1_w_t *w, uint8_t v) { ava1_w_put(w, &v, 1); }

static inline void ava1_w_u16(ava1_w_t *w, uint16_t v) {
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    ava1_w_put(w, b, 2);
}

static inline void ava1_w_u32(ava1_w_t *w, uint32_t v) {
    uint8_t b[4] = {
        (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)
    };
    ava1_w_put(w, b, 4);
}

static inline void ava1_w_u64(ava1_w_t *w, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (8 * i));
    ava1_w_put(w, b, 8);
}

static inline void ava1_w_fixed(ava1_w_t *w, const uint8_t *p, size_t n) { ava1_w_put(w, p, n); }

static inline void ava1_w_bytes(ava1_w_t *w, const uint8_t *p, uint32_t n) {
    ava1_w_u32(w, n);
    ava1_w_put(w, p, n);
}

static inline void ava1_w_str(ava1_w_t *w, const uint8_t *p, uint16_t n) {
    ava1_w_u16(w, n);
    ava1_w_put(w, p, n);
}

static inline size_t ava1_w_ext_begin(ava1_w_t *w, uint16_t tag) {
    ava1_w_u16(w, tag);
    size_t at = w->len;
    ava1_w_u32(w, 0);
    return at;
}

static inline void ava1_w_ext_end(ava1_w_t *w, size_t at) {
    if (w->err) return;
    uint32_t n = (uint32_t)(w->len - at - 4);
    for (int i = 0; i < 4; i++) w->buf[at + (size_t)i] = (uint8_t)(n >> (8 * i));
}

static inline int ava1_utf8_valid(const uint8_t *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        uint8_t lo = 0x80, hi = 0xBF;
        if (c < 0x80) {
            i++;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n || (s[i + 1] & 0xC0) != 0x80) return 0;
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (c == 0xE0) lo = 0xA0;
            if (c == 0xED) hi = 0x9F;
            if (i + 2 >= n || s[i + 1] < lo || s[i + 1] > hi || (s[i + 2] & 0xC0) != 0x80) return 0;
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (c == 0xF0) lo = 0x90;
            if (c == 0xF4) hi = 0x8F;
            if (i + 3 >= n || s[i + 1] < lo || s[i + 1] > hi ||
                (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80)
                return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static inline void ava1_r_init(ava1_r_t *r, const uint8_t *buf, size_t len) {
    static const uint8_t empty[1] = { 0 };
    r->buf = buf ? buf : empty;
    r->len = buf ? len : 0;
    r->pos = 0;
    r->err = 0;
}

static inline const uint8_t *ava1_r_take(ava1_r_t *r, size_t n) {
    if (r->err) return NULL;
    if (n > r->len - r->pos) {
        r->err = AVA1_E_SHORT;
        return NULL;
    }
    const uint8_t *p = r->buf + r->pos;
    r->pos += n;
    return p;
}

static inline uint8_t ava1_r_u8(ava1_r_t *r) {
    const uint8_t *p = ava1_r_take(r, 1);
    return p ? p[0] : 0;
}

static inline uint16_t ava1_r_u16(ava1_r_t *r) {
    const uint8_t *p = ava1_r_take(r, 2);
    return p ? (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)) : 0;
}

static inline uint32_t ava1_r_u32(ava1_r_t *r) {
    const uint8_t *p = ava1_r_take(r, 4);
    return p ? ((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)) : 0;
}

static inline uint64_t ava1_r_u64(ava1_r_t *r) {
    const uint8_t *p = ava1_r_take(r, 8);
    if (!p) return 0;
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static inline void ava1_r_fixed(ava1_r_t *r, uint8_t *out, size_t n) {
    const uint8_t *p = ava1_r_take(r, n);
    if (p) memcpy(out, p, n);
}

static inline const uint8_t *ava1_r_bytes(ava1_r_t *r, uint32_t *n) {
    *n = ava1_r_u32(r);
    return ava1_r_take(r, *n);
}

static inline const uint8_t *ava1_r_str(ava1_r_t *r, uint16_t *n) {
    *n = ava1_r_u16(r);
    const uint8_t *p = ava1_r_take(r, *n);
    if (p && !ava1_utf8_valid(p, *n)) {
        r->err = AVA1_E_UTF8;
        return NULL;
    }
    return p;
}

static inline int ava1_r_finish(const ava1_r_t *r) {
    if (r->err) return r->err;
    return r->pos == r->len ? 0 : AVA1_E_TRAILING;
}

/* -------------------------------------------------------------------------
 * CRC32C (Castagnoli) & 16-byte A1 frame header
 * ------------------------------------------------------------------------- */
typedef struct {
    uint8_t type;
    uint8_t flags;
    uint32_t channel;
    uint32_t body_len;
} ava1_header_t;

static uint32_t ava1_crc32c(const uint8_t *p, size_t n) {
    static uint32_t tbl[256];
    static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1u) ? (c >> 1) ^ 0x82F63B78u : (c >> 1);
            tbl[i] = c;
        }
        init = 1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    while (n--) crc = (crc >> 8) ^ tbl[(crc ^ *p++) & 0xFFu];
    return crc ^ 0xFFFFFFFFu;
}

static inline void ava1_header_encode(const ava1_header_t *h, uint8_t out[AVA1_HEADER_LEN]) {
    uint32_t crc;
    out[0] = 'A';
    out[1] = '1';
    out[2] = h->type;
    out[3] = h->flags;
    out[4] = (uint8_t)h->channel;
    out[5] = (uint8_t)(h->channel >> 8);
    out[6] = (uint8_t)(h->channel >> 16);
    out[7] = (uint8_t)(h->channel >> 24);
    out[8] = (uint8_t)h->body_len;
    out[9] = (uint8_t)(h->body_len >> 8);
    out[10] = (uint8_t)(h->body_len >> 16);
    out[11] = (uint8_t)(h->body_len >> 24);
    crc = ava1_crc32c(out, 12);
    out[12] = (uint8_t)crc;
    out[13] = (uint8_t)(crc >> 8);
    out[14] = (uint8_t)(crc >> 16);
    out[15] = (uint8_t)(crc >> 24);
}

static inline int ava1_header_decode(const uint8_t in[AVA1_HEADER_LEN], ava1_header_t *h) {
    if (in[0] != 'A' || in[1] != '1') return AVA1_E_MAGIC;
    uint32_t want = (uint32_t)in[12] | ((uint32_t)in[13] << 8) |
                    ((uint32_t)in[14] << 16) | ((uint32_t)in[15] << 24);
    if (want != ava1_crc32c(in, 12)) return AVA1_E_CRC;
    h->type = in[2];
    h->flags = in[3];
    h->channel = (uint32_t)in[4] | ((uint32_t)in[5] << 8) |
                 ((uint32_t)in[6] << 16) | ((uint32_t)in[7] << 24);
    h->body_len = (uint32_t)in[8] | ((uint32_t)in[9] << 8) |
                  ((uint32_t)in[10] << 16) | ((uint32_t)in[11] << 24);
    if (h->body_len > AVA1_MAX_BODY) return AVA1_E_TOOLONG;
    return 0;
}

/* -------------------------------------------------------------------------
 * Keys, AEAD, Noise_XX_25519_ChaChaPoly_BLAKE2b, and CPace PAKE
 * ------------------------------------------------------------------------- */
typedef struct {
    uint8_t secret[32];
    uint8_t pub[32];
} ava1_identity_t;

static inline void ava1_identity_from_secret(ava1_identity_t *id, const uint8_t secret[32]) {
    memcpy(id->secret, secret, 32);
    crypto_x25519_public_key(id->pub, id->secret);
}

static inline int ava1_all_zero32(const uint8_t v[32]) {
    uint8_t acc = 0;
    for (int i = 0; i < 32; i++) acc |= v[i];
    return acc == 0;
}

static inline int ava1_ct_eq32(const uint8_t a[32], const uint8_t b[32]) {
    return crypto_verify32(a, b) == 0;
}

static inline int ava1_dh(const ava1_identity_t *id, const uint8_t peer[32], uint8_t out[32]) {
    crypto_x25519(out, id->secret, peer);
    return ava1_all_zero32(out) ? -1 : 0;
}

static inline void ava1_nonce12(uint64_t n, uint8_t out[12]) {
    memset(out, 0, 4);
    for (int i = 0; i < 8; i++) out[4 + i] = (uint8_t)(n >> (8 * i));
}

static inline void ava1_seal(const uint8_t key[32], uint64_t n, const uint8_t *ad, size_t ad_len,
                             uint8_t *buf, size_t len, uint8_t mac[16]) {
    uint8_t nn[12];
    uint8_t dummy = 0;
    crypto_aead_ctx ctx;
    ava1_nonce12(n, nn);
    crypto_aead_init_ietf(&ctx, key, nn);
    crypto_aead_write(&ctx, buf ? buf : &dummy, mac, ad, ad_len, buf ? buf : &dummy, len);
    crypto_wipe(&ctx, sizeof ctx);
    crypto_wipe(nn, sizeof nn);
}

static inline int ava1_open(const uint8_t key[32], uint64_t n, const uint8_t *ad, size_t ad_len,
                            uint8_t *buf, size_t len, const uint8_t mac[16]) {
    uint8_t nn[12];
    uint8_t dummy = 0;
    crypto_aead_ctx ctx;
    ava1_nonce12(n, nn);
    crypto_aead_init_ietf(&ctx, key, nn);
    int mismatch = crypto_aead_read(&ctx, buf ? buf : &dummy, mac, ad, ad_len, buf ? buf : &dummy, len);
    crypto_wipe(&ctx, sizeof ctx);
    crypto_wipe(nn, sizeof nn);
    return mismatch == 0 ? 0 : AVA1_E_TAG;
}

static inline void ava1_lane_key(const uint8_t dir[32], uint16_t lane,
                                 const uint8_t client_nonce[16], const uint8_t server_nonce[16],
                                 uint8_t out[32]) {
    static const char label[] = "AVA1 lane";
    uint8_t l[2] = { (uint8_t)lane, (uint8_t)(lane >> 8) };
    crypto_blake2b_ctx c;
    crypto_blake2b_keyed_init(&c, 32, dir, 32);
    crypto_blake2b_update(&c, (const uint8_t *)label, sizeof label - 1);
    crypto_blake2b_update(&c, l, 2);
    crypto_blake2b_update(&c, client_nonce, 16);
    crypto_blake2b_update(&c, server_nonce, 16);
    crypto_blake2b_final(&c, out);
}

static inline void ava1_control_key(const uint8_t dir[32], uint8_t out[32]) {
    static const uint8_t zero16[16] = { 0 };
    ava1_lane_key(dir, 0, zero16, zero16, out);
}

static inline void ava1_pair_commit(const uint8_t nonce_s[16], uint8_t out[32]) {
    crypto_blake2b(out, 32, nonce_s, 16);
}

static inline void ava1_cpace_generator(const uint8_t h[64], uint32_t code, uint8_t g[32]) {
    static const char label[] = "AVA1 CPace";
    uint8_t d[32], digits[6];
    for (int i = 5; i >= 0; i--) {
        digits[i] = (uint8_t)('0' + code % 10u);
        code /= 10u;
    }
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 32);
    crypto_blake2b_update(&c, (const uint8_t *)label, sizeof label - 1);
    crypto_blake2b_update(&c, h, 64);
    crypto_blake2b_update(&c, digits, 6);
    crypto_blake2b_final(&c, d);
    crypto_elligator_map(g, d);
    crypto_wipe(d, sizeof d);
}

static inline int ava1_cpace_public(const uint8_t x[32], const uint8_t g[32], uint8_t y[32]) {
    crypto_x25519(y, x, g);
    return ava1_all_zero32(y) ? -1 : 0;
}

static inline int ava1_cpace_key(const uint8_t h[64], const uint8_t x[32], const uint8_t y_peer[32],
                                 const uint8_t y_client[32], const uint8_t y_server[32],
                                 uint8_t k[32]) {
    static const char label[] = "AVA1 CPace K";
    uint8_t shared[32];
    crypto_x25519(shared, x, y_peer);
    if (ava1_all_zero32(shared)) {
        crypto_wipe(shared, sizeof shared);
        return -1;
    }
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 32);
    crypto_blake2b_update(&c, (const uint8_t *)label, sizeof label - 1);
    crypto_blake2b_update(&c, h, 64);
    crypto_blake2b_update(&c, shared, 32);
    crypto_blake2b_update(&c, y_client, 32);
    crypto_blake2b_update(&c, y_server, 32);
    crypto_blake2b_final(&c, k);
    crypto_wipe(shared, sizeof shared);
    return 0;
}

static inline void ava1_cpace_mac(const uint8_t k[32], int server, const uint8_t h[64], uint8_t out[32]) {
    crypto_blake2b_ctx c;
    crypto_blake2b_keyed_init(&c, 32, k, 32);
    crypto_blake2b_update(&c, (const uint8_t *)(server ? "server" : "client"), 6);
    crypto_blake2b_update(&c, h, 64);
    crypto_blake2b_final(&c, out);
}

/* Noise_XX_25519_ChaChaPoly_BLAKE2b state machine */
#define AVA1_NOISE_HASHLEN 64u

typedef struct {
    uint8_t ck[64];
    uint8_t h[64];
    uint8_t k[32];
    int has_k;
    uint64_t n;
    ava1_identity_t s;
    ava1_identity_t e;
    uint8_t rs[32];
    uint8_t re[32];
    int initiator;
    int step;
    int failed;
} ava1_noise_t;

static inline void ava1_noise_hash2(const uint8_t *a, size_t an, const uint8_t *b, size_t bn,
                                    uint8_t out[AVA1_NOISE_HASHLEN]) {
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, AVA1_NOISE_HASHLEN);
    crypto_blake2b_update(&c, a, an);
    crypto_blake2b_update(&c, b, bn);
    crypto_blake2b_final(&c, out);
}

static inline void ava1_noise_hmac(const uint8_t key[AVA1_NOISE_HASHLEN], const uint8_t *a, size_t an,
                                   const uint8_t *b, size_t bn, uint8_t out[AVA1_NOISE_HASHLEN]) {
    uint8_t ipad[128], opad[128], inner[AVA1_NOISE_HASHLEN];
    crypto_blake2b_ctx c;
    memset(ipad, 0x36, sizeof ipad);
    memset(opad, 0x5c, sizeof opad);
    for (size_t i = 0; i < AVA1_NOISE_HASHLEN; i++) {
        ipad[i] ^= key[i];
        opad[i] ^= key[i];
    }
    crypto_blake2b_init(&c, AVA1_NOISE_HASHLEN);
    crypto_blake2b_update(&c, ipad, sizeof ipad);
    if (an) crypto_blake2b_update(&c, a, an);
    if (bn) crypto_blake2b_update(&c, b, bn);
    crypto_blake2b_final(&c, inner);
    ava1_noise_hash2(opad, sizeof opad, inner, sizeof inner, out);
    crypto_wipe(ipad, sizeof ipad);
    crypto_wipe(opad, sizeof opad);
    crypto_wipe(inner, sizeof inner);
}

static inline void ava1_noise_hkdf2(const uint8_t ck[AVA1_NOISE_HASHLEN], const uint8_t *ikm, size_t n,
                                    uint8_t o1[AVA1_NOISE_HASHLEN], uint8_t o2[AVA1_NOISE_HASHLEN]) {
    static const uint8_t one = 1, two = 2;
    uint8_t tk[AVA1_NOISE_HASHLEN];
    ava1_noise_hmac(ck, ikm, n, NULL, 0, tk);
    ava1_noise_hmac(tk, &one, 1, NULL, 0, o1);
    ava1_noise_hmac(tk, o1, AVA1_NOISE_HASHLEN, &two, 1, o2);
    crypto_wipe(tk, sizeof tk);
}

static inline void ava1_noise_mix_hash(ava1_noise_t *ns, const uint8_t *d, size_t n) {
    uint8_t h[AVA1_NOISE_HASHLEN];
    ava1_noise_hash2(ns->h, AVA1_NOISE_HASHLEN, d, n, h);
    memcpy(ns->h, h, AVA1_NOISE_HASHLEN);
    crypto_wipe(h, sizeof h);
}

static inline void ava1_noise_mix_key(ava1_noise_t *ns, const uint8_t ikm[32]) {
    uint8_t ck[AVA1_NOISE_HASHLEN], tk[AVA1_NOISE_HASHLEN];
    ava1_noise_hkdf2(ns->ck, ikm, 32, ck, tk);
    memcpy(ns->ck, ck, AVA1_NOISE_HASHLEN);
    memcpy(ns->k, tk, 32);
    ns->has_k = 1;
    ns->n = 0;
    crypto_wipe(ck, sizeof ck);
    crypto_wipe(tk, sizeof tk);
}

static inline int ava1_noise_enc_hash(ava1_noise_t *ns, const uint8_t *p, size_t n, uint8_t *out,
                                      size_t cap, size_t *at) {
    size_t need = n + (ns->has_k ? 16u : 0u);
    if (need > cap - *at) return AVA1_E_SPACE;
    if (n) memmove(out + *at, p, n);
    if (ns->has_k) ava1_seal(ns->k, ns->n++, ns->h, AVA1_NOISE_HASHLEN, out + *at, n, out + *at + n);
    ava1_noise_mix_hash(ns, out + *at, need);
    *at += need;
    return 0;
}

static inline int ava1_noise_dec_hash(ava1_noise_t *ns, const uint8_t *msg, size_t len, size_t *at,
                                      size_t n, uint8_t *out) {
    size_t need = n + (ns->has_k ? 16u : 0u);
    uint8_t h_before[AVA1_NOISE_HASHLEN];
    if (need > len - *at) return AVA1_E_SHORT;
    memcpy(h_before, ns->h, AVA1_NOISE_HASHLEN);
    ava1_noise_mix_hash(ns, msg + *at, need);
    if (n) memmove(out, msg + *at, n);
    if (ns->has_k && ava1_open(ns->k, ns->n++, h_before, AVA1_NOISE_HASHLEN, out, n, msg + *at + n) != 0) {
        if (n) crypto_wipe(out, n);
        return AVA1_E_TAG;
    }
    *at += need;
    return 0;
}

static inline int ava1_noise_dh_mix(ava1_noise_t *ns, const ava1_identity_t *mine, const uint8_t theirs[32]) {
    uint8_t d[32];
    int rc = ava1_dh(mine, theirs, d);
    if (rc == 0) ava1_noise_mix_key(ns, d);
    crypto_wipe(d, sizeof d);
    return rc == 0 ? 0 : AVA1_E_PROTO;
}

static inline void ava1_noise_init(ava1_noise_t *ns, int initiator, const ava1_identity_t *s,
                                   const ava1_identity_t *e, const uint8_t *prologue, size_t prologue_len) {
    static const char name[] = "Noise_XX_25519_ChaChaPoly_BLAKE2b";
    memset(ns, 0, sizeof *ns);
    memcpy(ns->h, name, sizeof name - 1);
    memcpy(ns->ck, ns->h, AVA1_NOISE_HASHLEN);
    ns->s = *s;
    ns->e = *e;
    ns->initiator = initiator;
    ava1_noise_mix_hash(ns, prologue, prologue_len);
}

static inline int ava1_noise_write(ava1_noise_t *ns, const uint8_t *payload, size_t payload_len,
                                   uint8_t *out, size_t cap, size_t *out_len) {
    size_t at = 0;
    int rc = 0;
    if (ns->failed) return AVA1_E_PROTO;
    if (ns->step > 2 || (ns->step % 2 == 0) != (ns->initiator != 0)) {
        ns->failed = 1;
        return AVA1_E_PROTO;
    }
    if (ns->step == 0 || ns->step == 1) {
        if (cap < 32) { ns->failed = 1; return AVA1_E_SPACE; }
        memcpy(out, ns->e.pub, 32);
        ava1_noise_mix_hash(ns, ns->e.pub, 32);
        at = 32;
    }
    if (ns->step == 1) {
        rc = ava1_noise_dh_mix(ns, &ns->e, ns->re);
        if (rc == 0) rc = ava1_noise_enc_hash(ns, ns->s.pub, 32, out, cap, &at);
        if (rc == 0) rc = ava1_noise_dh_mix(ns, &ns->s, ns->re);
    } else if (ns->step == 2) {
        rc = ava1_noise_enc_hash(ns, ns->s.pub, 32, out, cap, &at);
        if (rc == 0) rc = ava1_noise_dh_mix(ns, &ns->s, ns->re);
    }
    if (rc == 0) rc = ava1_noise_enc_hash(ns, payload, payload_len, out, cap, &at);
    if (rc != 0) {
        ns->failed = 1;
        return rc;
    }
    ns->step++;
    *out_len = at;
    return 0;
}

static inline int ava1_noise_read(ava1_noise_t *ns, const uint8_t *msg, size_t len,
                                  uint8_t *payload, size_t cap, size_t *payload_len) {
    size_t at = 0, mac, n;
    int rc = 0;
    if (ns->failed) return AVA1_E_PROTO;
    if (ns->step > 2 || (ns->step % 2 == 0) == (ns->initiator != 0)) {
        ns->failed = 1;
        return AVA1_E_PROTO;
    }
    if (ns->step == 0 || ns->step == 1) {
        if (len < 32) { ns->failed = 1; return AVA1_E_SHORT; }
        memcpy(ns->re, msg, 32);
        ava1_noise_mix_hash(ns, ns->re, 32);
        at = 32;
    }
    if (ns->step == 1) {
        rc = ava1_noise_dh_mix(ns, &ns->e, ns->re);
        if (rc == 0) rc = ava1_noise_dec_hash(ns, msg, len, &at, 32, ns->rs);
        if (rc == 0) rc = ava1_noise_dh_mix(ns, &ns->e, ns->rs);
    } else if (ns->step == 2) {
        rc = ava1_noise_dec_hash(ns, msg, len, &at, 32, ns->rs);
        if (rc == 0) rc = ava1_noise_dh_mix(ns, &ns->e, ns->rs);
    }
    if (rc != 0) {
        ns->failed = 1;
        return rc;
    }
    mac = ns->has_k ? 16u : 0u;
    if (len - at < mac) { ns->failed = 1; return AVA1_E_SHORT; }
    n = len - at - mac;
    if (n > cap) { ns->failed = 1; return AVA1_E_SPACE; }
    rc = ava1_noise_dec_hash(ns, msg, len, &at, n, payload);
    if (rc != 0) {
        ns->failed = 1;
        return rc;
    }
    ns->step++;
    *payload_len = n;
    return 0;
}

static inline int ava1_noise_split(const ava1_noise_t *ns, uint8_t k_i2r[32], uint8_t k_r2i[32]) {
    uint8_t a[AVA1_NOISE_HASHLEN], b[AVA1_NOISE_HASHLEN];
    if (ns->failed || ns->step != 3) {
        memset(k_i2r, 0, 32);
        memset(k_r2i, 0, 32);
        return AVA1_E_PROTO;
    }
    ava1_noise_hkdf2(ns->ck, NULL, 0, a, b);
    memcpy(k_i2r, a, 32);
    memcpy(k_r2i, b, 32);
    crypto_wipe(a, sizeof a);
    crypto_wipe(b, sizeof b);
    return 0;
}

static inline void ava1_noise_wipe(ava1_noise_t *ns) { crypto_wipe(ns, sizeof *ns); }

/* -------------------------------------------------------------------------
 * Generated-compatible message codecs (SPEC.md §3)
 * Every body ends with ext_count (u16) + sorted extensions; decoders validate
 * no duplicate known tags, skip unknown tags, and reject trailing bytes.
 * ------------------------------------------------------------------------- */

static inline int ava1_skip_ext_block(ava1_r_t *r) {
    uint16_t cnt = ava1_r_u16(r);
    for (uint16_t i = 0; i < cnt && !r->err; i++) {
        (void)ava1_r_u16(r);
        uint32_t vlen = ava1_r_u32(r);
        (void)ava1_r_take(r, vlen);
    }
    return ava1_r_finish(r);
}

/* Noise wrapper messages: Hs1 / Hs2 / Hs3 (single `noise: bytes` field + ext) */
static inline int ava1_noise_msg_encode(const uint8_t *noise, uint32_t noise_len, ava1_w_t *w) {
    ava1_w_bytes(w, noise, noise_len);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_noise_msg_decode(const uint8_t *buf, size_t len,
                                        const uint8_t **noise, uint32_t *noise_len) {
    ava1_r_t r;
    ava1_r_init(&r, buf, len);
    *noise = ava1_r_bytes(&r, noise_len);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* HelloInfo */
typedef struct {
    uint16_t version_min;
    uint16_t version_max;
    uint64_t caps;
} ava1_hello_info_t;

static inline int ava1_hello_info_encode(const ava1_hello_info_t *m, ava1_w_t *w) {
    ava1_w_u16(w, m->version_min);
    ava1_w_u16(w, m->version_max);
    ava1_w_u64(w, m->caps);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_hello_info_decode(const uint8_t *buf, size_t len, ava1_hello_info_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->version_min = ava1_r_u16(&r);
    m->version_max = ava1_r_u16(&r);
    m->caps = ava1_r_u64(&r);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* ServerInfo */
typedef struct {
    uint16_t version;
    uint64_t caps;
    uint8_t session_id[16];
    uint8_t pair_commit[32];
    int has_name;
    const uint8_t *name;
    uint16_t name_len;
} ava1_server_info_t;

static inline int ava1_server_info_encode(const ava1_server_info_t *m, ava1_w_t *w) {
    ava1_w_u16(w, m->version);
    ava1_w_u64(w, m->caps);
    ava1_w_fixed(w, m->session_id, 16);
    ava1_w_fixed(w, m->pair_commit, 32);
    ava1_w_u16(w, m->has_name ? 1u : 0u);
    if (m->has_name) {
        size_t at = ava1_w_ext_begin(w, 1);
        ava1_w_str(w, m->name, m->name_len);
        ava1_w_ext_end(w, at);
    }
    return w->err;
}

static inline int ava1_server_info_decode(const uint8_t *buf, size_t len, ava1_server_info_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->version = ava1_r_u16(&r);
    m->caps = ava1_r_u64(&r);
    ava1_r_fixed(&r, m->session_id, 16);
    ava1_r_fixed(&r, m->pair_commit, 32);
    uint16_t cnt = ava1_r_u16(&r);
    for (uint16_t i = 0; i < cnt && !r.err; i++) {
        uint16_t tag = ava1_r_u16(&r);
        uint32_t vlen = ava1_r_u32(&r);
        const uint8_t *vp = ava1_r_take(&r, vlen);
        if (r.err) break;
        if (tag == 1) {
            if (m->has_name) return AVA1_E_DUP_EXT;
            ava1_r_t er;
            ava1_r_init(&er, vp, vlen);
            m->name = ava1_r_str(&er, &m->name_len);
            if (ava1_r_finish(&er) != 0) return er.err ? er.err : AVA1_E_TRAILING;
            m->has_name = 1;
        }
    }
    return ava1_r_finish(&r);
}

/* ClientInfo */
typedef struct {
    uint8_t nonce_c[16];
    int has_name;
    const uint8_t *name;
    uint16_t name_len;
    int has_token;
    uint8_t token[16];
} ava1_client_info_t;

static inline int ava1_client_info_encode(const ava1_client_info_t *m, ava1_w_t *w) {
    ava1_w_fixed(w, m->nonce_c, 16);
    uint16_t cnt = (uint16_t)((m->has_name ? 1u : 0u) + (m->has_token ? 1u : 0u));
    ava1_w_u16(w, cnt);
    if (m->has_name) {
        size_t at = ava1_w_ext_begin(w, 1);
        ava1_w_str(w, m->name, m->name_len);
        ava1_w_ext_end(w, at);
    }
    if (m->has_token) {
        size_t at = ava1_w_ext_begin(w, 2);
        ava1_w_fixed(w, m->token, 16);
        ava1_w_ext_end(w, at);
    }
    return w->err;
}

static inline int ava1_client_info_decode(const uint8_t *buf, size_t len, ava1_client_info_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    ava1_r_fixed(&r, m->nonce_c, 16);
    uint16_t cnt = ava1_r_u16(&r);
    for (uint16_t i = 0; i < cnt && !r.err; i++) {
        uint16_t tag = ava1_r_u16(&r);
        uint32_t vlen = ava1_r_u32(&r);
        const uint8_t *vp = ava1_r_take(&r, vlen);
        if (r.err) break;
        if (tag == 1) {
            if (m->has_name) return AVA1_E_DUP_EXT;
            ava1_r_t er;
            ava1_r_init(&er, vp, vlen);
            m->name = ava1_r_str(&er, &m->name_len);
            if (ava1_r_finish(&er) != 0) return er.err ? er.err : AVA1_E_TRAILING;
            m->has_name = 1;
        } else if (tag == 2) {
            if (m->has_token) return AVA1_E_DUP_EXT;
            ava1_r_t er;
            ava1_r_init(&er, vp, vlen);
            ava1_r_fixed(&er, m->token, 16);
            if (ava1_r_finish(&er) != 0) return er.err ? er.err : AVA1_E_TRAILING;
            m->has_token = 1;
        }
    }
    return ava1_r_finish(&r);
}

/* Welcome */
typedef struct {
    uint8_t knows_you;
    uint8_t nonce_s[16];
    int has_launch_proof;
    uint8_t launch_proof[16];
} ava1_welcome_t;

static inline int ava1_welcome_encode(const ava1_welcome_t *m, ava1_w_t *w) {
    ava1_w_u8(w, m->knows_you);
    ava1_w_fixed(w, m->nonce_s, 16);
    ava1_w_u16(w, m->has_launch_proof ? 1u : 0u);
    if (m->has_launch_proof) {
        size_t at = ava1_w_ext_begin(w, 1);
        ava1_w_fixed(w, m->launch_proof, 16);
        ava1_w_ext_end(w, at);
    }
    return w->err;
}

static inline int ava1_welcome_decode(const uint8_t *buf, size_t len, ava1_welcome_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->knows_you = ava1_r_u8(&r);
    ava1_r_fixed(&r, m->nonce_s, 16);
    uint16_t cnt = ava1_r_u16(&r);
    for (uint16_t i = 0; i < cnt && !r.err; i++) {
        uint16_t tag = ava1_r_u16(&r);
        uint32_t vlen = ava1_r_u32(&r);
        const uint8_t *vp = ava1_r_take(&r, vlen);
        if (r.err) break;
        if (tag == 1) {
            if (m->has_launch_proof) return AVA1_E_DUP_EXT;
            ava1_r_t er;
            ava1_r_init(&er, vp, vlen);
            ava1_r_fixed(&er, m->launch_proof, 16);
            if (ava1_r_finish(&er) != 0) return er.err ? er.err : AVA1_E_TRAILING;
            m->has_launch_proof = 1;
        }
    }
    return ava1_r_finish(&r);
}

/* PairPakeClient / PairPakeServer */
typedef struct {
    uint8_t y[32];
} ava1_pair_pake_t;

static inline int ava1_pair_pake_encode(const ava1_pair_pake_t *m, ava1_w_t *w) {
    ava1_w_fixed(w, m->y, 32);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_pair_pake_decode(const uint8_t *buf, size_t len, ava1_pair_pake_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    ava1_r_fixed(&r, m->y, 32);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* PairConfirm */
typedef struct {
    uint8_t mac[32];
} ava1_pair_confirm_t;

static inline int ava1_pair_confirm_encode(const ava1_pair_confirm_t *m, ava1_w_t *w) {
    ava1_w_fixed(w, m->mac, 32);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_pair_confirm_decode(const uint8_t *buf, size_t len, ava1_pair_confirm_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    ava1_r_fixed(&r, m->mac, 32);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* PairResult */
typedef struct {
    uint8_t accepted;
    uint8_t mac[32];
} ava1_pair_result_t;

static inline int ava1_pair_result_encode(const ava1_pair_result_t *m, ava1_w_t *w) {
    ava1_w_u8(w, m->accepted);
    ava1_w_fixed(w, m->mac, 32);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_pair_result_decode(const uint8_t *buf, size_t len, ava1_pair_result_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->accepted = ava1_r_u8(&r);
    ava1_r_fixed(&r, m->mac, 32);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* Ping / Pong */
typedef struct {
    uint32_t seq;
    uint64_t t_us;
} ava1_ping_t;

static inline int ava1_ping_encode(const ava1_ping_t *m, ava1_w_t *w) {
    ava1_w_u32(w, m->seq);
    ava1_w_u64(w, m->t_us);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_ping_decode(const uint8_t *buf, size_t len, ava1_ping_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->seq = ava1_r_u32(&r);
    m->t_us = ava1_r_u64(&r);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* Error */
typedef struct {
    uint16_t code;
    const uint8_t *message;
    uint16_t message_len;
} ava1_error_t;

static inline int ava1_error_encode(const ava1_error_t *m, ava1_w_t *w) {
    ava1_w_u16(w, m->code);
    ava1_w_str(w, m->message, m->message_len);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_error_decode(const uint8_t *buf, size_t len, ava1_error_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->code = ava1_r_u16(&r);
    m->message = ava1_r_str(&r, &m->message_len);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* Bye */
static inline int ava1_bye_encode(uint8_t reason, ava1_w_t *w) {
    ava1_w_u8(w, reason);
    ava1_w_u16(w, 0);
    return w->err;
}

/* RpcRequest */
typedef struct {
    uint16_t method;
    const uint8_t *body;
    uint32_t body_len;
} ava1_rpc_request_t;

static inline int ava1_rpc_request_encode(const ava1_rpc_request_t *m, ava1_w_t *w) {
    ava1_w_u16(w, m->method);
    ava1_w_bytes(w, m->body, m->body_len);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_rpc_request_decode(const uint8_t *buf, size_t len, ava1_rpc_request_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->method = ava1_r_u16(&r);
    m->body = ava1_r_bytes(&r, &m->body_len);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* RpcResponse */
typedef struct {
    uint16_t status;
    const uint8_t *body;
    uint32_t body_len;
} ava1_rpc_response_t;

static inline int ava1_rpc_response_encode(const ava1_rpc_response_t *m, ava1_w_t *w) {
    ava1_w_u16(w, m->status);
    ava1_w_bytes(w, m->body, m->body_len);
    ava1_w_u16(w, 0);
    return w->err;
}

static inline int ava1_rpc_response_decode(const uint8_t *buf, size_t len, ava1_rpc_response_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->status = ava1_r_u16(&r);
    m->body = ava1_r_bytes(&r, &m->body_len);
    if (r.err) return r.err;
    return ava1_skip_ext_block(&r);
}

/* MgmtText (used by ps5upload methods 50-56, 80, 125, etc.) */
typedef struct {
    const uint8_t *body;
    uint32_t body_len;
    int has_more;
    uint8_t more;
} ava1_mgmt_text_t;

static inline int ava1_mgmt_text_encode(const ava1_mgmt_text_t *m, ava1_w_t *w) {
    ava1_w_bytes(w, m->body, m->body_len);
    ava1_w_u16(w, m->has_more ? 1u : 0u);
    if (m->has_more) {
        size_t at = ava1_w_ext_begin(w, 1);
        ava1_w_u8(w, m->more);
        ava1_w_ext_end(w, at);
    }
    return w->err;
}

static inline int ava1_mgmt_text_decode(const uint8_t *buf, size_t len, ava1_mgmt_text_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->body = ava1_r_bytes(&r, &m->body_len);
    uint16_t cnt = ava1_r_u16(&r);
    for (uint16_t i = 0; i < cnt && !r.err; i++) {
        uint16_t tag = ava1_r_u16(&r);
        uint32_t vlen = ava1_r_u32(&r);
        const uint8_t *vp = ava1_r_take(&r, vlen);
        if (r.err) break;
        if (tag == 1) {
            if (m->has_more) return AVA1_E_DUP_EXT;
            ava1_r_t er;
            ava1_r_init(&er, vp, vlen);
            m->more = ava1_r_u8(&er);
            if (ava1_r_finish(&er) != 0) return er.err ? er.err : AVA1_E_TRAILING;
            m->has_more = 1;
        }
    }
    return ava1_r_finish(&r);
}

/* NodeInfo (method 1 node.info reply) */
typedef struct {
    const uint8_t *version;
    uint16_t version_len;
    const uint8_t *platform;
    uint16_t platform_len;
    const uint8_t *name;
    uint16_t name_len;
    int has_firmware;
    const uint8_t *firmware;
    uint16_t firmware_len;
} ava1_node_info_t;

static inline int ava1_node_info_decode(const uint8_t *buf, size_t len, ava1_node_info_t *m) {
    ava1_r_t r;
    memset(m, 0, sizeof *m);
    ava1_r_init(&r, buf, len);
    m->version = ava1_r_str(&r, &m->version_len);
    m->platform = ava1_r_str(&r, &m->platform_len);
    m->name = ava1_r_str(&r, &m->name_len);
    uint16_t cnt = ava1_r_u16(&r);
    for (uint16_t i = 0; i < cnt && !r.err; i++) {
        uint16_t tag = ava1_r_u16(&r);
        uint32_t vlen = ava1_r_u32(&r);
        const uint8_t *vp = ava1_r_take(&r, vlen);
        if (r.err) break;
        if (tag == 1) {
            if (m->has_firmware) return AVA1_E_DUP_EXT;
            ava1_r_t er;
            ava1_r_init(&er, vp, vlen);
            m->firmware = ava1_r_str(&er, &m->firmware_len);
            if (ava1_r_finish(&er) != 0) return er.err ? er.err : AVA1_E_TRAILING;
            m->has_firmware = 1;
        }
    }
    return ava1_r_finish(&r);
}

#endif
