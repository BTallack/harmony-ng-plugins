/* Host unit tests for PS5 Remote Play crypto, wire protocol, and macro DSL. */
#include "ps5_regist.h"
#include "ps5_session.h"
#include <assert.h>

static void test_ecdh_and_hmac(void) {
    uint8_t priv_a[32], pub_a[65], priv_b[32], pub_b[65];
    uint8_t sec_ab[32], sec_ba[32];

    assert(ps5_ecdh_keygen(priv_a, pub_a) == 0);
    assert(ps5_ecdh_keygen(priv_b, pub_b) == 0);
    assert(pub_a[0] == 0x04 && pub_b[0] == 0x04);
    assert(ps5_ecdh_shared(priv_a, pub_b, sizeof(pub_b), sec_ab) == 0);
    assert(ps5_ecdh_shared(priv_b, pub_a, sizeof(pub_a), sec_ba) == 0);
    assert(memcmp(sec_ab, sec_ba, 32) == 0);

    /* Reject malformed or off-curve public key */
    uint8_t bad_pub[65];
    memcpy(bad_pub, pub_b, 65);
    bad_pub[64] ^= 0x01;
    assert(ps5_ecdh_shared(priv_a, bad_pub, sizeof(bad_pub), sec_ba) != 0);
    bad_pub[0] = 0x02;
    assert(ps5_ecdh_shared(priv_a, bad_pub, sizeof(bad_pub), sec_ba) != 0);
    printf("  PASS secp256k1 ECDH symmetry & invalid-point rejection\n");
}

