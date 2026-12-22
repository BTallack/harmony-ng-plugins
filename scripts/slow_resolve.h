/* A name lookup that hangs, for host tests: -include scripts/slow_resolve.h -DPLG_RESOLVE=slow_resolve */
#include <unistd.h>
static int slow_resolve(const char *host, char ip[16]) {
    (void)host;
    (void)ip;
    sleep(10);
    return -1;
}
