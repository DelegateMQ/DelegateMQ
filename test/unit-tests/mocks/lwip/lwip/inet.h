#ifndef DMQ_TEST_MOCK_LWIP_INET_H
#define DMQ_TEST_MOCK_LWIP_INET_H

#include "sockets.h"
#include <cstdio>

#if defined(_WIN32)
inline int inet_aton(const char* cp, struct in_addr* addr) {
    if (!cp || !addr) return 0;
    unsigned int a = 0, b = 0, c = 0, d = 0;
    char extra = 0;
#if defined(_MSC_VER)
    int n = sscanf_s(cp, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra, 1u);
#else
    int n = std::sscanf(cp, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra);
#endif
    if (n != 4 || a > 255u || b > 255u || c > 255u || d > 255u) return 0;
    addr->s_addr = htonl((a << 24) | (b << 16) | (c << 8) | d);
    return 1;
}
#endif

#endif // DMQ_TEST_MOCK_LWIP_INET_H
