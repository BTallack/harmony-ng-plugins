/* 3072-bit SRP-6a client for Apple TV Companion Link Pair-Setup (RFC 5054 Group 15, g=5, SHA-512).
 * Depends on atv_crypto.h. */
#ifndef ATV_SRP_H
#define ATV_SRP_H

#include "atv_crypto.h"

#define SRP_BYTES 384
#define SRP_LIMBS 96

/* RFC 5054 Appendix A.4 3072-bit safe prime N, big-endian 32-bit words. */
static const uint32_t SRP_N_BE[SRP_LIMBS] = {
    0xFFFFFFFFU, 0xFFFFFFFFU, 0xC90FDAA2U, 0x2168C234U, 0xC4C6628BU, 0x80DC1CD1U, 0x29024E08U, 0x8A67CC74U,
    0x020BBEA6U, 0x3B139B22U, 0x514A0879U, 0x8E3404DDU, 0xEF9519B3U, 0xCD3A431BU, 0x302B0A6DU, 0xF25F1437U,
    0x4FE1356DU, 0x6D51C245U, 0xE485B576U, 0x625E7EC6U, 0xF44C42E9U, 0xA637ED6BU, 0x0BFF5CB6U, 0xF406B7EDU,
    0xEE386BFBU, 0x5A899FA5U, 0xAE9F2411U, 0x7C4B1FE6U, 0x49286651U, 0xECE45B3DU, 0xC2007CB8U, 0xA163BF05U,
    0x98DA4836U, 0x1C55D39AU, 0x69163FA8U, 0xFD24CF5FU, 0x83655D23U, 0xDCA3AD96U, 0x1C62F356U, 0x208552BBU,
    0x9ED52907U, 0x7096966DU, 0x670C354EU, 0x4ABC9804U, 0xF1746C08U, 0xCA18217CU, 0x32905E46U, 0x2E36CE3BU,
    0xE39E772CU, 0x180E8603U, 0x9B2783A2U, 0xEC07A28FU, 0xB5C55DF0U, 0x6F4C52C9U, 0xDE2BCBF6U, 0x95581718U,
    0x3995497CU, 0xEA956AE5U, 0x15D22618U, 0x98FA0510U, 0x15728E5AU, 0x8AAAC42DU, 0xAD33170DU, 0x04507A33U,
    0xA85521ABU, 0xDF1CBA64U, 0xECFB8504U, 0x58DBEF0AU, 0x8AEA7157U, 0x5D060C7DU, 0xB3970F85U, 0xA6E1E4C7U,
    0xABF5AE8CU, 0xDB0933D7U, 0x1E8C94E0U, 0x4A25619DU, 0xCEE3D226U, 0x1AD2EE6BU, 0xF12FFA06U, 0xD98A0864U,
    0xD8760273U, 0x3EC86A64U, 0x521F2B18U, 0x177B200CU, 0xBBE11757U, 0x7A615D6CU, 0x770988C0U, 0xBAD946E2U,
    0x08E24FA0U, 0x74E5AB31U, 0x43DB5BFCU, 0xE0FD108EU, 0x4B82D120U, 0xA93AD2CAU, 0xFFFFFFFFU, 0xFFFFFFFFU
};

/* Little-endian 32-bit limb representation of up to 3072-bit unsigned integers. */
typedef struct {
    uint32_t w[SRP_LIMBS];
} srp_bn_t;

static int s_srp_ready = 0;
static srp_bn_t s_srp_n, s_srp_r2;
static uint32_t s_srp_n0inv;
static uint8_t s_srp_n_bytes[SRP_BYTES];

static void srp_bn_zero(srp_bn_t *a) {
    memset(a->w, 0, sizeof(a->w));
}

static int srp_bn_is_zero(const srp_bn_t *a) {
    for (int i = 0; i < SRP_LIMBS; i++) {
        if (a->w[i] != 0) return 0;
    }
    return 1;
}

static int srp_bn_cmp(const srp_bn_t *a, const srp_bn_t *b) {
    for (int i = SRP_LIMBS - 1; i >= 0; i--) {
        if (a->w[i] != b->w[i]) return a->w[i] > b->w[i] ? 1 : -1;
    }
    return 0;
}

