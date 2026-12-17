/* Cryptographic helpers for the Apple TV Companion Link plugin.
 * Uses BearSSL (libbearssl.so.0) for SHA-512, HKDF-SHA-512, and ChaCha20-Poly1305,
 * plus self-contained Ed25519, X25519, and 3072-bit SRP-6a arithmetic. */
#ifndef ATV_CRYPTO_H
#define ATV_CRYPTO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "bearssl.h"

/* Constant-time byte comparison: returns 0 if equal, non-zero otherwise. */
static int atv_ct_memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(pa[i] ^ pb[i]);
    return diff;
}

static void atv_sha512(const void *in, size_t len, uint8_t out[64]) {
    br_sha512_context ctx;
    br_sha512_init(&ctx);
    br_sha512_update(&ctx, in, len);
    br_sha512_out(&ctx, out);
}

static void atv_hkdf_sha512(const void *ikm, size_t ikm_len,
                            const void *salt, size_t salt_len,
                            const void *info, size_t info_len,
                            void *out, size_t out_len) {
    br_hkdf_context hc;
    br_hkdf_init(&hc, &br_sha512_vtable, salt, salt_len);
    br_hkdf_inject(&hc, ikm, ikm_len);
    br_hkdf_flip(&hc);
    br_hkdf_produce(&hc, info, info_len, out, out_len);
}

/* ChaCha20-Poly1305 AEAD seal (encrypt != 0) and open (encrypt == 0). */
static void atv_aead_seal(const uint8_t key[32], const uint8_t nonce12[12],
                          const void *aad, size_t aad_len,
                          const void *pt, size_t len,
                          uint8_t *ct, uint8_t tag16[16]) {
    if (len && ct != pt) memcpy(ct, pt, len);
    br_poly1305_ctmul_run(key, nonce12, ct, len, aad, aad_len, tag16, br_chacha20_ct_run, 1);
}

static int atv_aead_open(const uint8_t key[32], const uint8_t nonce12[12],
                         const void *aad, size_t aad_len,
                         const void *ct, size_t len,
                         const uint8_t tag16[16], uint8_t *pt) {
    uint8_t calc[16];
    if (len && pt != ct) memcpy(pt, ct, len);
    br_poly1305_ctmul_run(key, nonce12, pt, len, aad, aad_len, calc, br_chacha20_ct_run, 0);
    if (atv_ct_memcmp(calc, tag16, 16) != 0) {
        if (len) memset(pt, 0, len);
        return -1;
    }
    return 0;
}

/* =========================================================================
 * GF(2^255 - 19) field arithmetic (16 signed 16-bit limbs)
 * ========================================================================= */
typedef int64_t atv_fe[16];

static void fe_zero(atv_fe h) {
    for (int i = 0; i < 16; i++) h[i] = 0;
}

static void fe_one(atv_fe h) {
    fe_zero(h);
    h[0] = 1;
}

static void fe_copy(atv_fe dst, const atv_fe src) {
    for (int i = 0; i < 16; i++) dst[i] = src[i];
}

static void fe_cswap(atv_fe a, atv_fe b, uint32_t swap) {
    int64_t mask = -(int64_t)(swap & 1U);
    for (int i = 0; i < 16; i++) {
        int64_t x = mask & (a[i] ^ b[i]);
        a[i] ^= x;
        b[i] ^= x;
    }
}

static void fe_carry(atv_fe h) {
    for (int i = 0; i < 16; i++) {
        h[i] += 65536LL;
        int64_t c = h[i] >> 16;
        h[(i + 1) & 15] += (c - 1) * (i == 15 ? 38 : 1);
        h[i] -= c << 16;
    }
}

static void fe_add(atv_fe o, const atv_fe a, const atv_fe b) {
    for (int i = 0; i < 16; i++) o[i] = a[i] + b[i];
}

static void fe_sub(atv_fe o, const atv_fe a, const atv_fe b) {
    for (int i = 0; i < 16; i++) o[i] = a[i] - b[i];
}

static void fe_neg(atv_fe o, const atv_fe a) {
    for (int i = 0; i < 16; i++) o[i] = -a[i];
}

