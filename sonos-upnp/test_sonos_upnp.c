/* sonos-upnp self-check: a speaker set by host name when its lookup fails. No network. */
#include <assert.h>
static int lookup(const char *host, char ip[16]);
#define PLG_RESOLVE lookup
#define main plugin_main
#include "sonos_upnp.c"
#undef main

static const char *s_dns; /* the DNS server's answer, NULL: none */
static int lookup(const char *host, char ip[16]) {
    (void)host;
    if (!s_dns) return -1;
    snprintf(ip, 16, "%s", s_dns);
    return 0;
}

int main(void) {
    job_t j = {.host = "kitchen.example", .port = 1400};
    int a = alias_get(j.host);
    assert(resolve_direct(&j) == -1);
    assert(s_alias[a].dns_until <= plg_mono_ms() + LOOKUP_RETRY_MS); /* never found: tried again soon */
    s_dns = "10.0.0.5";
    assert(resolve_direct(&j) == -1); /* but not at every key */
    s_alias[a].dns_until = 0;
    assert(resolve_direct(&j) == 0 && strcmp(s_cur.pip, "10.0.0.5") == 0);
    s_dns = NULL;
    s_alias[a].dns_until = 0;
    assert(resolve_direct(&j) == 0 && strcmp(s_cur.pip, "10.0.0.5") == 0); /* the last known address */
    s_dns = "10.0.0.6";
    s_alias[a].dns_until = 0;
    assert(resolve_direct(&j) == 0 && strcmp(s_cur.pip, "10.0.0.6") == 0);
    puts("sonos-upnp self-check: all passed");
    return 0;
}
