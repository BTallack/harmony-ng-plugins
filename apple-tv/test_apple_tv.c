/* Host self-check for apple-tv:
 * - RFC 7748 X25519 test vector
 * - RFC 8032 Ed25519 test vector (keygen, sign, verify, tamper rejection)
 * - BearSSL ChaCha20-Poly1305 AEAD seal/open + tag tamper rejection
 * - 3072-bit SRP-6a client/server proof exchange (valid PIN + wrong PIN)
 * - TLV8 fragmented (>255B) encode/decode
 * - OPACK encode/decode + nested dict + back-reference lookup
 * - mDNS (_companion-link._tcp.local.) compressed response parser
 * - Command & app alias mapping
 */
#include <assert.h>
#define main apple_tv_main
#include "apple_tv.c"
#undef main

static void test_x25519(void) {
    uint8_t alice_sk[32], alice_pk[32], expect_pk[32];
    assert(hex_decode("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", alice_sk, 32) == 0);
    assert(hex_decode("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", expect_pk, 32) == 0);
    atv_x25519_pub(alice_pk, alice_sk);
    assert(memcmp(alice_pk, expect_pk, 32) == 0);
}

static void test_ed25519(void) {
    uint8_t sk[32], pk[32], expect_pk[32], sig[64], expect_sig[64];
    assert(hex_decode("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", sk, 32) == 0);
    assert(hex_decode("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", expect_pk, 32) == 0);
    assert(hex_decode("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                      "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b", expect_sig, 64) == 0);

    atv_ed25519_pubkey(pk, sk);
    assert(memcmp(pk, expect_pk, 32) == 0);

    atv_ed25519_sign(sig, (const uint8_t *)"", 0, sk, pk);
    assert(memcmp(sig, expect_sig, 64) == 0);
    assert(atv_ed25519_verify(sig, (const uint8_t *)"", 0, pk) == 0);

    /* Non-empty message round-trip and negative checks */
    const uint8_t msg[] = "harmony-ng-apple-tv";
    atv_ed25519_sign(sig, msg, sizeof(msg) - 1, sk, pk);
    assert(atv_ed25519_verify(sig, msg, sizeof(msg) - 1, pk) == 0);
    sig[10] ^= 0x01;
    assert(atv_ed25519_verify(sig, msg, sizeof(msg) - 1, pk) != 0);
    sig[10] ^= 0x01;
    uint8_t bad_msg[] = "harmony-ng-apple-tw";
    assert(atv_ed25519_verify(sig, bad_msg, sizeof(bad_msg) - 1, pk) != 0);
}

static void test_aead(void) {
    uint8_t key[32], nonce[12], aad[4] = {0x08, 0x00, 0x00, 0x1B};
    memset(key, 0xA5, sizeof(key));
    nonce_from_u64(nonce, 7);
    const uint8_t pt[] = "CompanionOPACK";
    uint8_t ct[sizeof(pt)], tag[16], dec[sizeof(pt)];
    atv_aead_seal(key, nonce, aad, sizeof(aad), pt, sizeof(pt), ct, tag);
    assert(atv_aead_open(key, nonce, aad, sizeof(aad), ct, sizeof(pt), tag, dec) == 0);
    assert(memcmp(dec, pt, sizeof(pt)) == 0);
    tag[0] ^= 0x80;
    assert(atv_aead_open(key, nonce, aad, sizeof(aad), ct, sizeof(pt), tag, dec) != 0);
}

static void test_srp(void) {
    srp_init();
    uint8_t salt[16];
    for (int i = 0; i < 16; i++) salt[i] = (uint8_t)(0x10 + i);

    /* Server computes x, v = g^x mod N, b, B = (k*v + g^b) mod N */
    br_sha512_context sc;
    uint8_t up[64], xh[64];
    br_sha512_init(&sc);
    br_sha512_update(&sc, "Pair-Setup:1234", 15);
    br_sha512_out(&sc, up);
    br_sha512_init(&sc);
    br_sha512_update(&sc, salt, 16);
    br_sha512_update(&sc, up, 64);
    br_sha512_out(&sc, xh);

    srp_bn_t bn_g, bn_x, bn_v, bn_b, bn_gb, bn_k, bn_kv, bn_B;
    srp_bn_zero(&bn_g); bn_g.w[0] = 5;
    srp_bn_from_be(&bn_x, xh, 64);
    srp_mod_exp(&bn_v, &bn_g, &bn_x);

    uint8_t b_priv[32];
    for (int i = 0; i < 32; i++) b_priv[i] = (uint8_t)(0x21 + i);
    srp_bn_from_be(&bn_b, b_priv, 32);
    srp_mod_exp(&bn_gb, &bn_g, &bn_b);

    uint8_t g_pad[SRP_BYTES], kh[64];
    memset(g_pad, 0, sizeof(g_pad));
    g_pad[SRP_BYTES - 1] = 5;
    br_sha512_init(&sc);
    br_sha512_update(&sc, s_srp_n_bytes, SRP_BYTES);
    br_sha512_update(&sc, g_pad, SRP_BYTES);
    br_sha512_out(&sc, kh);
    srp_bn_from_be(&bn_k, kh, 64);
    srp_mod_mul(&bn_kv, &bn_k, &bn_v);
    srp_bn_mod_add(&bn_B, &bn_kv, &bn_gb);

    uint8_t B_bytes[SRP_BYTES];
    srp_bn_to_be(&bn_B, B_bytes);

    atv_srp_client_t cli;
    memset(&cli, 0, sizeof(cli));
    for (int i = 0; i < 32; i++) cli.a_priv[i] = (uint8_t)(0x41 + i);
    assert(atv_srp_client_step(&cli, salt, 16, B_bytes, SRP_BYTES, "Pair-Setup", "1234") == 0);

    /* Server computes S = (A * v^u)^b mod N and K = H(S) */
    uint8_t uh[64];
    br_sha512_init(&sc);
    br_sha512_update(&sc, cli.A, SRP_BYTES);
    br_sha512_update(&sc, B_bytes, SRP_BYTES);
    br_sha512_out(&sc, uh);
    srp_bn_t bn_A, bn_u, bn_vu, bn_base, bn_S;
    srp_bn_from_be(&bn_A, cli.A, SRP_BYTES);
    srp_bn_from_be(&bn_u, uh, 64);
    srp_mod_exp(&bn_vu, &bn_v, &bn_u);
    srp_mod_mul(&bn_base, &bn_A, &bn_vu);
    srp_mod_exp(&bn_S, &bn_base, &bn_b);

    uint8_t srv_S[SRP_BYTES], srv_K[64];
    srp_bn_to_be(&bn_S, srv_S);
    atv_sha512(srv_S, SRP_BYTES, srv_K);
    assert(memcmp(srv_K, cli.K, 64) == 0);

    /* Wrong PIN produces different M1 / K; zero B is rejected */
    atv_srp_client_t bad_cli;
    memset(&bad_cli, 0, sizeof(bad_cli));
    memcpy(bad_cli.a_priv, cli.a_priv, 32);
    assert(atv_srp_client_step(&bad_cli, salt, 16, B_bytes, SRP_BYTES, "Pair-Setup", "9999") == 0);
    assert(memcmp(bad_cli.M1, cli.M1, 64) != 0);

    uint8_t zero_B[SRP_BYTES];
    memset(zero_B, 0, sizeof(zero_B));
    assert(atv_srp_client_step(&bad_cli, salt, 16, zero_B, SRP_BYTES, "Pair-Setup", "1234") != 0);
}

static void test_tlv_and_opack(void) {
    uint8_t big[384], got[400];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (uint8_t)(i & 0xFF);
    tlv_buf_t tlv;
    tlv_init(&tlv);
    assert(tlv_add_u8(&tlv, TLV_STATE, 3) == 0);
    assert(tlv_add(&tlv, TLV_PUBLIC_KEY, big, sizeof(big)) == 0);
    uint8_t st = 0;
    assert(tlv_get(tlv.buf, tlv.len, TLV_STATE, &st, 1) == 1 && st == 3);
    assert(tlv_get(tlv.buf, tlv.len, TLV_PUBLIC_KEY, got, sizeof(got)) == 384);
    assert(memcmp(got, big, 384) == 0);

    opack_buf_t op;
    opack_init(&op);
    assert(opack_dict_start(&op, 4) == 0);
    assert(opack_str(&op, "_i") == 0);
    assert(opack_str(&op, "_hidC") == 0);
    assert(opack_str(&op, "_t") == 0);
    assert(opack_int(&op, COMP_MSG_REQUEST) == 0);
    assert(opack_str(&op, "_x") == 0);
    assert(opack_int(&op, 0x12345678LL) == 0);
    assert(opack_str(&op, "_c") == 0);
    assert(opack_dict_start(&op, 2) == 0);
    assert(opack_str(&op, "_hidC") == 0);
    assert(opack_int(&op, HID_SELECT) == 0);
    assert(opack_str(&op, "_sid") == 0);
    assert(opack_int(&op, 0x1122334455667788LL) == 0);

    opack_doc_t doc;
    int root = opack_parse(&doc, op.buf, op.len);
    assert(root >= 0);
    const opack_node_t *ni = opack_dict_get(&doc, root, "_i");
    assert(ni && ni->type == OPACK_STR && ni->len == 5 && memcmp(ni->ptr, "_hidC", 5) == 0);
    const opack_node_t *nx = opack_dict_get(&doc, root, "_x");
    assert(nx && nx->type == OPACK_INT && nx->ival == 0x12345678LL);
    int cidx = opack_dict_get_idx(&doc, root, "_c");
    const opack_node_t *nsid = opack_dict_get(&doc, cidx, "_sid");
    assert(nsid && nsid->type == OPACK_INT && (uint64_t)nsid->ival == 0x1122334455667788ULL);

    /* Back-reference test: {"a":"hello","b":ref("hello")} -> E2 41 'a' 45 "hello" 41 'b' A2 */
    const uint8_t backref[] = {
        0xE2, 0x41, 'a', 0x45, 'h', 'e', 'l', 'l', 'o', 0x41, 'b', 0xA2
    };
    root = opack_parse(&doc, backref, sizeof(backref));
    assert(root >= 0);
    const opack_node_t *nb = opack_dict_get(&doc, root, "b");
    assert(nb && nb->type == OPACK_STR && nb->len == 5 && memcmp(nb->ptr, "hello", 5) == 0);
}

static void test_mdns_and_maps(void) {
    /* Minimal mDNS reply: SRV (_companion-link._tcp.local -> atv.local:49155) + A (atv.local -> 192.168.1.50) */
    static const uint8_t pkt[] = {
        0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
        /* Answer 1: living._companion-link._tcp.local SRV port 49155 target atv.local */
        6, 'l','i','v','i','n','g',
        15, '_','c','o','m','p','a','n','i','o','n','-','l','i','n','k',
        4, '_','t','c','p',
        5, 'l','o','c','a','l', 0,
        0x00, 33, 0x00, 0x01, 0x00, 0x00, 0x00, 120,
        0x00, 12, /* rdlen: 6 + 4 + 2 */
        0x00, 0x00, 0x00, 0x00, 0xC0, 0x03, /* prio=0, weight=0, port=49155 */
        3, 'a','t','v', 0xC0, 0x28, /* atv.local (ptr to offset 40 = 0x28: 5 'l' 'o' 'c' 'a' 'l' 0) */
        /* Answer 2: atv.local A 192.168.1.50 */
        3, 'a','t','v', 0xC0, 0x28,
        0x00, 1, 0x00, 0x01, 0x00, 0x00, 0x00, 120,
        0x00, 4, 192, 168, 1, 50
    };
    struct in_addr ip;
    assert(inet_pton(AF_INET, "192.168.1.50", &ip) == 1);
    assert(atv_mdns_parse_reply(pkt, sizeof(pkt), ip.s_addr, "192.168.1.50", 0) == 49155);
    assert(atv_mdns_parse_reply(pkt, sizeof(pkt), 0, "atv.local", 0) == 49155);
    assert(atv_mdns_parse_reply(pkt, sizeof(pkt), 0, "other.local", 0) == 0);

    /* The SRV alone (no A record), as a direct unicast reply may carry: accepted only when it
     * came from the Apple TV's address */
    uint8_t srv_only[sizeof(pkt) - 19];
    memcpy(srv_only, pkt, sizeof(srv_only));
    srv_only[7] = 1; /* ANCOUNT */
    assert(atv_mdns_parse_reply(srv_only, sizeof(srv_only), ip.s_addr, "192.168.1.50", 0) == 0);
    assert(atv_mdns_parse_reply(srv_only, sizeof(srv_only), ip.s_addr, "192.168.1.50", 1) == 49155);

    assert(atv_map_command("DirectionUp") == HID_UP);
    assert(atv_map_command("Select") == HID_SELECT);
    assert(atv_map_command("PlayPause") == HID_PLAY_PAUSE);
    assert(atv_map_command("Siri") == HID_SIRI);
    assert(atv_map_command("Guide") == HID_GUIDE);
    assert(atv_map_command("FastForward") == HID_UNKNOWN);
    assert(atv_map_command("Nonexistent") == HID_UNKNOWN);
    assert(atv_map_media("FastForward") && atv_map_media("FastForward")->mcc == MCC_SKIP_BY &&
           atv_map_media("FastForward")->skip_s == 10);
    assert(atv_map_command("Rewind") == HID_UNKNOWN);
    assert(atv_map_media("Rewind") && atv_map_media("Rewind")->mcc == MCC_SKIP_BY &&
           atv_map_media("Rewind")->skip_s == -10);
    assert(atv_map_command("Next") == HID_UNKNOWN);
    assert(atv_map_media("Next") && atv_map_media("Next")->mcc == MCC_NEXT_TRACK);
    assert(atv_map_command("Previous") == HID_UNKNOWN);
    assert(atv_map_media("Previous") && atv_map_media("Previous")->mcc == MCC_PREVIOUS_TRACK);
    assert(atv_map_command("Fwd") == HID_UNKNOWN);
    assert(atv_map_media("Fwd") && atv_map_media("Fwd")->mcc == MCC_SKIP_BY &&
           atv_map_media("Fwd")->skip_s == 10);
    assert(atv_map_command("Rev") == HID_UNKNOWN);
    assert(atv_map_media("Rev") && atv_map_media("Rev")->mcc == MCC_SKIP_BY &&
           atv_map_media("Rev")->skip_s == -10);
    assert(atv_map_command("Prev") == HID_UNKNOWN);
    assert(atv_map_media("Prev") && atv_map_media("Prev")->mcc == MCC_PREVIOUS_TRACK);
    assert(atv_map_command("PageUp") == HID_UNKNOWN);
    assert(atv_map_command("Mute") == HID_MUTE);
    assert(atv_map_command("PageDown") == HID_UNKNOWN);
    assert(atv_map_command("ControlCenter") == HID_CONTROL_CENTER);

    assert(strcmp(atv_resolve_app("netflix"), "com.netflix.Netflix") == 0);
    assert(strcmp(atv_resolve_app("YouTube"), "com.google.ios.youtube") == 0);
    assert(strcmp(atv_resolve_app("com.custom.app"), "com.custom.app") == 0);
    assert(atv_resolve_app("unknown") == NULL);
}

int main(void) {
    test_x25519();
    test_ed25519();
    test_aead();
    test_srp();
    test_tlv_and_opack();
    test_mdns_and_maps();
    printf("[+] apple-tv self-check passed\n");
    return 0;
}