static void fe_mul(atv_fe o, const atv_fe a, const atv_fe b) {
    int64_t t[31];
    for (int i = 0; i < 31; i++) t[i] = 0;
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 16; j++) t[i + j] += a[i] * b[j];
    }
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    fe_carry(o);
    fe_carry(o);
}

static void fe_sq(atv_fe o, const atv_fe a) {
    fe_mul(o, a, a);
}

static void fe_from_bytes(atv_fe o, const uint8_t in[32]) {
    for (int i = 0; i < 16; i++) o[i] = (int64_t)in[2 * i] | ((int64_t)in[2 * i + 1] << 8);
    o[15] &= 0x7FFF;
}

static void fe_to_bytes(uint8_t out[32], const atv_fe in) {
    atv_fe t, m;
    fe_copy(t, in);
    fe_carry(t);
    fe_carry(t);
    fe_carry(t);
    for (int pass = 0; pass < 2; pass++) {
        m[0] = t[0] - 0xFFED;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xFFFF - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xFFFF;
        }
        m[15] = t[15] - 0x7FFF - ((m[14] >> 16) & 1);
        int64_t borrow = (m[15] >> 16) & 1;
        m[14] &= 0xFFFF;
        fe_cswap(t, m, (uint32_t)(1 - borrow));
    }
    for (int i = 0; i < 16; i++) {
        out[2 * i] = (uint8_t)(t[i] & 0xFF);
        out[2 * i + 1] = (uint8_t)((t[i] >> 8) & 0xFF);
    }
}

static int fe_is_nonzero(const atv_fe a) {
    uint8_t b[32], z[32];
    memset(z, 0, sizeof(z));
    fe_to_bytes(b, a);
    return atv_ct_memcmp(b, z, 32) != 0;
}

static int fe_parity(const atv_fe a) {
    uint8_t b[32];
    fe_to_bytes(b, a);
    return b[0] & 1;
}

static void fe_pow2523(atv_fe o, const atv_fe z) {
    atv_fe t;
    fe_copy(t, z);
    for (int b = 250; b >= 0; b--) {
        fe_sq(t, t);
        if (b != 1) fe_mul(t, t, z);
    }
    fe_copy(o, t);
}

static void fe_inv(atv_fe o, const atv_fe z) {
    atv_fe t;
    fe_copy(t, z);
    for (int b = 253; b >= 0; b--) {
        fe_sq(t, t);
        if (b != 2 && b != 4) fe_mul(t, t, z);
    }
    fe_copy(o, t);
}

/* =========================================================================
 * X25519 (RFC 7748)
 * ========================================================================= */
static void atv_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    uint8_t k[32];
    memcpy(k, scalar, 32);
    k[0] &= 248;
    k[31] &= 127;
    k[31] |= 64;

    atv_fe x1, x2, z2, x3, z3;
    atv_fe A, AA, B, BB, E, C, D, DA, CB, a24;
    fe_from_bytes(x1, point);
    fe_one(x2);
    fe_zero(z2);
    fe_copy(x3, x1);
    fe_one(z3);
    fe_zero(a24);
    a24[0] = 0xDB41;
    a24[1] = 1; /* 121665 = 0x1DB41 */

    uint32_t swap = 0;
    for (int pos = 254; pos >= 0; pos--) {
        uint32_t bit = (uint32_t)((k[pos >> 3] >> (pos & 7)) & 1);
        swap ^= bit;
        fe_cswap(x2, x3, swap);
        fe_cswap(z2, z3, swap);
        swap = bit;

        fe_add(A, x2, z2);
        fe_sq(AA, A);
        fe_sub(B, x2, z2);
        fe_sq(BB, B);
        fe_sub(E, AA, BB);
        fe_add(C, x3, z3);
        fe_sub(D, x3, z3);
        fe_mul(DA, D, A);
        fe_mul(CB, C, B);
        fe_add(x3, DA, CB);
        fe_sq(x3, x3);
        fe_sub(z3, DA, CB);
        fe_sq(z3, z3);
        fe_mul(z3, z3, x1);
        fe_mul(x2, AA, BB);
        fe_mul(z2, E, a24);
        fe_add(z2, z2, AA);
        fe_mul(z2, z2, E);
    }
    fe_cswap(x2, x3, swap);
    fe_cswap(z2, z3, swap);
    fe_inv(z2, z2);
    fe_mul(x2, x2, z2);
    fe_to_bytes(out, x2);
}

