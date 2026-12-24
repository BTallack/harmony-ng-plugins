/* For test_fake_xbox.py (gcc -include): ports and times come from the environment, so that its groups
 * run at the same time; the Hub's network is down while the file named in T_NO_NET is there; the
 * default gateway is a UDP server of the test; a host name's address is the text of the file T_NAME. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
static inline int test_env(const char *name, int dflt) {
    const char *v = getenv(name);
    return v ? atoi(v) : dflt;
}
#define XBOX_PORT test_env("T_XBOX_PORT", 0)
#define HUB_API_PORT test_env("T_HUB_PORT", 0)
#define FIND_ADDRS "127.0.0.1", "127.0.0.2"
#define INVENTORY_MS 1000
#define LOOKUP_AGAIN_MS 1500
#define STEP_MS 200
#define BEAT_MS 300
#define LOST_MS test_env("T_LOST_MS", 1200)
#define RETRY_MS test_env("T_RETRY_MS", 1000)
#define STABLE_MS (uint64_t)test_env("T_STABLE_MS", 100)
#define IDLE_MS 2500
#define FIND_MS 1200

static inline int test_net_up(int fd) {
    const char *f = getenv("T_NO_NET");
    (void)fd;
    return !f || access(f, F_OK) != 0;
}
#define NET_UP test_net_up

static inline struct in_addr test_gateway(void) {
    return (struct in_addr){htonl(INADDR_LOOPBACK)};
}
static inline int test_gw_open(struct in_addr ip) {
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_port = htons((uint16_t)test_env("T_GW_PORT", 0)), .sin_addr = ip};
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    return connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 ? fd : -1;
}
#define GATEWAY test_gateway
#define GW_OPEN test_gw_open

static inline int test_resolve(const char *host, char ip[16]) {
    const char *name = getenv("T_NAME");
    FILE *f = name ? fopen(name, "r") : NULL;
    (void)host;
    ip[0] = '\0';
    if (!f) return -1;
    if (!fgets(ip, 16, f)) ip[0] = '\0';
    fclose(f);
    return ip[0] ? 0 : -1;
}
#define PLG_RESOLVE test_resolve
