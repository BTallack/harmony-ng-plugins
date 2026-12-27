/* Whether the Hub's own network is up. Header only, needs plugin.h. */
#ifndef HNG_NET_UP_H
#define HNG_NET_UP_H

#include <net/if.h>
#include <sys/ioctl.h>
#include "plugin.h"

/* The interface this socket goes out of has a link. Without this check a Hub that lost its Wi-Fi
 * would call every device off. */
PLG_FN int net_up(int fd) {
    struct sockaddr_in me, a;
    socklen_t len = sizeof(me);
    struct ifreq ifr[16];
    struct ifconf ic = {.ifc_len = sizeof(ifr), .ifc_req = ifr};
    if (getsockname(fd, (struct sockaddr *)&me, &len) != 0 || ioctl(fd, SIOCGIFCONF, &ic) != 0)
        return 1; /* cannot tell */
    for (int i = 0; i < ic.ifc_len / (int)sizeof(ifr[0]); i++) {
        memcpy(&a, &ifr[i].ifr_addr, sizeof(a));
        if (a.sin_family != AF_INET || a.sin_addr.s_addr != me.sin_addr.s_addr) continue;
        if (ioctl(fd, SIOCGIFFLAGS, &ifr[i]) != 0) return 1;
        return (ifr[i].ifr_flags & IFF_UP) && (ifr[i].ifr_flags & IFF_RUNNING);
    }
    return 0;
}
#ifndef NET_UP
#define NET_UP net_up /* a test puts its own here */
#endif

#endif