static void srp_bn_from_be(srp_bn_t *a, const uint8_t *buf, size_t len) {
    srp_bn_zero(a);
    if (len > SRP_BYTES) return;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = buf[len - 1 - i];
        a->w[i >> 2] |= (uint32_t)b << ((i & 3U) * 8U);
    }
}

static void srp_bn_to_be(const srp_bn_t *a, uint8_t out[SRP_BYTES]) {
    for (size_t i = 0; i < SRP_BYTES; i++) {
        uint32_t w = a->w[i >> 2];
        out[SRP_BYTES - 1 - i] = (uint8_t)((w >> ((i & 3U) * 8U)) & 0xFFU);
    }
}

static void srp_bn_mod_add(srp_bn_t *r, const srp_bn_t *a, const srp_bn_t *b) {
    uint64_t carry = 0;
    for (int i = 0; i < SRP_LIMBS; i++) {
        uint64_t sum = (uint64_t)a->w[i] + b->w[i] + carry;
        r->w[i] = (uint32_t)sum;
        carry = sum >> 32;
    }
    if (carry || srp_bn_cmp(r, &s_srp_n) >= 0) {
        uint64_t borrow = 0;
        for (int i = 0; i < SRP_LIMBS; i++) {
            uint64_t diff = (uint64_t)r->w[i] - s_srp_n.w[i] - borrow;
            r->w[i] = (uint32_t)diff;
            borrow = (diff >> 63) & 1U;
        }
    }
}

static void srp_bn_mod_sub(srp_bn_t *r, const srp_bn_t *a, const srp_bn_t *b) {
    uint64_t borrow = 0;
    for (int i = 0; i < SRP_LIMBS; i++) {
        uint64_t diff = (uint64_t)a->w[i] - b->w[i] - borrow;
        r->w[i] = (uint32_t)diff;
        borrow = (diff >> 63) & 1U;
    }
    if (borrow) {
        uint64_t carry = 0;
        for (int i = 0; i < SRP_LIMBS; i++) {
            uint64_t sum = (uint64_t)r->w[i] + s_srp_n.w[i] + carry;
            r->w[i] = (uint32_t)sum;
            carry = sum >> 32;
        }
    }
}

/* CIOS Montgomery multiplication: r = a * b * R^-1 mod N (R = 2^3072). */
static void srp_mont_mul(srp_bn_t *r, const srp_bn_t *a, const srp_bn_t *b) {
    uint32_t t[SRP_LIMBS + 2];
    memset(t, 0, sizeof(t));
    for (int i = 0; i < SRP_LIMBS; i++) {
        uint64_t c = 0;
        uint32_t bi = b->w[i];
        for (int j = 0; j < SRP_LIMBS; j++) {
            uint64_t p = (uint64_t)a->w[j] * bi + t[j] + c;
            t[j] = (uint32_t)p;
            c = p >> 32;
        }
        uint64_t s = (uint64_t)t[SRP_LIMBS] + c;
        t[SRP_LIMBS] = (uint32_t)s;
        t[SRP_LIMBS + 1] = (uint32_t)(s >> 32);

        uint32_t m = t[0] * s_srp_n0inv;
        c = ((uint64_t)m * s_srp_n.w[0] + t[0]) >> 32;
        for (int j = 1; j < SRP_LIMBS; j++) {
            uint64_t p = (uint64_t)m * s_srp_n.w[j] + t[j] + c;
            t[j - 1] = (uint32_t)p;
            c = p >> 32;
        }
        s = (uint64_t)t[SRP_LIMBS] + c;
        t[SRP_LIMBS - 1] = (uint32_t)s;
        t[SRP_LIMBS] = t[SRP_LIMBS + 1] + (uint32_t)(s >> 32);
        t[SRP_LIMBS + 1] = 0;
    }
    for (int i = 0; i < SRP_LIMBS; i++) r->w[i] = t[i];
    if (t[SRP_LIMBS] || srp_bn_cmp(r, &s_srp_n) >= 0) {
        uint64_t borrow = 0;
        for (int i = 0; i < SRP_LIMBS; i++) {
            uint64_t diff = (uint64_t)r->w[i] - s_srp_n.w[i] - borrow;
            r->w[i] = (uint32_t)diff;
            borrow = (diff >> 63) & 1U;
        }
    }
}