static void atv_x25519_pub(uint8_t pub[32], const uint8_t priv[32]) {
    uint8_t base[32];
    memset(base, 0, sizeof(base));
    base[0] = 9;
    atv_x25519(pub, priv, base);
}

/* =========================================================================
 * Ed25519 (RFC 8032) using BearSSL SHA-512
 * ========================================================================= */
typedef struct {
    atv_fe x, y, z, t;
} ed_pt_t;

static int s_ed_ready = 0;
static atv_fe s_ed_d, s_ed_d2, s_ed_i;
static ed_pt_t s_ed_base;

static void ed_pt_zero(ed_pt_t *p) {
    fe_zero(p->x);
    fe_one(p->y);
    fe_one(p->z);
    fe_zero(p->t);
}

static void ed_pt_cswap(ed_pt_t *a, ed_pt_t *b, uint32_t swap) {
    fe_cswap(a->x, b->x, swap);
    fe_cswap(a->y, b->y, swap);
    fe_cswap(a->z, b->z, swap);
    fe_cswap(a->t, b->t, swap);
}

static void ed_pt_add(ed_pt_t *r, const ed_pt_t *p, const ed_pt_t *q) {
    atv_fe a, b, c, d, e, f, g, h, t0;
    fe_sub(a, p->y, p->x);
    fe_sub(t0, q->y, q->x);
    fe_mul(a, a, t0);
    fe_add(b, p->y, p->x);
    fe_add(t0, q->y, q->x);
    fe_mul(b, b, t0);
    fe_mul(c, p->t, q->t);
    fe_mul(c, c, s_ed_d2);
    fe_mul(d, p->z, q->z);
    fe_add(d, d, d);
    fe_sub(e, b, a);
    fe_sub(f, d, c);
    fe_add(g, d, c);
    fe_add(h, b, a);
    fe_mul(r->x, e, f);
    fe_mul(r->y, g, h);
    fe_mul(r->t, e, h);
    fe_mul(r->z, f, g);
}

static int ed_recover_x(atv_fe x, const atv_fe y, int sign) {
    atv_fe y2, u, v, v3, v7, uv3, uv7, chk;
    fe_sq(y2, y);
    fe_one(u);
    fe_sub(u, y2, u);         /* u = y^2 - 1 */
    fe_mul(v, s_ed_d, y2);
    fe_one(chk);
    fe_add(v, v, chk);        /* v = d * y^2 + 1 */

    fe_sq(v3, v);
    fe_mul(v3, v3, v);        /* v^3 */
    fe_sq(v7, v3);
    fe_mul(v7, v7, v);        /* v^7 */
    fe_mul(uv3, u, v3);
    fe_mul(uv7, u, v7);
    fe_pow2523(chk, uv7);
    fe_mul(x, uv3, chk);      /* candidate x */

    fe_sq(chk, x);
    fe_mul(chk, chk, v);
    fe_sub(v3, chk, u);
    if (fe_is_nonzero(v3)) {
        fe_add(v3, chk, u);
        if (fe_is_nonzero(v3)) return -1;
        fe_mul(x, x, s_ed_i);
    }
    if (!fe_is_nonzero(x) && sign) return -1;
    if (fe_parity(x) != sign) fe_neg(x, x);
    return 0;
}

static void ed_init(void) {
    if (s_ed_ready) return;
    /* d = -121665 / 121666 mod p */
    atv_fe num, den, two;
    fe_zero(num); num[0] = 0xDB41; num[1] = 1; fe_neg(num, num);
    fe_zero(den); den[0] = 0xDB42; den[1] = 1;
    fe_inv(den, den);
    fe_mul(s_ed_d, num, den);
    fe_add(s_ed_d2, s_ed_d, s_ed_d);

    /* sqrt(-1) = 2^((p - 1) / 4) mod p; (p - 1) / 4 = 2^253 - 5 */
    fe_zero(two); two[0] = 2;
    fe_one(s_ed_i);
    for (int bit = 252; bit >= 0; bit--) {
        fe_sq(s_ed_i, s_ed_i);
        /* bits of 2^253 - 5: all 1 except bit 2 */
        if (bit != 2) fe_mul(s_ed_i, s_ed_i, two);
    }

    /* Base point y = 4 / 5 mod p, x even */
    fe_zero(num); num[0] = 4;
    fe_zero(den); den[0] = 5;
    fe_inv(den, den);
    fe_mul(s_ed_base.y, num, den);
    fe_one(s_ed_base.z);
    ed_recover_x(s_ed_base.x, s_ed_base.y, 0);
    fe_mul(s_ed_base.t, s_ed_base.x, s_ed_base.y);
    s_ed_ready = 1;
}

