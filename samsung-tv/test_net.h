/* The network as the host test wants it: -include samsung-tv/test_net.h */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* No link while the file named in TEST_NET_DOWN exists */
static inline int test_net_up(int fd) {
    const char *f = getenv("TEST_NET_DOWN");
    (void)fd;
    return !f || access(f, F_OK) != 0;
}
#define NET_UP test_net_up

/* A lookup of tv.test gives 127.0.0.3, of slow-<n>.test after 1.2 s 127.0.0.<n>, of any other name hangs */
static inline int test_resolve(const char *host, char ip[16]) {
    int n = 3;
    if (sscanf(host, "slow-%d.test", &n) == 1) usleep(1200000);
    else if (strcmp(host, "tv.test") != 0) sleep(10);
    snprintf(ip, 16, "127.0.0.%d", n);
    return 0;
}
#define PLG_RESOLVE test_resolve
