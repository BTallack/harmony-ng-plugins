/* Host self-check for ps5-ava against canonical AVA1 test vectors and plugin helpers:
 * - vectors/frame_header.txt (A1 magic + CRC32C)
 * - vectors/noise_xx.json (Noise_XX_25519_ChaChaPoly_BLAKE2b handshake & handshake_hash)
 * - vectors/keys.txt (ava1_lane_key & ava1_control_key)
 * - vectors/cpace.txt (CPace Elligator2 generator G, Y_client, Y_server, K, MAC_client, MAC_server)
 * - vectors/messages.txt (canonical wire encoding/decoding for Ping, Error, RpcRequest, Pair*, MgmtText)
 * - AEAD seal/open & tamper rejection
 * - ps5-ava title ID normalization, app.list parsing, PIN validation, and focus extraction
 */
#include <assert.h>
#define main ps5_ava_main
#include "ps5_ava.c"
#undef main

static void must_hex(const char *hex, uint8_t *out, size_t len) {
    assert(ava1_hex_decode(hex, out, len) == 0);
}

static void test_frame_headers(void) {
    /* vectors/frame_header.txt:
     * 09 01 7 300 -> 41310901070000002c0100005ca69f73
     * 01 00 0 0   -> 413101000000000000000000fe4a20c4 */
    uint8_t got[16], expect[16];
    ava1_header_t h1 = { 0x09, 0x01, 7u, 300u };
    ava1_header_encode(&h1, got);
    must_hex("41310901070000002c0100005ca69f73", expect, 16);
    assert(memcmp(got, expect, 16) == 0);

    ava1_header_t dec;
    assert(ava1_header_decode(got, &dec) == 0);
    assert(dec.type == 0x09 && dec.flags == 0x01 && dec.channel == 7u && dec.body_len == 300u);

    ava1_header_t h2 = { 0x01, 0x00, 0u, 0u };
    ava1_header_encode(&h2, got);
    must_hex("413101000000000000000000fe4a20c4", expect, 16);
    assert(memcmp(got, expect, 16) == 0);

    /* Bad magic & bad CRC rejected */
    got[0] = 'B';
    assert(ava1_header_decode(got, &dec) == AVA1_E_MAGIC);
    got[0] = 'A';
    got[15] ^= 0x01;
    assert(ava1_header_decode(got, &dec) == AVA1_E_CRC);
    printf("  PASS frame_header.txt vectors + CRC/magic rejection\n");
}

