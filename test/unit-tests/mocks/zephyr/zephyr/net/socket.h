#ifndef DMQ_TEST_MOCK_ZEPHYR_SOCKET_H
#define DMQ_TEST_MOCK_ZEPHYR_SOCKET_H

/// @file zephyr/net/socket.h (unit-test mock)
/// @brief Lightweight in-memory Zephyr zsock_* mock for zero-hardware desktop unit tests.
/// Reuses host sockaddr_in/timeval/byte-order definitions so it coexists cleanly
/// with host OS headers (Winsock2 on Windows, POSIX sockets on Linux/macOS).

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <sys/time.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
#endif

#include "../../../InMemoryTcpSim.h"
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#define ZSOCK_SHUT_RDWR 2
#define ZSOCK_POLLIN    0x01
#define ZSOCK_POLLERR   0x08
#define ZSOCK_POLLHUP   0x10
#define ZSOCK_POLLNVAL  0x20
#define ZSOCK_POLLOUT   0x04
#define ZSOCK_MSG_DONTWAIT 0x40

#if defined(_MSC_VER)
using ssize_t = ptrdiff_t;
#endif
#if defined(_WIN32)
using sa_family_t = ADDRESS_FAMILY;
#endif

struct zsock_pollfd {
    int fd;
    short events;
    short revents;
};

inline int zsock_inet_pton(sa_family_t, const char* src, void* dst) {
    if (!src || !dst) return 0;
    unsigned int a = 0, b = 0, c = 0, d = 0;
    char extra = 0;
#if defined(_MSC_VER)
    int n = sscanf_s(src, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra, 1u);
#else
    int n = std::sscanf(src, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra);
#endif
    if (n != 4 || a > 255u || b > 255u || c > 255u || d > 255u) return 0;
    static_cast<struct in_addr*>(dst)->s_addr = htonl((a << 24) | (b << 16) | (c << 8) | d);
    return 1;
}

inline int zsock_socket(int, int, int) {
    return dmq_tcp_sim::Simulator::Instance().Socket();
}
inline int zsock_bind(int s, const struct sockaddr* addr, socklen_t) {
    const auto* sa = reinterpret_cast<const struct sockaddr_in*>(addr);
    return dmq_tcp_sim::Simulator::Instance().Bind(s, ntohs(sa->sin_port));
}
inline int zsock_listen(int s, int) {
    return dmq_tcp_sim::Simulator::Instance().Listen(s);
}
inline int zsock_accept(int s, struct sockaddr*, socklen_t*) {
    return dmq_tcp_sim::Simulator::Instance().Accept(s);
}
inline int zsock_connect(int s, const struct sockaddr* addr, socklen_t) {
    const auto* sa = reinterpret_cast<const struct sockaddr_in*>(addr);
    return dmq_tcp_sim::Simulator::Instance().Connect(s, ntohs(sa->sin_port));
}
inline int zsock_setsockopt(int s, int level, int optname, const void* optval, socklen_t optlen) {
    if (level == SOL_SOCKET && optname == SO_RCVTIMEO && optval && optlen >= sizeof(struct timeval)) {
        const auto* tv = static_cast<const struct timeval*>(optval);
        int ms = static_cast<int>(tv->tv_sec * 1000L + tv->tv_usec / 1000L);
        if (dmq_tcp_sim::Simulator::Instance().RcvTimeoFails()) {
            errno = ENOPROTOOPT;
            return -1;
        }
        dmq_tcp_sim::Simulator::Instance().SetRecvTimeout(s, ms);
    }
    return 0;
}
inline ssize_t zsock_send(int s, const void* buf, size_t len, int flags) {
    return static_cast<ssize_t>(dmq_tcp_sim::Simulator::Instance().Send(s, buf, len, (flags & ZSOCK_MSG_DONTWAIT) != 0));
}
inline ssize_t zsock_recv(int s, void* buf, size_t len, int) {
    return static_cast<ssize_t>(dmq_tcp_sim::Simulator::Instance().Recv(s, buf, len));
}
inline int zsock_poll(struct zsock_pollfd* fds, int nfds, int timeout) {
    int fdList[16]{};
    short revList[16]{};
    short evList[16]{};
    const size_t n = (nfds < 0) ? 0u : ((nfds > 16) ? 16u : static_cast<size_t>(nfds));
    for (size_t i = 0; i < n; ++i) { fdList[i] = fds[i].fd; evList[i] = fds[i].events; }
    int r = dmq_tcp_sim::Simulator::Instance().Poll(fdList, revList, n, timeout,
                                                    ZSOCK_POLLIN, ZSOCK_POLLHUP, ZSOCK_POLLNVAL,
                                                    evList, ZSOCK_POLLOUT);
    for (size_t i = 0; i < n; ++i) fds[i].revents = revList[i];
    return r;
}
inline int zsock_shutdown(int s, int) {
    return dmq_tcp_sim::Simulator::Instance().Shutdown(s);
}
inline int zsock_close(int s) {
    return dmq_tcp_sim::Simulator::Instance().Close(s);
}

#endif // DMQ_TEST_MOCK_ZEPHYR_SOCKET_H