static void srp_init(void) {
    if (s_srp_ready) return;
    for (int i = 0; i < SRP_LIMBS; i++) {
        uint32_t w = SRP_N_BE[i];
        s_srp_n.w[SRP_LIMBS - 1 - i] = w;
        s_srp_n_bytes[4 * i + 0] = (uint8_t)(w >> 24);
        s_srp_n_bytes[4 * i + 1] = (uint8_t)(w >> 16);
        s_srp_n_bytes[4 * i + 2] = (uint8_t)(w >> 8);
        s_srp_n_bytes[4 * i + 3] = (uint8_t)w;
    }
    /* n0_inv = -N[0]^(-1) mod 2^32 via Newton iteration */
    uint32_t n0 = s_srp_n.w[0];
    uint32_t inv = 1;
    for (int k = 0; k < 5; k++) inv *= (2U - n0 * inv);
    s_srp_n0inv = (uint32_t)(0U - inv);

    /* R^2 mod N = 2^6144 mod N by modular doubling */
    srp_bn_zero(&s_srp_r2);
    s_srp_r2.w[0] = 1;
    for (int i = 0; i < 6144; i++) srp_bn_mod_add(&s_srp_r2, &s_srp_r2, &s_srp_r2);
    s_srp_ready = 1;
}

static void srp_mod_mul(srp_bn_t *r, const srp_bn_t *a, const srp_bn_t *b) {
    srp_init();
    srp_bn_t am, bm, one;
    srp_bn_zero(&one);
    one.w[0] = 1;
    srp_mont_mul(&am, a, &s_srp_r2);
    srp_mont_mul(&bm, b, &s_srp_r2);
    srp_mont_mul(r, &am, &bm);
    srp_mont_mul(r, r, &one);
}

static void srp_mod_exp(srp_bn_t *r, const srp_bn_t *base, const srp_bn_t *exp) {
    srp_init();
    srp_bn_t acc, cur, one;
    srp_bn_zero(&one);
    one.w[0] = 1;
    srp_mont_mul(&acc, &one, &s_srp_r2);   /* 1 in Montgomery domain */
    srp_mont_mul(&cur, base, &s_srp_r2);  /* base in Montgomery domain */

    int top = SRP_LIMBS - 1;
    while (top > 0 && exp->w[top] == 0) top--;
    for (int i = 0; i <= top; i++) {
        uint32_t w = exp->w[i];
        for (int b = 0; b < 32; b++) {
            if (i == top && (w >> b) == 0) break;
            if ((w >> b) & 1U) srp_mont_mul(&acc, &acc, &cur);
            srp_mont_mul(&cur, &cur, &cur);
        }
    }
    srp_mont_mul(r, &acc, &one);
}

typedef struct {
    uint8_t a_priv[32];
    uint8_t A[SRP_BYTES];
    uint8_t K[64];
    uint8_t M1[64];
    uint8_t M2[64];
} atv_srp_client_t;

/* Compute SRP client M1 and expected M2 from server salt, B, username ("Pair-Setup"), and PIN.
 * Returns 0 on success, -1 if B mod N == 0 or invalid length. */