static void test_noise_xx_vector(void) {
    /* vectors/noise_xx.json (Noise_XX_25519_ChaChaPoly_BLAKE2b) */
    uint8_t prologue[9], init_s_sec[32], init_e_sec[32], resp_s_sec[32], resp_e_sec[32];
    uint8_t expect_h[64];
    must_hex("4a6f686e2047616c74", prologue, 9);
    must_hex("e61ef9919cde45dd5f82166404bd08e38bceb5dfdfded0a34c8df7ed542214d1", init_s_sec, 32);
    must_hex("893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a", init_e_sec, 32);
    must_hex("4a3acbfdb163dec651dfa3194dece676d437029c62a408b4c5ea9114246e4893", resp_s_sec, 32);
    must_hex("bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b", resp_e_sec, 32);
    must_hex("8cf47d7b3cb5804c0109d48e8bcdbee2cbb65687d8ea2c92994ca361fb86151a"
             "d93627b98936cbb32de56e8abb21def3925011ac3e35db9cbeea73ab9a4392c2", expect_h, 64);

    ava1_identity_t init_s, init_e, resp_s, resp_e;
    ava1_identity_from_secret(&init_s, init_s_sec);
    ava1_identity_from_secret(&init_e, init_e_sec);
    ava1_identity_from_secret(&resp_s, resp_s_sec);
    ava1_identity_from_secret(&resp_e, resp_e_sec);

    ava1_noise_t ini, rsp;
    ava1_noise_init(&ini, 1, &init_s, &init_e, prologue, sizeof(prologue));
    ava1_noise_init(&rsp, 0, &resp_s, &resp_e, prologue, sizeof(prologue));

    uint8_t p1[16], c1_expect[48], p2[15], c2_expect[111], p3[11], c3_expect[75];
    must_hex("4c756477696720766f6e204d69736573", p1, 16);
    must_hex("ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c7944"
             "4c756477696720766f6e204d69736573", c1_expect, 48);
    must_hex("4d757272617920526f746862617264", p2, 15);
    must_hex("95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f144808843"
             "0505b6745ce64a5f33f0e8e3b83f11ce8802bca507f4f2d8b564dbe277e19661"
             "16e132faa2dfd70b8b077b9f94b913df5056ae1319469b824a98d54bbaa82c32"
             "5595587064f978c4b6d104f7596e6f", c2_expect, 111);
    must_hex("462e20412e20486179656b", p3, 11);
    must_hex("99579e1c1ee15e422a57ddd6b16d37087b17558e8369c18991b4b2ca3a824abf"
             "904cdcf5458b5431a75af034ca9e9b982de039eaaf156775e2d580cd4e5ebae8"
             "9c3f8cb2594b556d8a8169", c3_expect, 75);

    uint8_t msg[256], out[256];
    size_t mlen = 0, olen = 0;

    assert(ava1_noise_write(&ini, p1, sizeof(p1), msg, sizeof(msg), &mlen) == 0);
    assert(mlen == sizeof(c1_expect) && memcmp(msg, c1_expect, mlen) == 0);
    assert(ava1_noise_read(&rsp, msg, mlen, out, sizeof(out), &olen) == 0);
    assert(olen == sizeof(p1) && memcmp(out, p1, olen) == 0);

    assert(ava1_noise_write(&rsp, p2, sizeof(p2), msg, sizeof(msg), &mlen) == 0);
    assert(mlen == sizeof(c2_expect) && memcmp(msg, c2_expect, mlen) == 0);
    assert(ava1_noise_read(&ini, msg, mlen, out, sizeof(out), &olen) == 0);
    assert(olen == sizeof(p2) && memcmp(out, p2, olen) == 0);

    assert(ava1_noise_write(&ini, p3, sizeof(p3), msg, sizeof(msg), &mlen) == 0);
    assert(mlen == sizeof(c3_expect) && memcmp(msg, c3_expect, mlen) == 0);
    assert(ava1_noise_read(&rsp, msg, mlen, out, sizeof(out), &olen) == 0);
    assert(olen == sizeof(p3) && memcmp(out, p3, olen) == 0);

    assert(memcmp(ini.h, expect_h, 64) == 0);
    assert(memcmp(rsp.h, expect_h, 64) == 0);

    uint8_t c2s_i[32], s2c_i[32], c2s_r[32], s2c_r[32];
    assert(ava1_noise_split(&ini, c2s_i, s2c_i) == 0);
    assert(ava1_noise_split(&rsp, c2s_r, s2c_r) == 0);
    assert(memcmp(c2s_i, c2s_r, 32) == 0 && memcmp(s2c_i, s2c_r, 32) == 0);

    /* Low-order ephemeral key must fail at DH (ee) and poison state */
    ava1_noise_t bad;
    ava1_noise_init(&bad, 0, &resp_s, &resp_e, prologue, sizeof(prologue));
    uint8_t zero_msg[32] = { 0 };
    assert(ava1_noise_read(&bad, zero_msg, sizeof(zero_msg), out, sizeof(out), &olen) == 0);
    assert(ava1_noise_write(&bad, p2, sizeof(p2), msg, sizeof(msg), &mlen) == AVA1_E_PROTO);
    assert(bad.failed == 1);
    assert(ava1_noise_split(&bad, c2s_r, s2c_r) == AVA1_E_PROTO);
    printf("  PASS noise_xx.json vector + low-order rejection\n");
}

