/* Test client for ocf_dtls.h and soundbar.h against a real soundbar, on a Mac or Linux PC.
 * Reads only, unless given --write. Prints no credential material.
 *
 *   cc -O2 -Wall -I.. -I$BEARSSL/inc sb_probe.c $BEARSSL/build/libbearssl.a -o sb_probe
 *   ./sb_probe   (prints usage)
 *
 * credentials.json: {"identity": "<OCF UUID>", "psk": "<32 or 64 hex digits>"}.
 * test_encoding.py checks --encode against smartthings-local's own CoAP and CBOR encoders. */
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include "soundbar.h"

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

static void usage(const char *me) {
    fprintf(stderr,
        "usage: %s <host> <port> <credentials.json> [-s source port] [path ...]\n"
        "         GET the paths (default: every soundbar resource); reads only\n"
        "       %s <host> <port> <credentials.json> [-s source port] --write <command> <value>\n"
        "         power on|off, mute on|off, volume 0-100|+N|-N, input <mode>, soundmode <mode>\n"
        "       %s --encode <command> <value>\n"
        "         print the CoAP request in hex; no network, no credentials\n", me, me, me);
}

int main(int argc, char **argv) {
    static const char *const all[] = {"/oic/p", SB_SWITCH, SB_AUDIO, SB_MODE, SB_SOUNDMODE, NULL};
    unsigned char id[64], psk[32], buf[1024];
    char json[1024];
    size_t idlen, psklen, len, jn, i;
    const char *cmd = NULL, *arg = NULL;
    sb_write_t w;
    FILE *f;
    ocf_t c;
    int port, src = 0, rc = 0, a = 4, step = 0;
    uint64_t t0;

    self_check();
    if (argc == 4 && !strcmp(argv[1], "--encode")) {
        unsigned char m[600];
        memset(&c, 0, sizeof c);
        if (sb_write(&w, argv[2], argv[3])) { fprintf(stderr, "unknown command or value\n"); return 2; }
        len = ocf_coap_build(&c, m, w.path, w.body, w.len);
        for (i = 0; i < len; i++) printf("%02x", m[i]);
        printf("\n");
        return 0;
    }
    if (argc < 4) { usage(argv[0]); return 2; }
    port = atoi(argv[2]);
    if (argc > a + 1 && !strcmp(argv[a], "-s")) { src = atoi(argv[a + 1]); a += 2; }
    if (argc > a && !strcmp(argv[a], "--write")) {
        if (argc != a + 3) { usage(argv[0]); return 2; }
        cmd = argv[a + 1];
        arg = argv[a + 2];
        if (!strcmp(cmd, "volume") && (arg[0] == '+' || arg[0] == '-')) step = atoi(arg);
        if (!step && sb_write(&w, cmd, arg)) { fprintf(stderr, "unknown command or value\n"); return 2; }
    }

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

    if (cmd) {
        int vol = -1;
        t0 = ocf_ms();
        if (step ? sb_volume_step(&c, step, &vol, TIMEOUT_MS) : sb_send(&c, &w, TIMEOUT_MS)) {
            printf("%s %s failed: %s\n", cmd, arg, c.err);
            rc = 1;
        } else {
            printf("%s %s OK in %llu ms\n", cmd, arg, (unsigned long long)(ocf_ms() - t0));
            if (get(&c, step ? SB_AUDIO : w.path, buf, sizeof buf, &len) < 0) rc = 1;
        }
    } else if (argc > a) {
        for (; a < argc; a++)
            if (get(&c, argv[a], buf, sizeof buf, &len) < 0) rc = 1;
    } else {
        for (i = 0; all[i]; i++)
            if (get(&c, all[i], buf, sizeof buf, &len) < 0) rc = 1;
    }
    ocf_close(&c);
    return rc;
}
