/* Test client for ocf_dtls.h against a real soundbar, on a Mac or Linux PC: handshake, GET the
 * audio resource, toggle mute, read it back, then restore it. Prints no credential material.
 *
 *   cc -O2 -Wall -I.. -I$BEARSSL/inc sb_probe.c $BEARSSL/build/libbearssl.a -o sb_probe
 *   ./sb_probe <host> <port> <credentials.json> [source port] [path ...]
 *
 * credentials.json: {"identity": "<OCF UUID>", "psk": "<32 or 64 hex digits>"}.
 * With paths, it only GETs each one (no mute toggle). */
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include "ocf_dtls.h"

#define TIMEOUT_MS 8000

/* Hex digits of a JSON string field into out; dashes, colons and spaces are skipped */
static size_t cred_hex(const char *json, const char *key, unsigned char *out, size_t cap) {
    char pat[32];
    const char *s;
    size_t n = 0;
    int hi = -1;
    snprintf(pat, sizeof pat, "\"%s\"", key);
    if (!(s = strstr(json, pat)) || !(s = strchr(s + strlen(pat), '"'))) return 0;
    for (s++; *s && *s != '"'; s++) {
        int v = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10
              : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
        if (v < 0) {
            if (*s == '-' || *s == ':' || *s == ' ') continue;
            return 0;   /* shortcut: hex only; add base64 if a device's PSK ever comes that way */
        }
        if (hi < 0) { hi = v; continue; }
        if (n == cap) return 0;
        out[n++] = (unsigned char)(hi << 4 | v);
        hi = -1;
    }
    return hi < 0 ? n : 0;
}

static void cbor_print(const unsigned char **p, const unsigned char *end, int depth) {
    uint64_t v, i;
    const unsigned char *s = *p;
    int mt = ocf_cbor_head(p, end, &v);
    if (mt < 0 || depth > 8) { printf("?"); *p = end; return; }
    switch (mt) {
    case 0: printf("%llu", (unsigned long long)v); break;
    case 1: printf("-%llu", (unsigned long long)v + 1); break;
    case 2: case 3:
        if ((uint64_t)(end - *p) < v) { *p = end; return; }
        if (mt == 3) printf("\"%.*s\"", (int)v, (const char *)*p);
        else printf("h'%d bytes'", (int)v);
        *p += v;
        break;
    case 4: case 5:
        printf(mt == 4 ? "[" : "{");
        for (i = 0; v == OCF_CBOR_INDEF ? *p < end && **p != 0xFF : i < v; i++) {
            if (i) printf(", ");
            cbor_print(p, end, depth + 1);
            if (mt == 5) { printf(": "); cbor_print(p, end, depth + 1); }
        }
        if (v == OCF_CBOR_INDEF && *p < end) (*p)++;
        printf(mt == 4 ? "]" : "}");
        break;
    case 6: cbor_print(p, end, depth + 1); break;
    default:
        printf(*s == 0xF5 ? "true" : *s == 0xF4 ? "false" : *s == 0xF6 ? "null" : "simple(%u)", (unsigned)(*s & 31));
    }
}

static int get(ocf_t *c, const char *path, unsigned char *buf, size_t cap, size_t *len) {
    const unsigned char *p = buf;
    int code = ocf_request(c, path, NULL, 0, buf, cap, len, TIMEOUT_MS);
    printf("GET %s -> ", path);
    if (code < 0) { printf("failed: %s\n", c->err); return -1; }
    printf("%d.%02d ", code >> 5, code & 31);
    cbor_print(&p, buf + *len, 0);
    printf("\n");
    return code;
}

static int set_mute(ocf_t *c, int mute) {
    unsigned char body[32], out[256];
    size_t n = ocf_cbor_map_bool(body, "mute", mute), olen;
    int code = ocf_request(c, "/sec/networkaudio/audio", body, n, out, sizeof out, &olen, TIMEOUT_MS);
    printf("POST /sec/networkaudio/audio {\"mute\": %s} -> ", mute ? "true" : "false");
    if (code < 0) printf("failed: %s\n", c->err);
    else printf("%d.%02d\n", code >> 5, code & 31);
    return code;
}