static void ed_pack(uint8_t out[32], const ed_pt_t *p) {
    atv_fe zi, x, y;
    fe_inv(zi, p->z);
    fe_mul(x, p->x, zi);
    fe_mul(y, p->y, zi);
    fe_to_bytes(out, y);
    out[31] = (uint8_t)((out[31] & 0x7F) | (fe_parity(x) << 7));
}

static int ed_unpack(ed_pt_t *p, const uint8_t in[32]) {
    ed_init();
    int sign = (in[31] >> 7) & 1;
    fe_from_bytes(p->y, in);
    if (ed_recover_x(p->x, p->y, sign) != 0) return -1;
    fe_one(p->z);
    fe_mul(p->t, p->x, p->y);
    return 0;
}

static void ed_scalarmult(ed_pt_t *out, const ed_pt_t *base, const uint8_t s[32]) {
    ed_pt_t r0, r1;
    ed_pt_zero(&r0);
    r1 = *base;
    uint32_t swap = 0;
    for (int pos = 255; pos >= 0; pos--) {
        uint32_t bit = (uint32_t)((s[pos >> 3] >> (pos & 7)) & 1);
        swap ^= bit;
        ed_pt_cswap(&r0, &r1, swap);
        swap = bit;
        ed_pt_add(&r1, &r0, &r1);
        ed_pt_add(&r0, &r0, &r0);
    }
    ed_pt_cswap(&r0, &r1, swap);
    *out = r0;
}

/* Subgroup order L (little-endian 16-bit limbs, 16 limbs):
 * 2^252 + 27742317777372353535851937790883648493 */
static const uint16_t ED_L[16] = {
    0xD3ED, 0x5CF5, 0x631A, 0x5812, 0x9CD6, 0xA2F7, 0xF9DE, 0x14DE,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x1000
};

/* Reduce 64-byte little-endian integer mod L into out[32]. */
static void ed_sc_reduce(uint8_t out[32], const uint8_t in[64]) {
    uint32_t x[34];
    memset(x, 0, sizeof(x));
    for (int i = 0; i < 32; i++) {
        x[i] = (uint32_t)in[2 * i] | ((uint32_t)in[2 * i + 1] << 8);
    }
    for (int bit = 260; bit >= 0; bit--) {
        int word_off = bit >> 4;
        int bit_off = bit & 15;
        uint32_t shifted[34];
        memset(shifted, 0, sizeof(shifted));
        uint32_t carry = 0;
        for (int i = 0; i < 16; i++) {
            uint32_t v = ((uint32_t)ED_L[i] << bit_off) | carry;
            shifted[word_off + i] = v & 0xFFFFU;
            carry = v >> 16;
        }
        if (word_off + 16 < 34) shifted[word_off + 16] = carry;

        int ge = 1;
        for (int i = 33; i >= 0; i--) {
            if (x[i] != shifted[i]) {
                ge = x[i] > shifted[i];
                break;
            }
        }
        if (ge) {
            uint32_t borrow = 0;
            for (int i = 0; i < 34; i++) {
                uint32_t sub = shifted[i] + borrow;
                if (x[i] >= sub) {
                    x[i] -= sub;
                    borrow = 0;
                } else {
                    x[i] = (x[i] + 0x10000U) - sub;
                    borrow = 1;
                }
            }
        }
    }
    for (int i = 0; i < 16; i++) {
        out[2 * i] = (uint8_t)(x[i] & 0xFFU);
        out[2 * i + 1] = (uint8_t)((x[i] >> 8) & 0xFFU);
    }
}