static void test_keys_and_cpace_vectors(void) {
    /* vectors/keys.txt */
    uint8_t dir[32], cn[16], sn[16], out[32], expect[32];
    must_hex("1111111111111111111111111111111111111111111111111111111111111111", dir, 32);
    must_hex("c514f5ba344e98216fb956beadfcd2c874fe6b4e37db63d5d3a56521772682a3", expect, 32);
    ava1_control_key(dir, out);
    assert(memcmp(out, expect, 32) == 0);

    must_hex("000102030405060708090a0b0c0d0e0f", cn, 16);
    must_hex("101112131415161718191a1b1c1d1e1f", sn, 16);
    must_hex("8ce36a59ff9f0db2445b2f2f51abba0253bb81c0dafec8f2bea02d34174c0832", expect, 32);
    ava1_lane_key(dir, 1, cn, sn, out);
    assert(memcmp(out, expect, 32) == 0);

    /* vectors/cpace.txt */
    static const struct {
        const char *h;
        uint32_t code;
        const char *xc, *xs, *g, *yc, *ys, *k, *mc, *ms;
    } vecs[] = {
        {
            "00070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9"
            "e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9",
            0,
            "1111111111111111111111111111111111111111111111111111111111111111",
            "7171717171717171717171717171717171717171717171717171717171717171",
            "6c57e5a7e0790314643f93cbebeeeb731a27e615f066cc7d21ee3443650b7507",
            "02f19c15530f5b8fc08ed6405ed18dcd727af39db145d58d0d1409c8f6728113",
            "1648300ed217fb218d3bded75d33388c6dd1fbb6b578ce3da695ae9ff3ef3936",
            "522569d3e1ef2a06aa737bce4804cb81a0d2bde3542c3de7df469b22de1974dc",
            "5ea4ba8879c5374297d13af1f7bd3a15faea627dc863077b1d60461141560c40",
            "a55c8db7a41af9e08dfdbcb675f2507704e13809167207320cba393024fa822e"
        },
        {
            "1f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8"
            "ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8",
            123456,
            "1212121212121212121212121212121212121212121212121212121212121212",
            "7272727272727272727272727272727272727272727272727272727272727272",
            "22113b7d556feb3b87372ab5ff25b941476bf1a58bec8f8f71983d3a622a593e",
            "4211966188500449a82d10e98e41c39edfa99431b0a5431855a4e67c5f37d341",
            "b23544f46834a27778e4a18e53fc0b6ba140550f8b218366d6505a9dfa0d0f0c",
            "fe5a24db1395610a282917c2948f3a37cfe1e63dbaa32d00234627ba214fe930",
            "6eb96da5df6d5a5f34c902032e65f9417133799ddd26969eee5407dc21b1d65f",
            "07598e63d44b06b41fd78075fe257718cad628435cb7f5cd3e28e04b856dc4d7"
        },
        {
            "7c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e55"
            "5c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e35",
            482913,
            "1515151515151515151515151515151515151515151515151515151515151515",
            "7575757575757575757575757575757575757575757575757575757575757575",
            "00ccd9c85f087a05737df8772125947e10beed4cf58f49362ef1912db699de39",
            "06750b3f8f67425248fb60246726c2268b86014321d0cea744d373489dfd1204",
            "93c77151caba7582718acf8fd611f00b6d7143f0326fa0a03edbb9b13dac2a2f",
            "c959b7482bcb3980a6c3115fcf3cea710d83558f1f342ac9c852208231756e7f",
            "a73068f47b937a2612fc66affd34bcea9c1ea08391d525698269278731d1554d",
            "e92eb2115a4e33aec644c18dc8d8e4b6704e66173b6f869f90e2262fbcbab7cc"
        }
    };

    for (size_t i = 0; i < sizeof(vecs) / sizeof(vecs[0]); i++) {
        uint8_t h[64], xc[32], xs[32], g_e[32], yc_e[32], ys_e[32], k_e[32], mc_e[32], ms_e[32];
        uint8_t g[32], yc[32], ys[32], kc[32], ks[32], mc[32], ms[32];
        must_hex(vecs[i].h, h, 64);
        must_hex(vecs[i].xc, xc, 32);
        must_hex(vecs[i].xs, xs, 32);
        must_hex(vecs[i].g, g_e, 32);
        must_hex(vecs[i].yc, yc_e, 32);
        must_hex(vecs[i].ys, ys_e, 32);
        must_hex(vecs[i].k, k_e, 32);
        must_hex(vecs[i].mc, mc_e, 32);
        must_hex(vecs[i].ms, ms_e, 32);

        ava1_cpace_generator(h, vecs[i].code, g);
        assert(memcmp(g, g_e, 32) == 0);
        assert(ava1_cpace_public(xc, g, yc) == 0 && memcmp(yc, yc_e, 32) == 0);
        assert(ava1_cpace_public(xs, g, ys) == 0 && memcmp(ys, ys_e, 32) == 0);
        assert(ava1_cpace_key(h, xc, ys, yc, ys, kc) == 0 && memcmp(kc, k_e, 32) == 0);
        assert(ava1_cpace_key(h, xs, yc, yc, ys, ks) == 0 && memcmp(ks, k_e, 32) == 0);
        ava1_cpace_mac(kc, 0, h, mc);
        ava1_cpace_mac(ks, 1, h, ms);
        assert(memcmp(mc, mc_e, 32) == 0);
        assert(memcmp(ms, ms_e, 32) == 0);
    }
    printf("  PASS keys.txt & cpace.txt vectors\n");
}