/* Record layer round trip and CBOR encode/decode, before touching the network */
static void self_check(void) {
    ocf_t c;
    unsigned char key[16] = {1, 2, 3}, rec[256], msg[40], b[64];
    size_t n, i;
    long pl;
    memset(&c, 0, sizeof c);
    br_hmac_drbg_init(&c.rng, &br_sha256_vtable, "seed", 4);
    memset(c.cmac, 7, 32);
    memset(c.smac, 7, 32);
    br_aes_ct_cbcenc_init(&c.enc, key, 16);
    br_aes_ct_cbcdec_init(&c.dec, key, 16);
    c.epoch = 1;
    for (i = 0; i < sizeof msg; i++) {   /* every padding length */
        memset(msg, (int)i, i);
        n = ocf_record(&c, rec, 23, msg, i);
        assert(n == 13 + (size_t)(rec[11] << 8 | rec[12]));
        pl = ocf_unprotect(&c, rec, rec + 13, n - 13);
        assert(pl == (long)i && !memcmp(rec + 29, msg, i));
        rec[n - 1] ^= 1;   /* a damaged record must fail */
        assert(ocf_unprotect(&c, rec, rec + 13, n - 13) < 0);
    }
    n = ocf_record(&c, rec, 23, msg, 5);
    rec[20] ^= 1;   /* a flipped ciphertext bit fails the MAC */
    assert(ocf_unprotect(&c, rec, rec + 13, n - 13) < 0);

    n = ocf_cbor_map_uint(b, "volume", 300);
    assert(ocf_cbor_uint(ocf_cbor_get(b, n, "volume"), b + n) == 300);
    n = ocf_cbor_map_bool(b, "mute", 1);
    assert(ocf_cbor_bool(ocf_cbor_get(b, n, "mute")) == 1 && !ocf_cbor_get(b, n, "mut"));
    {   /* indefinite map, as the device sends: {_ "rt": [_ "x"], "volume": 11} */
        static const unsigned char d[] = {0xBF, 0x62, 'r', 't', 0x9F, 0x61, 'x', 0xFF,
                                          0x66, 'v', 'o', 'l', 'u', 'm', 'e', 0x0B, 0xFF};
        assert(ocf_cbor_uint(ocf_cbor_get(d, sizeof d, "volume"), d + sizeof d) == 11);
        assert(!ocf_cbor_get(d, sizeof d, "mute"));
    }
    for (i = 0; i < 64; i++) {   /* the replay window */
        assert(!ocf_replayed(&c, i * 3));
        ocf_accept(&c, i * 3);
        assert(ocf_replayed(&c, i * 3));
    }
    assert(ocf_replayed(&c, 0) && !ocf_replayed(&c, 1000));
}

int main(int argc, char **argv) {
    unsigned char id[64], psk[32], buf[1024];
    char json[1024];
    size_t idlen, psklen, len, jn;
    const char *audio = "/sec/networkaudio/audio";
    FILE *f;
    ocf_t c;
    int port, src = 0, mute, rc = 1, i, first = 4;
    uint64_t t0;

    if (argc < 4) {
        fprintf(stderr, "usage: %s <host> <port> <credentials.json> [source port] [path ...]\n", argv[0]);
        return 2;
    }
    self_check();
    port = atoi(argv[2]);
    if (argc > 4 && argv[4][0] != '/') { src = atoi(argv[4]); first = 5; }
    if (!(f = fopen(argv[3], "r"))) { perror("credentials"); return 2; }
    jn = fread(json, 1, sizeof json - 1, f);
    fclose(f);
    json[jn] = 0;
    idlen = cred_hex(json, "identity", id, sizeof id);
    psklen = cred_hex(json, "psk", psk, sizeof psk);
    memset(json, 0, sizeof json);
    if (idlen != 16 || (psklen != 16 && psklen != 32)) {
        fprintf(stderr, "credentials: identity must be a UUID (16 bytes), psk 16 or 32 hex bytes\n");
        return 2;
    }

    t0 = ocf_ms();
    if (ocf_connect(&c, argv[1], port, src, id, idlen, psk, psklen, TIMEOUT_MS)) {
        fprintf(stderr, "handshake failed: %s\n", c.err);
        return 1;
    }
    memset(psk, 0, sizeof psk);
    printf("handshake OK in %llu ms\n", (unsigned long long)(ocf_ms() - t0));

    if (argc > first) {   /* just GET the paths given */
        for (i = first, rc = 0; i < argc; i++)
            if (get(&c, argv[i], buf, sizeof buf, &len) < 0) rc = 1;
        ocf_close(&c);
        return rc;
    }

    if (get(&c, audio, buf, sizeof buf, &len) != 0x45) goto out;
    mute = ocf_cbor_bool(ocf_cbor_get(buf, len, "mute"));
    if (mute < 0) { printf("no mute value\n"); goto out; }
    if (set_mute(&c, !mute) < 0) goto out;
    if (get(&c, audio, buf, sizeof buf, &len) == 0x45 && ocf_cbor_bool(ocf_cbor_get(buf, len, "mute")) == !mute)
        rc = 0;
    else
        printf("mute did not change\n");
    if (set_mute(&c, mute) < 0) rc = 1;   /* leave it as we found it */
    if (get(&c, audio, buf, sizeof buf, &len) != 0x45 || ocf_cbor_bool(ocf_cbor_get(buf, len, "mute")) != mute) {
        printf("mute was not restored\n");
        rc = 1;
    }
out:
    ocf_close(&c);
    printf(rc ? "FAILED\n" : "OK: mute toggled and restored\n");
    return rc;
}