/* Compute out = (a * b + c) mod L where a, b, c are 32-byte little-endian. */
static void ed_sc_muladd(uint8_t out[32], const uint8_t a[32], const uint8_t b[32], const uint8_t c[32]) {
    uint64_t acc[32];
    memset(acc, 0, sizeof(acc));
    for (int i = 0; i < 16; i++) {
        uint64_t ai = (uint64_t)a[2 * i] | ((uint64_t)a[2 * i + 1] << 8);
        for (int j = 0; j < 16; j++) {
            uint64_t bj = (uint64_t)b[2 * j] | ((uint64_t)b[2 * j + 1] << 8);
            acc[i + j] += ai * bj;
        }
    }
    for (int i = 0; i < 16; i++) {
        acc[i] += (uint64_t)c[2 * i] | ((uint64_t)c[2 * i + 1] << 8);
    }
    uint64_t carry = 0;
    uint8_t prod[64];
    for (int i = 0; i < 32; i++) {
        uint64_t v = acc[i] + carry;
        prod[2 * i] = (uint8_t)(v & 0xFFU);
        prod[2 * i + 1] = (uint8_t)((v >> 8) & 0xFFU);
        carry = v >> 16;
    }
    ed_sc_reduce(out, prod);
}

static void atv_ed25519_pubkey(uint8_t pk[32], const uint8_t sk[32]) {
    ed_init();
    uint8_t az[64];
    atv_sha512(sk, 32, az);
    az[0] &= 248;
    az[31] &= 127;
    az[31] |= 64;
    ed_pt_t p;
    ed_scalarmult(&p, &s_ed_base, az);
    ed_pack(pk, &p);
}

static void atv_ed25519_sign(uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                             const uint8_t sk[32], const uint8_t pk[32]) {
    ed_init();
    uint8_t az[64], h[64], r[32], k[32];
    br_sha512_context sc;

    atv_sha512(sk, 32, az);
    az[0] &= 248;
    az[31] &= 127;
    az[31] |= 64;

    br_sha512_init(&sc);
    br_sha512_update(&sc, az + 32, 32);
    br_sha512_update(&sc, msg, msg_len);
    br_sha512_out(&sc, h);
    ed_sc_reduce(r, h);

    ed_pt_t R;
    ed_scalarmult(&R, &s_ed_base, r);
    ed_pack(sig, &R);

    br_sha512_init(&sc);
    br_sha512_update(&sc, sig, 32);
    br_sha512_update(&sc, pk, 32);
    br_sha512_update(&sc, msg, msg_len);
    br_sha512_out(&sc, h);
    ed_sc_reduce(k, h);

    ed_sc_muladd(sig + 32, k, az, r);
}

static int atv_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                              const uint8_t pk[32]) {
    ed_init();
    /* Reject non-canonical S >= L */
    for (int i = 15; i >= 0; i--) {
        uint16_t sw = (uint16_t)sig[32 + 2 * i] | ((uint16_t)sig[32 + 2 * i + 1] << 8);
        if (sw != ED_L[i]) {
            if (sw > ED_L[i]) return -1;
            break;
        }
        if (i == 0) return -1;
    }

    ed_pt_t A, R_calc, t1, t2;
    if (ed_unpack(&A, pk) != 0) return -1;
    /* Negate A in extended coordinates for R = S*B - h*A */
    fe_neg(A.x, A.x);
    fe_neg(A.t, A.t);

    uint8_t h[64], k[32], r_bytes[32];
    br_sha512_context sc;
    br_sha512_init(&sc);
    br_sha512_update(&sc, sig, 32);
    br_sha512_update(&sc, pk, 32);
    br_sha512_update(&sc, msg, msg_len);
    br_sha512_out(&sc, h);
    ed_sc_reduce(k, h);

    ed_scalarmult(&t1, &s_ed_base, sig + 32);
    ed_scalarmult(&t2, &A, k);
    ed_pt_add(&R_calc, &t1, &t2);
    ed_pack(r_bytes, &R_calc);
    return atv_ct_memcmp(r_bytes, sig, 32) == 0 ? 0 : -1;
}
#endif