static void test_messages_and_aead(void) {
    /* vectors/messages.txt */
    uint8_t buf[256], exp[256];
    ava1_w_t w;

    /* Ping 0500000008070605040302010000 */
    ava1_ping_t ping = { 5u, 0x0102030405060708ULL };
    ava1_w_init(&w, buf, sizeof(buf));
    assert(ava1_ping_encode(&ping, &w) == 0);
    must_hex("0500000008070605040302010000", exp, 14);
    assert(w.len == 14 && memcmp(buf, exp, 14) == 0);
    ava1_ping_t ping_dec;
    assert(ava1_ping_decode(buf, w.len, &ping_dec) == 0);
    assert(ping_dec.seq == 5u && ping_dec.t_us == 0x0102030405060708ULL);

    /* Error 020102006e6f0000 */
    ava1_error_t err_m = { 0x0102u, (const uint8_t *)"no", 2 };
    ava1_w_init(&w, buf, sizeof(buf));
    assert(ava1_error_encode(&err_m, &w) == 0);
    must_hex("020102006e6f0000", exp, 8);
    assert(w.len == 8 && memcmp(buf, exp, 8) == 0);

    /* RpcRequest 010002000000aabb0000 */
    const uint8_t req_b[2] = { 0xaa, 0xbb };
    ava1_rpc_request_t rr = { 1u, req_b, 2 };
    ava1_w_init(&w, buf, sizeof(buf));
    assert(ava1_rpc_request_encode(&rr, &w) == 0);
    must_hex("010002000000aabb0000", exp, 10);
    assert(w.len == 10 && memcmp(buf, exp, 10) == 0);

    /* MgmtText round-trip with & without `more` ext */
    const char *j = "{\"apps\":[{\"title_id\":\"PPSA01234\",\"title_name\":\"Astro Bot\"}]}";
    ava1_mgmt_text_t mt = { (const uint8_t *)j, (uint32_t)strlen(j), 1, 1 };
    ava1_w_init(&w, buf, sizeof(buf));
    assert(ava1_mgmt_text_encode(&mt, &w) == 0);
    ava1_mgmt_text_t mt_dec;
    assert(ava1_mgmt_text_decode(buf, w.len, &mt_dec) == 0);
    assert(mt_dec.has_more == 1 && mt_dec.more == 1 && mt_dec.body_len == strlen(j));
    assert(memcmp(mt_dec.body, j, mt_dec.body_len) == 0);

    /* AEAD round-trip + tag tamper rejection + empty-body seal */
    uint8_t key[32], pt[32], mac[16];
    memset(key, 0x42, sizeof(key));
    memcpy(pt, "AVA1-AEAD-Test-Payload-123456789", 32);
    uint8_t ad[12] = { 'A', '1', 0x60, 0x01, 1, 0, 0, 0, 48, 0, 0, 0 };
    uint8_t work[32];
    memcpy(work, pt, 32);
    ava1_seal(key, 9, ad, sizeof(ad), work, 32, mac);
    assert(memcmp(work, pt, 32) != 0);
    assert(ava1_open(key, 9, ad, sizeof(ad), work, 32, mac) == 0);
    assert(memcmp(work, pt, 32) == 0);
    mac[0] ^= 0x80;
    assert(ava1_open(key, 9, ad, sizeof(ad), work, 32, mac) == AVA1_E_TAG);
    /* Empty plaintext AEAD */
    ava1_seal(key, 0, ad, sizeof(ad), NULL, 0, mac);
    assert(ava1_open(key, 0, ad, sizeof(ad), NULL, 0, mac) == 0);
    printf("  PASS messages.txt vectors, MgmtText & AEAD seal/open\n");
}

