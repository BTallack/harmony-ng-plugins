/* ADB over TCP wire protocol and BearSSL 2048-bit RSA authentication helpers.
 * Endian-safe for both big-endian MIPS32 (Harmony-NG Hub) and little-endian x86_64.
 */
#ifndef HNG_ADB_PROTO_H
#define HNG_ADB_PROTO_H

#include "plugin.h"
#include "bearssl.h"

#define ADB_VERSION 0x01000000U
/* The classic limit: the device then sends no larger packet */
#define ADB_MAXDATA 4096U
/* A longer length is not ADB */
#define ADB_SANE_LEN (1024U * 1024U)

#define A_SYNC 0x434e5953U
#define A_CNXN 0x4e584e43U
#define A_OPEN 0x4e45504fU
#define A_OKAY 0x59414b4fU
#define A_CLSE 0x45534c43U
#define A_WRTE 0x45545257U
#define A_AUTH 0x48545541U

#define ADB_AUTH_TOKEN        1U
#define ADB_AUTH_SIGNATURE    2U
#define ADB_AUTH_RSAPUBLICKEY 3U

#define ADB_RSA_BITS  2048
#define ADB_RSA_BYTES (ADB_RSA_BITS / 8)   /* 256 */
#define ADB_RSA_WORDS (ADB_RSA_BYTES / 4)  /* 64  */

typedef struct {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_crc32;
    uint32_t magic;
} adb_hdr_t;

typedef struct {
    br_rsa_private_key sk;
    unsigned char kbuf_priv[BR_RSA_KBUF_PRIV_SIZE(ADB_RSA_BITS)];
    unsigned char n_be[ADB_RSA_BYTES];
    char pubkey_b64[800]; /* base64(524-byte RSAPublicKey) + " harmony-ng@hub" */
} adb_key_t;

PLG_FN void adb_put_le32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xFFU);
    p[1] = (unsigned char)((v >> 8) & 0xFFU);
    p[2] = (unsigned char)((v >> 16) & 0xFFU);
    p[3] = (unsigned char)((v >> 24) & 0xFFU);
}

PLG_FN uint32_t adb_get_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

PLG_FN uint32_t adb_crc32(const unsigned char *data, uint32_t len) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum += data[i];
    return sum;
}