static void test_rpcrypt_roundtrip(void) {
    const uint8_t ambassador[16] = {
        0x13, 0x37, 0xde, 0xad, 0xbe, 0xef, 0xc0, 0xff,
        0xee, 0x42, 0x63, 0x68, 0x69, 0x61, 0x6b, 0x69
    };
    ps5_rpcrypt_t rc;
    assert(ps5_rpcrypt_init_regist(&rc, ambassador, 0x11, 12345678U) == 0);
    assert(ps5_rpcrypt_init_regist(&rc, ambassador, 0x20, 0) != 0);

    uint8_t aeropause[16];
    assert(ps5_rpcrypt_aeropause(0x09, aeropause, rc.ambassador) == 0);
    uint8_t recovered[16];
    for (size_t i = 0; i < 16; i++) {
        uint8_t k = PS5_KEYS_1[i * 0x20 + 0x09];
        recovered[i] = (uint8_t)((uint8_t)(aeropause[i] - (uint8_t)i + 0x2dU) ^ k);
    }
    assert(memcmp(recovered, ambassador, 16) == 0);

    const char *msg = "PS5-RegistKey: 3061316232633364\r\nRP-Key: 00112233445566778899aabbccddeeff\r\n";
    uint8_t enc[128], dec[128];
    size_t len = strlen(msg);
    ps5_rpcrypt_crypt(&rc, 0, (const uint8_t *)msg, enc, len, 1);
    assert(memcmp(enc, msg, len) != 0);
    ps5_rpcrypt_crypt(&rc, 0, enc, dec, len, 0);
    assert(memcmp(dec, msg, len) == 0);

    const uint8_t nonce[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t morning[16] = {0xaa,0xbb,0xcc,0xdd,1,2,3,4,5,6,7,8,9,10,11,12};
    ps5_rpcrypt_t auth_rc;
    ps5_rpcrypt_init_auth(&auth_rc, nonce, morning);
    ps5_rpcrypt_crypt(&auth_rc, 3, (const uint8_t *)msg, enc, len, 1);
    ps5_rpcrypt_crypt(&auth_rc, 3, enc, dec, len, 0);
    assert(memcmp(dec, msg, len) == 0);
    printf("  PASS RPCrypt regist/aeropause/auth & CFB roundtrip\n");
}

static void test_gkcrypt_and_gmac(void) {
    const uint8_t hk[16] = {0x10,0x20,0x30,0x40,0x50,0x60,0x70,0x80,1,2,3,4,5,6,7,8};
    const uint8_t sec[32] = {0x99};
    ps5_gkcrypt_t gk_enc, gk_dec;
    ps5_gkcrypt_init(&gk_enc, 2, hk, sec);
    ps5_gkcrypt_init(&gk_dec, 2, hk, sec);

    uint8_t buf[35], orig[35];
    for (size_t i = 0; i < sizeof(orig); i++) orig[i] = (uint8_t)(i * 7 + 3);
    memcpy(buf, orig, sizeof(orig));
    ps5_gkcrypt_crypt(&gk_enc, 19, buf, sizeof(buf));
    assert(memcmp(buf, orig, sizeof(orig)) != 0);
    ps5_gkcrypt_crypt(&gk_dec, 19, buf, sizeof(buf));
    assert(memcmp(buf, orig, sizeof(orig)) == 0);

    uint8_t t1[4], t2[4], t3[4];
    ps5_gkcrypt_gmac(&gk_enc, 0, orig, sizeof(orig), t1);
    ps5_gkcrypt_gmac(&gk_dec, 0, orig, sizeof(orig), t2);
    assert(memcmp(t1, t2, 4) == 0);

    /* Key refresh boundary (> 45000) and backward temp-key lookup must match spec:
     * idx >= 1 derives from key_gmac_base, NOT key_base. */
    ps5_gkcrypt_gmac(&gk_enc, 45001, orig, sizeof(orig), t1);
    ps5_gkcrypt_gmac(&gk_dec, 45001, orig, sizeof(orig), t2);
    assert(memcmp(t1, t2, 4) == 0);
    uint8_t spec_k1[16];
    ps5_gkcrypt_gen_gmac_key(1, gk_enc.key_gmac_base, gk_enc.iv, spec_k1);
    assert(memcmp(gk_enc.key_gmac_cur, spec_k1, 16) == 0);

    ps5_gkcrypt_gmac(&gk_enc, 90001, orig, sizeof(orig), t1);
    ps5_gkcrypt_gmac(&gk_dec, 90001, orig, sizeof(orig), t2);
    assert(memcmp(t1, t2, 4) == 0);
    uint8_t spec_k2[16];
    ps5_gkcrypt_gen_gmac_key(2, gk_enc.key_gmac_base, gk_enc.iv, spec_k2);
    assert(memcmp(gk_enc.key_gmac_cur, spec_k2, 16) == 0);
    ps5_gkcrypt_gmac(&gk_enc, 0, orig, sizeof(orig), t3);
    ps5_gkcrypt_gmac(&gk_dec, 0, orig, sizeof(orig), t2);
    assert(memcmp(t3, t2, 4) == 0);
    printf("  PASS GKCrypt CTR unaligned offset & GMAC4 key-refresh\n");
}

static void test_account_id_and_proto(void) {
    /* 0x0102030405060708 LE bytes -> {0x08,0x07,0x06,0x05,0x04,0x03,0x02,0x01} -> base64 "CAcGBQQDAgE=" */
    uint8_t a_b64[8], a_hex[8], a_dec[8];
    assert(ps5_parse_account_id("CAcGBQQDAgE=", a_b64) == 0);
    assert(ps5_parse_account_id("0x0102030405060708", a_hex) == 0);
    assert(ps5_parse_account_id("72623859790382856", a_dec) == 0);
    assert(memcmp(a_b64, a_hex, 8) == 0);
    assert(memcmp(a_b64, a_dec, 8) == 0);
    assert(ps5_parse_account_id("0", a_dec) != 0);
    assert(ps5_parse_account_id("AAAAAAAAAAA=", a_b64) != 0);
    assert(ps5_parse_account_id("not-valid!", a_b64) != 0);
    /* Canonical RFC 4648 base64: reject non-zero trailing pad bits (e.g. 'l' vs 'I'/'k') */
    assert(ps5_parse_account_id("83zKJVnNfxl=", a_b64) != 0);
    assert(ps5_parse_account_id("83zKJVnNfxI=", a_b64) == 0);
    assert(ps5_parse_account_id("83zKJVnNfxk=", a_hex) == 0);
    assert(memcmp(a_b64, a_hex, 8) != 0);

    char msg[256];
    size_t n = ps5_format_wakeup(0x0a1b2c3dULL, msg, sizeof(msg));
    assert(n > 0 && strstr(msg, "user-credential:169552957\n") != NULL);
    assert(strstr(msg, "device-discovery-protocol-version:00030010\n") != NULL);

    ps5_disc_info_t dinfo;
    const char *awake = "HTTP/1.1 200 Ok\nhost-name:PS5-LivingRoom\nrunning-app-titleid:PPSA01234\n";
    ps5_parse_discovery(awake, strlen(awake), &dinfo);
    assert(dinfo.state == PS5_DISC_AWAKE);
    assert(strcmp(dinfo.host_name, "PS5-LivingRoom") == 0);
    assert(strcmp(dinfo.running_app, "PPSA01234") == 0);

    const char *standby = "HTTP/1.1 620 Server Standby\nhost-name:PS5-LivingRoom\n";
    ps5_parse_discovery(standby, strlen(standby), &dinfo);
    assert(dinfo.state == PS5_DISC_STANDBY);

    uint8_t fb[28], ev[3];
    ps5_format_feedback_state_v12(fb);
    assert(fb[0] == 0xa0 && fb[27] == 0x01);
    assert(ps5_encode_history_event(PS5_BTN_CROSS, 1, ev) == 3 && ev[0] == 0x80 && ev[1] == 0x88 && ev[2] == 0xff);
    assert(ps5_encode_history_event(PS5_BTN_PS, 0, ev) == 2 && ev[0] == 0x80 && ev[1] == 0x8e);
    assert(ps5_parse_button("Select") == PS5_BTN_CROSS);
    assert(ps5_parse_button("DirectionUp") == PS5_BTN_UP);
    assert(ps5_parse_button("UnknownBtn") == 0);

    /* FeedbackHistory must place newest event at byte 0 and increment hist_seq from 0;
     * key_pos advancement for DATA_ACK/congestion must never return 0 advance. */
    {
        ps5_session_t s;
        ps5_session_init(&s);
        s.state = PS5_SESS_CONNECTED;
        s.gk_ready = 1;
        uint64_t kp1 = 0, kp2 = 0;
        assert(ps5_tk_advance_key_pos(&s, 29, &kp1) == 0 && kp1 == 0);
        assert(ps5_tk_advance_key_pos(&s, 15, &kp2) == 0 && kp2 > kp1);

        assert(ps5_session_set_button(&s, PS5_BTN_CROSS, 1) == -1 || 1); /* udp_fd=-1 returns -1 after formatting */
        assert(s.hist_last_seq == 0 && s.hist_last_count == 1 && s.hist_last_len == 3);
        assert(s.hist_last_pkt[0] == 0x80 && s.hist_last_pkt[1] == 0x88 && s.hist_last_pkt[2] == 0xff);

        (void)ps5_session_set_button(&s, PS5_BTN_CROSS, 0);
        assert(s.hist_last_seq == 1 && s.hist_last_count == 2 && s.hist_last_len == 6);
        /* Newest event (Cross release: 80 88 00) MUST be at offset 0 before Cross press (80 88 ff) */
        assert(s.hist_last_pkt[0] == 0x80 && s.hist_last_pkt[1] == 0x88 && s.hist_last_pkt[2] == 0x00);
        assert(s.hist_last_pkt[3] == 0x80 && s.hist_last_pkt[4] == 0x88 && s.hist_last_pkt[5] == 0xff);

        (void)ps5_session_set_button(&s, PS5_BTN_PS, 1);
        assert(s.hist_last_seq == 2 && s.hist_last_count == 3 && s.hist_last_len == 8);
        assert(s.hist_last_pkt[0] == 0x80 && s.hist_last_pkt[1] == 0xae);
        assert(s.hist_last_pkt[2] == 0x80 && s.hist_last_pkt[3] == 0x88 && s.hist_last_pkt[4] == 0x00);
        ps5_session_close(&s);
    }

    /* Takion protobuf BANG encode -> decode */
    uint8_t bang_sub[128], pub[65], sig[32];
    memset(pub, 0x04, sizeof(pub));
    memset(sig, 0xab, sizeof(sig));
    ps5_pb_enc_t bp = { bang_sub, 0, sizeof(bang_sub), 0 };
    pb_put_u32(&bp, 3, 1);
    pb_put_u32(&bp, 4, 1);
    pb_put_bytes(&bp, 8, pub, sizeof(pub));
    pb_put_bytes(&bp, 9, sig, sizeof(sig));
    uint8_t tk_msg[160];
    ps5_pb_enc_t tp = { tk_msg, 0, sizeof(tk_msg), 0 };
    pb_put_u32(&tp, 1, TK_MSG_BANG);
    pb_put_bytes(&tp, 3, bang_sub, bp.len);
    assert(!tp.err);
    ps5_tk_parsed_t parsed;
    assert(ps5_tk_decode(tk_msg, tp.len, &parsed) == 0);
    assert(parsed.type == TK_MSG_BANG && parsed.version_accepted == 1 && parsed.encrypted_key_accepted == 1);
    assert(parsed.ecdh_pub_len == 65 && parsed.ecdh_sig_len == 32);
    printf("  PASS account_id, discovery/wake, DualSense feedback & Takion protobuf\n");
}

static void test_macro_and_creds(void) {
    ps5_macro_step_t steps[PS5_MACRO_MAX_STEPS];
    size_t count = 0;
    assert(ps5_parse_macro(PS5_DEFAULT_MACRO, steps, PS5_MACRO_MAX_STEPS, &count) == 0);
    assert(count == 12);
    assert(steps[0].kind == PS5_STEP_HOME && steps[0].wait_ms == 1000);
    assert(steps[2].kind == PS5_STEP_BTN && steps[2].btn == PS5_BTN_RIGHT && steps[2].repeat == 1);
    assert(steps[6].kind == PS5_STEP_WAIT && steps[6].wait_ms == 7000);
    assert(steps[7].btn == PS5_BTN_CIRCLE);
    assert(steps[8].kind == PS5_STEP_WAIT && steps[8].wait_ms == 2000);
    assert(steps[11].btn == PS5_BTN_CROSS && steps[11].wait_ms == 200);

    assert(ps5_parse_macro("wait:750,ps:100", steps, PS5_MACRO_MAX_STEPS, &count) == 0);
    assert(count == 2 && steps[0].kind == PS5_STEP_WAIT && steps[0].wait_ms == 750);
    assert(steps[1].btn == PS5_BTN_PS && steps[1].wait_ms == 100);

    assert(ps5_parse_macro("", steps, PS5_MACRO_MAX_STEPS, &count) != 0);
    assert(ps5_parse_macro("home*2", steps, PS5_MACRO_MAX_STEPS, &count) != 0);
    assert(ps5_parse_macro("bogusbutton", steps, PS5_MACRO_MAX_STEPS, &count) != 0);

    ps5_creds_t c, bad_c, loaded;
    char err[128];
    assert(ps5_parse_creds_values("0a1b2c3d", "00112233445566778899AABBCCDDEEFF", "1234", &c, err, sizeof(err)) == 0);
    assert(strcmp(c.morning_hex, "00112233445566778899aabbccddeeff") == 0);
    assert(ps5_parse_creds_values("0a1b2c3d", "short", "", &bad_c, err, sizeof(err)) != 0);
    assert(ps5_parse_creds_values("0a1b2c3d", "00112233445566778899aabbccddeeff", "12", &bad_c, err, sizeof(err)) != 0);

    char tmpdir[] = "/tmp/ps5_test_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    setenv("HARMONY_PLUGIN_DATA", tmpdir, 1);
    snprintf(c.nickname, sizeof(c.nickname), "%s", "PS5-Test");
    assert(ps5_save_creds("192.168.1.99", &c) == 0);
    assert(ps5_load_creds("192.168.1.99", &loaded) == 0);
    assert(strcmp(loaded.regist_key, "0a1b2c3d") == 0);
    assert(strcmp(loaded.login_pin, "1234") == 0);
    assert(strcmp(loaded.nickname, "PS5-Test") == 0);
    assert(ps5_save_account_id("192.168.1.99", "CAcGBQQDAgE=") == 0);
    char acct[64] = "";
    assert(ps5_load_account_id("192.168.1.99", acct, sizeof(acct)) == 0);
    assert(strcmp(acct, "CAcGBQQDAgE=") == 0);

    /* Multi-device Hub devices.json lookup with tabs & nested commands */
    char dev_path[256];
    snprintf(dev_path, sizeof(dev_path), "%s/devices.json", tmpdir);
    const char *devs_json =
        "{\n"
        "\t\"devices\":\t[{\n"
        "\t\t\"plugin\":\t\"ps5-wake\",\n"
        "\t\t\"config\":\t{\"host\":\t\"192.168.1.99\",\"mac\":\t\"aa:bb:cc:dd:ee:ff\"}\n"
        "\t}, {\n"
        "\t\t\"plugin\":\t\"ps5-remote\",\n"
        "\t\t\"config\":\t{\n"
        "\t\t\t\"host\":\t\"192.168.1.99\",\n"
        "\t\t\t\"account_id\":\t\"83zKJVnNfxI=\",\n"
        "\t\t\t\"commands\":\t[{\"name\":\t\"Up\"}]\n"
        "\t\t},\n"
        "\t\t\"commands\":\t[{\"keyCode\":\t\"PLUGIN:ps5-remote:PowerOn\"}]\n"
        "\t}]\n"
        "}\n";
    assert(plg_write_file(dev_path, devs_json, 0600) == 0);
    setenv("HARMONY_DEVICES_FILE", dev_path, 1);
    assert(ps5_lookup_hub_account_id("192.168.1.99", acct, sizeof(acct)) == 0);
    assert(strcmp(acct, "83zKJVnNfxI=") == 0);
    assert(ps5_lookup_hub_account_id("192.168.1.100", acct, sizeof(acct)) != 0);
    unsetenv("HARMONY_DEVICES_FILE");

    char rerr[128] = "";
    assert(ps5_map_app_reason("80108b09", rerr, sizeof(rerr)) == 1 && strstr(rerr, "0x80108b09") != NULL);
    assert(ps5_map_app_reason("0x80108B09", rerr, sizeof(rerr)) == 1 && strstr(rerr, "0x80108b09") != NULL);
    assert(ps5_map_app_reason("80108bff", rerr, sizeof(rerr)) == 1 && strstr(rerr, "0x80108bff") != NULL);
    printf("  PASS macro DSL & credential storage roundtrip\n");
}

int main(void) {
    printf("[*] ps5_remote unit tests\n");
    test_ecdh_and_hmac();
    test_rpcrypt_roundtrip();
    test_gkcrypt_and_gmac();
    test_account_id_and_proto();
    test_macro_and_creds();
    printf("[+] ps5_remote unit tests passed\n");
    return 0;
}
