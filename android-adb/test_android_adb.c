#include <assert.h>
#define ADB_NO_MAIN
#include "android_adb.c"

/* argv[1]: a directory for the key file */
int main(int argc, char **argv) {
    assert(argc == 2);
    char path[256];
    mkdir(argv[1], 0700);
    snprintf(path, sizeof(path), "%s/adbkey", argv[1]);
    unlink(path);
    adb_key_t k1, k2;
    assert(adb_init_key(path, &k1) == 0);
    assert(strstr(k1.pubkey_b64, " harmony-ng@hub") != NULL);

    /* Reload persisted key and verify public key matches */
    assert(adb_load_key(path, &k2) == 0);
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
    int repeat;
    assert(adb_map_keycode("Home", &repeat) == 3 && !repeat);
    assert(adb_map_keycode("DirectionUp", &repeat) == 19 && repeat);
    assert(adb_map_keycode("5", &repeat) == 12 && !repeat);
    assert(adb_map_keycode("Unknown", &repeat) == -1);

    /* Every key on the virtual remote is a key of input keyevent too, the fallback */
    assert(adb_map_usage("Select") == 0x41 && adb_map_usage("Home") == 0x223 && adb_map_usage("Back") == 0x224);
    assert(adb_map_usage("Pause") == 0 && adb_map_usage("PowerToggle") == 0 && adb_map_usage("5") == 0);
    const char *names[] = {"Menu", "OK", "DirectionUp", "Down", "Left", "DirectionRight", "Play", "PlayPause",
                           "Stop", "Rewind", "FastForward", "Next", "Previous", "Mute", "VolumeUp", "VolumeDown"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        assert(adb_map_usage(names[i]) > 0 && adb_map_keycode(names[i], &repeat) > 0);
    assert(strlen(HID_REGISTER) < ADB_MAXDATA);

    char q[64], small[8];
    assert(adb_shell_quote("it's ok", q, sizeof(q), 0) == 0 && strcmp(q, "'it'\\''s ok'") == 0);
    assert(adb_shell_quote("a b", q, sizeof(q), 1) == 0 && strcmp(q, "'a%sb'") == 0);
    assert(adb_shell_quote("too long", small, sizeof(small), 0) == -1);

    assert(adb_exit_status("HNG_EXIT=1\nHNG_EXIT=0\r\n") == 0);
    assert(adb_exit_status("x\nHNG_EXIT=253\n") == 253);
    assert(adb_exit_status("") == 0);

    unlink(path);
    printf("[+] android-adb self-check passed\n");
    return 0;
}