PLG_FN int adb_recv_all(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

PLG_FN int adb_send_msg(int fd, uint32_t cmd, uint32_t arg0, uint32_t arg1,
                        const void *data, uint32_t len) {
    unsigned char hdr[24];
    adb_put_le32(hdr + 0, cmd);
    adb_put_le32(hdr + 4, arg0);
    adb_put_le32(hdr + 8, arg1);
    adb_put_le32(hdr + 12, len);
    adb_put_le32(hdr + 16, len ? adb_crc32((const unsigned char *)data, len) : 0);
    adb_put_le32(hdr + 20, cmd ^ 0xFFFFFFFFU);
    if (plg_send_all(fd, hdr, 24) != 0) return -1;
    if (len > 0 && plg_send_all(fd, data, len) != 0) return -1;
    return 0;
}

/* One packet. A payload over max_len is cut to it (the rest is read and dropped). */
PLG_FN int adb_recv_msg(int fd, adb_hdr_t *h, unsigned char *data, size_t max_len) {
    unsigned char hdr[24];
    if (adb_recv_all(fd, hdr, 24) != 0) return -1;
    h->command = adb_get_le32(hdr + 0);
    h->arg0 = adb_get_le32(hdr + 4);
    h->arg1 = adb_get_le32(hdr + 8);
    h->data_length = adb_get_le32(hdr + 12);
    h->data_crc32 = adb_get_le32(hdr + 16);
    h->magic = adb_get_le32(hdr + 20);
    if (h->magic != (h->command ^ 0xFFFFFFFFU)) return -1;
    if (h->data_length > ADB_SANE_LEN) return -1;
    size_t keep = h->data_length < max_len ? h->data_length : max_len;
    size_t rem = h->data_length - keep;
    if (keep && adb_recv_all(fd, data, keep) != 0) return -1;
    h->data_length = (uint32_t)keep;
    while (rem > 0) {
        unsigned char tmp[512];
        size_t chunk = rem < sizeof(tmp) ? rem : sizeof(tmp);
        if (adb_recv_all(fd, tmp, chunk) != 0) return -1;
        rem -= chunk;
    }
    return 0;
}

/* Compute Android RSAPublicKey (524 bytes) and base64-encode with " harmony-ng@hub". */
PLG_FN void adb_build_pubkey(adb_key_t *k) {
    unsigned char struct_buf[524];
    memset(struct_buf, 0, sizeof(struct_buf));

    /* len = 64 */
    adb_put_le32(struct_buf + 0, ADB_RSA_WORDS);

    /* n0inv = -1 / N[0] mod 2^32 */
    uint32_t n0 = ((uint32_t)k->n_be[ADB_RSA_BYTES - 4] << 24) |
                  ((uint32_t)k->n_be[ADB_RSA_BYTES - 3] << 16) |
                  ((uint32_t)k->n_be[ADB_RSA_BYTES - 2] << 8) |
                  (uint32_t)k->n_be[ADB_RSA_BYTES - 1];
    uint32_t inv = 1;
    for (int i = 0; i < 5; i++) inv = inv * (2U - n0 * inv);
    adb_put_le32(struct_buf + 4, (uint32_t)(0U - inv));

    /* n[64] in little-endian bytes = reverse of n_be[256] */
    for (int i = 0; i < ADB_RSA_BYTES; i++) {
        struct_buf[8 + i] = k->n_be[ADB_RSA_BYTES - 1 - i];
    }

    /* rr = 2^(2*2048) mod N via 4096 modular doublings */
    unsigned char r[ADB_RSA_BYTES];
    memset(r, 0, sizeof(r));
    r[ADB_RSA_BYTES - 1] = 1;
    for (int bit = 0; bit < ADB_RSA_BITS * 2; bit++) {
        unsigned carry = 0;
        for (int i = ADB_RSA_BYTES - 1; i >= 0; i--) {
            unsigned v = ((unsigned)r[i] << 1) | carry;
            r[i] = (unsigned char)(v & 0xFFU);
            carry = v >> 8;
        }
        if (carry || memcmp(r, k->n_be, ADB_RSA_BYTES) >= 0) {
            unsigned borrow = 0;
            for (int i = ADB_RSA_BYTES - 1; i >= 0; i--) {
                int diff = (int)r[i] - (int)k->n_be[i] - (int)borrow;
                if (diff < 0) {
                    diff += 256;
                    borrow = 1;
                } else {
                    borrow = 0;
                }
                r[i] = (unsigned char)diff;
            }
        }
    }
    for (int i = 0; i < ADB_RSA_BYTES; i++) {
        struct_buf[8 + ADB_RSA_BYTES + i] = r[ADB_RSA_BYTES - 1 - i];
    }

    /* exponent = 65537 */
    adb_put_le32(struct_buf + 8 + ADB_RSA_BYTES * 2, 65537U);

    size_t b64len = plg_base64(struct_buf, sizeof(struct_buf), k->pubkey_b64, sizeof(k->pubkey_b64) - 20);
    snprintf(k->pubkey_b64 + b64len, sizeof(k->pubkey_b64) - b64len, " harmony-ng@hub");
}

/* Binary key file format:
 *   "HADB" (4) + plen(2) + qlen(2) + dplen(2) + dqlen(2) + iqlen(2) + nlen(2) +
 *   p + q + dp + dq + iq + n_be
 */
PLG_FN int adb_save_key(const char *path, const adb_key_t *k) {
    unsigned char buf[16 + 5 * 140 + ADB_RSA_BYTES];
    size_t off = 0;
    memcpy(buf + off, "HADB", 4); off += 4;
    uint16_t lens[6] = {
        (uint16_t)k->sk.plen, (uint16_t)k->sk.qlen,
        (uint16_t)k->sk.dplen, (uint16_t)k->sk.dqlen,
        (uint16_t)k->sk.iqlen, ADB_RSA_BYTES
    };
    for (int i = 0; i < 6; i++) {
        buf[off++] = (unsigned char)(lens[i] & 0xFFU);
        buf[off++] = (unsigned char)((lens[i] >> 8) & 0xFFU);
    }
    const unsigned char *ptrs[6] = {
        k->sk.p, k->sk.q, k->sk.dp, k->sk.dq, k->sk.iq, k->n_be
    };
    for (int i = 0; i < 6; i++) {
        if (off + lens[i] > sizeof(buf)) return -1;
        memcpy(buf + off, ptrs[i], lens[i]);
        off += lens[i];
    }
    char tmp[264];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    ssize_t w = write(fd, buf, off);
    close(fd);
    if (w != (ssize_t)off || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

PLG_FN int adb_load_key(const char *path, adb_key_t *k) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char buf[16 + 5 * 140 + ADB_RSA_BYTES];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n < 16 || memcmp(buf, "HADB", 4) != 0) return -1;
    uint16_t lens[6];
    size_t off = 4;
    for (int i = 0; i < 6; i++) {
        lens[i] = (uint16_t)(buf[off] | ((uint16_t)buf[off + 1] << 8));
        off += 2;
    }
    size_t total = off;
    for (int i = 0; i < 6; i++) total += lens[i];
    if (total != n || lens[5] != ADB_RSA_BYTES) return -1;

    memset(k, 0, sizeof(*k));
    k->sk.n_bitlen = ADB_RSA_BITS;
    unsigned char *dst = k->kbuf_priv;
    size_t cap = sizeof(k->kbuf_priv);

    if ((size_t)lens[0] + lens[1] + lens[2] + lens[3] + lens[4] > cap) return -1;
    k->sk.p = dst; memcpy(dst, buf + off, lens[0]); k->sk.plen = lens[0]; dst += lens[0]; off += lens[0];
    k->sk.q = dst; memcpy(dst, buf + off, lens[1]); k->sk.qlen = lens[1]; dst += lens[1]; off += lens[1];
    k->sk.dp = dst; memcpy(dst, buf + off, lens[2]); k->sk.dplen = lens[2]; dst += lens[2]; off += lens[2];
    k->sk.dq = dst; memcpy(dst, buf + off, lens[3]); k->sk.dqlen = lens[3]; dst += lens[3]; off += lens[3];
    k->sk.iq = dst; memcpy(dst, buf + off, lens[4]); k->sk.iqlen = lens[4]; off += lens[4];
    memcpy(k->n_be, buf + off, ADB_RSA_BYTES);
    adb_build_pubkey(k);
    return 0;
}

PLG_FN int adb_init_key(const char *path, adb_key_t *k) {
    if (adb_load_key(path, k) == 0) return 0;
    printf("[*] generating 2048-bit ADB RSA key (one-time)...\n");
    br_hmac_drbg_context rng;
    br_prng_seeder seeder = br_prng_seeder_system(NULL);
    if (!seeder) return -1;
    br_hmac_drbg_init(&rng, &br_sha256_vtable, NULL, 0);
    if (!seeder(&rng.vtable)) return -1;

    br_rsa_public_key pk;
    unsigned char kbuf_pub[BR_RSA_KBUF_PUB_SIZE(ADB_RSA_BITS)];
    memset(k, 0, sizeof(*k));
    if (!br_rsa_i31_keygen(&rng.vtable, &k->sk, k->kbuf_priv, &pk, kbuf_pub, ADB_RSA_BITS, 65537)) {
        return -1;
    }
    if (pk.nlen != ADB_RSA_BYTES) return -1;
    memcpy(k->n_be, pk.n, ADB_RSA_BYTES);
    adb_build_pubkey(k);
    if (adb_save_key(path, k) != 0) {
        /* a key that is gone after a restart would need a new pairing each time */
        printf("[-] ADB RSA key not saved in %s\n", path);
        return -1;
    }
    printf("[+] ADB RSA key ready\n");
    return 0;
}

PLG_FN int adb_sign_token(const adb_key_t *k, const unsigned char *token, size_t tok_len,
                          unsigned char sig[ADB_RSA_BYTES]) {
    return br_rsa_i31_pkcs1_sign(BR_HASH_OID_SHA1, token, tok_len, &k->sk, sig) == 1 ? 0 : -1;
}

#endif