static int atv_srp_client_step(atv_srp_client_t *s,
                               const uint8_t *salt, size_t salt_len,
                               const uint8_t *B_in, size_t B_len,
                               const char *username, const char *pin) {
    srp_init();
    if (!B_len || B_len > SRP_BYTES) return -1;

    /* Left-pad B to 384 bytes */
    uint8_t B_bytes[SRP_BYTES];
    memset(B_bytes, 0, sizeof(B_bytes));
    memcpy(B_bytes + (SRP_BYTES - B_len), B_in, B_len);

    srp_bn_t bn_B;
    srp_bn_from_be(&bn_B, B_bytes, SRP_BYTES);
    /* Reject B == 0 or B >= N with B mod N == 0 */
    if (srp_bn_is_zero(&bn_B) || srp_bn_cmp(&bn_B, &s_srp_n) == 0) return -1;

    srp_bn_t bn_g, bn_a, bn_A;
    srp_bn_zero(&bn_g);
    bn_g.w[0] = 5;
    srp_bn_from_be(&bn_a, s->a_priv, sizeof(s->a_priv));
    srp_mod_exp(&bn_A, &bn_g, &bn_a);
    srp_bn_to_be(&bn_A, s->A);

    /* k = H(N_384 || pad384(g)) */
    uint8_t g_pad[SRP_BYTES], k_hash[64];
    memset(g_pad, 0, sizeof(g_pad));
    g_pad[SRP_BYTES - 1] = 5;
    br_sha512_context sc;
    br_sha512_init(&sc);
    br_sha512_update(&sc, s_srp_n_bytes, SRP_BYTES);
    br_sha512_update(&sc, g_pad, SRP_BYTES);
    br_sha512_out(&sc, k_hash);

    /* u = H(A_384 || B_384) */
    uint8_t u_hash[64];
    br_sha512_init(&sc);
    br_sha512_update(&sc, s->A, SRP_BYTES);
    br_sha512_update(&sc, B_bytes, SRP_BYTES);
    br_sha512_out(&sc, u_hash);

    /* x = H(salt || H(username || ":" || pin)) */
    uint8_t up_hash[64], x_hash[64];
    br_sha512_init(&sc);
    br_sha512_update(&sc, username, strlen(username));
    br_sha512_update(&sc, ":", 1);
    br_sha512_update(&sc, pin, strlen(pin));
    br_sha512_out(&sc, up_hash);

    br_sha512_init(&sc);
    br_sha512_update(&sc, salt, salt_len);
    br_sha512_update(&sc, up_hash, 64);
    br_sha512_out(&sc, x_hash);

    /* S = (B - k * g^x)^ (a + u*x) mod N */
    srp_bn_t bn_k, bn_u, bn_x, bn_gx, bn_kgx, bn_base, bn_ux, bn_exp, bn_S;
    srp_bn_from_be(&bn_k, k_hash, 64);
    srp_bn_from_be(&bn_u, u_hash, 64);
    srp_bn_from_be(&bn_x, x_hash, 64);

    srp_mod_exp(&bn_gx, &bn_g, &bn_x);
    srp_mod_mul(&bn_kgx, &bn_k, &bn_gx);
    srp_bn_mod_sub(&bn_base, &bn_B, &bn_kgx);

    /* exp = a + u * x (at most 1025 bits < 3072 bits; compute without mod N) */
    srp_bn_zero(&bn_ux);
    for (int i = 0; i < 8; i++) bn_ux.w[i] = bn_a.w[i];
    for (int i = 0; i < 16; i++) {
        uint64_t c = 0;
        for (int j = 0; j < 16; j++) {
            uint64_t p = (uint64_t)bn_u.w[i] * bn_x.w[j] + bn_ux.w[i + j] + c;
            bn_ux.w[i + j] = (uint32_t)p;
            c = p >> 32;
        }
        for (int k = i + 16; c && k < SRP_LIMBS; k++) {
            uint64_t p = (uint64_t)bn_ux.w[k] + c;
            bn_ux.w[k] = (uint32_t)p;
            c = p >> 32;
        }
    }
    bn_exp = bn_ux;
    srp_mod_exp(&bn_S, &bn_base, &bn_exp);

    uint8_t S_bytes[SRP_BYTES];
    srp_bn_to_be(&bn_S, S_bytes);
    atv_sha512(S_bytes, SRP_BYTES, s->K);

    /* M1 = H((H(N_384) ^ H(0x05)) || H(username) || salt || A_384 || B_384 || K) */
    uint8_t hn[64], hg[64], hng[64], hi[64];
    uint8_t g1 = 5;
    atv_sha512(s_srp_n_bytes, SRP_BYTES, hn);
    atv_sha512(&g1, 1, hg);
    for (int i = 0; i < 64; i++) hng[i] = (uint8_t)(hn[i] ^ hg[i]);
    atv_sha512(username, strlen(username), hi);

    br_sha512_init(&sc);
    br_sha512_update(&sc, hng, 64);
    br_sha512_update(&sc, hi, 64);
    br_sha512_update(&sc, salt, salt_len);
    br_sha512_update(&sc, s->A, SRP_BYTES);
    br_sha512_update(&sc, B_bytes, SRP_BYTES);
    br_sha512_update(&sc, s->K, 64);
    br_sha512_out(&sc, s->M1);

    /* M2 = H(A_384 || M1 || K) */
    br_sha512_init(&sc);
    br_sha512_update(&sc, s->A, SRP_BYTES);
    br_sha512_update(&sc, s->M1, 64);
    br_sha512_update(&sc, s->K, 64);
    br_sha512_out(&sc, s->M2);
    return 0;
}
#endif
