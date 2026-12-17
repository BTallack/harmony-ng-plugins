#include <assert.h>
#define FTV_NO_MAIN
#define FTV_DATA_DIR "/tmp/test_ftv_data"
#include "fire_tv.c"

int main(void) {
    char path[256];
    assert(ftv_map_key_path("Home", path, sizeof(path)) == 0);
    assert(strcmp(path, "/v1/FireTV?action=home") == 0);

    assert(ftv_map_key_path("DirectionUp", path, sizeof(path)) == 0);
    assert(strcmp(path, "/v1/FireTV?action=dpad_up") == 0);

    assert(ftv_map_key_path("FastForward", path, sizeof(path)) == 0);
    assert(strcmp(path, "/v1/media?action=fast_forward") == 0);

    assert(ftv_map_key_path("NonExistent", path, sizeof(path)) != 0);

    assert(strcmp(ftv_resolve_app("netflix"), "com.netflix.ninja") == 0);
    assert(strcmp(ftv_resolve_app("prime"), "com.amazon.avod") == 0);
    assert(strcmp(ftv_resolve_app("com.custom.app"), "com.custom.app") == 0);

    system("rm -rf /tmp/test_ftv_data");
    assert(ftv_save_token("192.168.1.65", "TOK123") == 0);
    assert(ftv_save_token("192.168.1.66", "TOK456") == 0);
    char tok[64];
    assert(ftv_load_token("192.168.1.65", tok, sizeof(tok)) == 0);
    assert(strcmp(tok, "TOK123") == 0);
    assert(ftv_load_token("192.168.1.66", tok, sizeof(tok)) == 0);
    assert(strcmp(tok, "TOK456") == 0);

    /* Update existing host token */
    assert(ftv_save_token("192.168.1.65", "TOKNEW") == 0);
    assert(ftv_load_token("192.168.1.65", tok, sizeof(tok)) == 0);
    assert(strcmp(tok, "TOKNEW") == 0);
    assert(ftv_load_token("192.168.1.66", tok, sizeof(tok)) == 0);
    assert(strcmp(tok, "TOK456") == 0);

    system("rm -rf /tmp/test_ftv_data");
    printf("[+] fire-tv self-check passed\n");
    return 0;
}