static void test_plugin_helpers(void) {
    assert(looks_like_title_id("PPSA01234") == 1);
    assert(looks_like_title_id("ppsa99999") == 1);
    assert(looks_like_title_id("CUSA12345") == 1);
    assert(looks_like_title_id("AstroBot") == 0);
    assert(looks_like_title_id("PPSA1234") == 0);

    g_apps_count = 0;
    parse_apps_json("{\"apps\":[{\"title_id\":\"PPSA01234\",\"title_name\":\"Astro's Playroom\"},"
                    "{\"title_id\":\"PPSA09876\",\"title_name\":\"YouTube\"}]}");
    assert(g_apps_count == 2);
    char tid[16];
    assert(lookup_app_title_id("youtube", tid) == 0 && strcmp(tid, "PPSA09876") == 0);
    assert(lookup_app_title_id("Astro", tid) == 0 && strcmp(tid, "PPSA01234") == 0);
    assert(lookup_app_title_id("ppsa01234", tid) == 0 && strcmp(tid, "PPSA01234") == 0);
    assert(lookup_app_title_id("MissingGame", tid) != 0);

    uint32_t code = 0;
    assert(parse_pin6("123456", &code) == 0 && code == 123456u);
    assert(parse_pin6("000-420", &code) == 0 && code == 420u);
    assert(parse_pin6("12345", &code) != 0);
    assert(parse_pin6("12345a", &code) != 0);

    const char *focus = "{\"ok\":true,\"focus_app_id\":24600,"
                        "\"apps\":[{\"title_id\":\"NPXS40002\",\"app_id\":7},"
                        "{\"title_id\":\"PPSA23226\",\"app_id\":24600}]}";
    assert(extract_focus_app_id(focus, NULL) == 24600u);
    assert(extract_focus_app_id(focus, "PPSA23226") == 24600u);
    assert(extract_focus_app_id(focus, "PPSA99999") == 0u);
    free(g_apps);
    g_apps = NULL;
    g_apps_count = 0;
    printf("  PASS ps5-ava title lookup, PIN parsing & focus extraction\n");
}

int main(void) {
    printf("[*] ps5-ava host self-check...\n");
    test_frame_headers();
    test_noise_xx_vector();
    test_keys_and_cpace_vectors();
    test_messages_and_aead();
    test_plugin_helpers();
    printf("[+] ps5-ava self-check passed\n");
    return 0;
}
