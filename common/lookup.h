/* The address of a device set by its host name, for a poll() loop: looked up in a child process, and nothing
 * waits for it. The C library can wait many seconds for a DNS server that does not answer. */
#ifndef HNG_LOOKUP_H
#define HNG_LOOKUP_H

#include "plugin.h"

#ifndef LOOKUP_MS
#define LOOKUP_MS 3000 /* a lookup is given up then */
#endif
#define LOOKUP_KEEP_MS 600000 /* a good answer is used so long, */
#define LOOKUP_OLD_MS 60000   /* an old one so long after a lookup that failed, */
#define LOOKUP_FAIL_MS 10000  /* and without any answer the next one comes after this */

/* All zero but host: nothing asked yet */
typedef struct {
    char host[64];       /* an address needs no lookup */
    struct in_addr ip;   /* 0: not known */
    pid_t pid;           /* a lookup runs */
    int fd, fresh;       /* fresh: the old address does not count until the next lookup ended */
    uint64_t deadline, again, ended;
} lookup_t;

/* A lookup ended: ip is "" when it failed. The last address stays then: a name can go with its device. */
PLG_FN void lookup_end(lookup_t *l, const char *ip) {
    if (l->pid > 0) {
        close(l->fd);
        kill(l->pid, SIGKILL);
        while (waitpid(l->pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    l->pid = 0;
    l->fresh = 0;
    l->ended = plg_mono_ms();
    l->again = l->ended + (plg_parse_ipv4(ip, &l->ip) == 0 ? LOOKUP_KEEP_MS : l->ip.s_addr ? LOOKUP_OLD_MS : LOOKUP_FAIL_MS);
}

PLG_FN void lookup_start(lookup_t *l) {
    int p[2];
    if (!plg_host_name_ok(l->host) || pipe(p) != 0) {
        lookup_end(l, "");
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        char ip[16] = "";
        /* not the plugin's connections: one it closes meanwhile has to end */
        for (int fd = 3; fd < 256; fd++) if (fd != p[1]) close(fd);
        _exit(PLG_RESOLVE(l->host, ip) == 0 && write(p[1], ip, sizeof(ip)) == (ssize_t)sizeof(ip) ? 0 : 1);
    }
    close(p[1]); /* a child that fails closes the pipe: read() then gives 0 */
    if (pid < 0) {
        close(p[0]);
        lookup_end(l, "");
        return;
    }
    l->pid = pid;
    l->fd = p[0];
    l->deadline = plg_mono_ms() + LOOKUP_MS;
}

/* 1: the address is in l->ip, 0: wait, the lookup runs, -1: there is none. Begins a lookup when one is due. */
PLG_FN int lookup_ip(lookup_t *l) {
    if (plg_parse_ipv4(l->host, &l->ip) == 0) return 1;
    if (l->pid <= 0 && (l->fresh || plg_mono_ms() >= l->again)) lookup_start(l);
    if (l->pid > 0 && (l->fresh || !l->ip.s_addr)) return 0;
    return l->ip.s_addr ? 1 : -1;
}

/* The device did not answer at this address: the name may have a new one. Not more often than a failed lookup. */
PLG_FN void lookup_doubt(lookup_t *l) {
    if (plg_mono_ms() >= l->ended + LOOKUP_FAIL_MS) l->fresh = 1;
}

/* For poll(): the pipe, or -1; and when lookup_step() has to come at the latest */
PLG_FN int lookup_fd(const lookup_t *l) {
    return l->pid > 0 ? l->fd : -1;
}

PLG_FN uint64_t lookup_due(const lookup_t *l) {
    return l->pid > 0 ? l->deadline : UINT64_MAX;
}

/* After poll(). 1 when the lookup ended. */
PLG_FN int lookup_step(lookup_t *l, short revents) {
    char ip[16] = "";
    if (l->pid <= 0 || (!revents && plg_mono_ms() < l->deadline)) return 0;
    if (!revents || read(l->fd, ip, sizeof(ip)) != (ssize_t)sizeof(ip)) ip[0] = '\0';
    lookup_end(l, ip);
    return 1;
}

PLG_FN void lookup_stop(lookup_t *l) {
    if (l->pid > 0) lookup_end(l, "");
}

#endif
