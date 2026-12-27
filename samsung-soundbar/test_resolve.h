/* Host names for test_fake_soundbar.py, in place of the C library's lookup (PLG_RESOLVE): the address
 * is the content of the file $SB_TEST_NAMES/<name>, "slow" takes ten seconds to fail, and "lag"
 * is 127.0.0.1 after almost as long as the plugin waits. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int test_resolve(const char *host, char ip[16]) {
    char path[256];
    FILE *f;
    int ok;
    if (!strcmp(host, "slow")) sleep(10);
    if (!strcmp(host, "lag")) { usleep(420000); strcpy(ip, "127.0.0.1"); return 0; }
    snprintf(path, sizeof path, "%s/%s", getenv("SB_TEST_NAMES"), host);
    if (!(f = fopen(path, "r"))) return -1;
    ok = fscanf(f, "%15s", ip) == 1;
    fclose(f);
    return ok ? 0 : -1;
}
