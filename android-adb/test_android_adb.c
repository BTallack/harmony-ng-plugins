#include <assert.h>
#define ADB_NO_MAIN
#define ADB_DATA_DIR "/tmp/test_adb_data"
#include "android_adb.c"

int main(void) {
    system("rm -rf /tmp/test_adb_data && mkdir -p /tmp/test_adb_data");
    adb_key_t k1, k2;
    assert(adb_init_key("/tmp/test_adb_data/adbkey", &k1) == 0);
    assert(strstr(k1.pubkey_b64, " harmony-ng@hub") != NULL);

    /* Reload persisted key and verify public key matches */
    assert(adb_load_key("/tmp/test_adb_data/adbkey", &k2) == 0);
    assert(memcmp(k1.n_be, k2.n_be, ADB_RSA_BYTES) == 0);
    assert(strcmp(k1.pubkey_b64, k2.pubkey_b64) == 0);

    /* Sign a 20-byte token and verify with BearSSL PKCS#1 v1.5 */
    unsigned char token[20];
    for (int i = 0; i < 20; i++) token[i] = (unsigned char)(i + 1);
    unsigned char sig[ADB_RSA_BYTES];
    assert(adb_sign_token(&k2, token, sizeof(token), sig) == 0);

    static const unsigned char exp_bytes[] = { 0x01, 0x00, 0x01 };
    br_rsa_public_key pk = { k2.n_be, ADB_RSA_BYTES, (unsigned char *)exp_bytes, sizeof(exp_bytes) };
    unsigned char hash_out[20];
    assert(br_rsa_i31_pkcs1_vrfy(sig, sizeof(sig), BR_HASH_OID_SHA1, sizeof(token), &pk, hash_out) == 1);
    assert(memcmp(hash_out, token, sizeof(token)) == 0);

    /* Keycode & shell quoting checks */
    assert(adb_map_keycode("Home") == 3);
    assert(adb_map_keycode("DirectionUp") == 19);
    assert(adb_map_keycode("5") == 12);
    assert(adb_map_keycode("Unknown") == -1);

    char q[64];
    adb_shell_quote("it's ok", q, sizeof(q));
    assert(strcmp(q, "'it'\\''s ok'") == 0);

    system("rm -rf /tmp/test_adb_data && mkdir -p /tmp/test_adb_data");
    printf("[+] android-adb self-check passed\n");
    return 0;
}
