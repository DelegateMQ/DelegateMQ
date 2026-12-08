#ifndef DMQ_TEST_MOCK_LWIP_SOCKETS_H
#define DMQ_TEST_MOCK_LWIP_SOCKETS_H

/// @file lwip/sockets.h (unit-test mock)
/// @brief Lightweight in-memory lwIP socket mock for zero-hardware desktop unit tests.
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
    #include <poll.h>
#endif

#include "../../InMemoryTcpSim.h"
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#define LWIP_SOCKET 1
#define LWIP_TCP 1
#define LWIP_SO_RCVTIMEO 1
#define LWIP_SOCKET_POLL 1
#define LWIP_SOCKET_SELECT 0

#ifndef SHUT_RDWR
#define SHUT_RDWR 2
#endif
#ifndef POLLIN
#define POLLIN 0x01
#endif
#ifndef POLLERR
#define POLLERR 0x08
#endif
#ifndef POLLHUP
#define POLLHUP 0x10
#endif
#ifndef POLLNVAL
#define POLLNVAL 0x20
#endif
#ifndef POLLOUT
#define POLLOUT 0x04
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x08   // lwIP's value; Winsock has no MSG_DONTWAIT
#endif

#if defined(_MSC_VER)
using ssize_t = ptrdiff_t;
#endif
#if defined(_WIN32)
using nfds_t = unsigned int;
// Winsock's pollfd::fd is SOCKET (unsigned 64-bit on Win64), whereas real lwIP
// pollfd::fd is int. Alias struct pollfd inside this mock TU to match lwIP.
struct dmq_mock_lwip_pollfd {
    int fd;
    short events;
    short revents;
};
#define pollfd dmq_mock_lwip_pollfd
#endif

inline int lwip_socket(int, int, int) {
    return dmq_tcp_sim::Simulator::Instance().Socket();
}
inline int lwip_bind(int s, const struct sockaddr* name, socklen_t) {
    const auto* sa = reinterpret_cast<const struct sockaddr_in*>(name);
    return dmq_tcp_sim::Simulator::Instance().Bind(s, ntohs(sa->sin_port));
}
inline int lwip_listen(int s, int) {
    return dmq_tcp_sim::Simulator::Instance().Listen(s);
}
inline int lwip_accept(int s, struct sockaddr*, socklen_t*) {
    return dmq_tcp_sim::Simulator::Instance().Accept(s);
}
inline int lwip_connect(int s, const struct sockaddr* name, socklen_t) {
    const auto* sa = reinterpret_cast<const struct sockaddr_in*>(name);
    return dmq_tcp_sim::Simulator::Instance().Connect(s, ntohs(sa->sin_port));
}
inline int lwip_setsockopt(int s, int level, int optname, const void* optval, socklen_t optlen) {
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
inline ssize_t lwip_send(int s, const void* data, size_t size, int flags) {
    return static_cast<ssize_t>(dmq_tcp_sim::Simulator::Instance().Send(s, data, size, (flags & MSG_DONTWAIT) != 0));
}
inline ssize_t lwip_recv(int s, void* mem, size_t len, int) {
    return static_cast<ssize_t>(dmq_tcp_sim::Simulator::Instance().Recv(s, mem, len));
}
inline int lwip_poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    int fdList[16]{};
    short revList[16]{};
    short evList[16]{};
    const size_t n = (nfds > 16u) ? 16u : static_cast<size_t>(nfds);
    for (size_t i = 0; i < n; ++i) { fdList[i] = fds[i].fd; evList[i] = fds[i].events; }
    int r = dmq_tcp_sim::Simulator::Instance().Poll(fdList, revList, n, timeout, POLLIN, POLLHUP, POLLNVAL,
                                                    evList, POLLOUT);
    for (size_t i = 0; i < n; ++i) fds[i].revents = revList[i];
    return r;
}
inline int lwip_shutdown(int s, int) {
    return dmq_tcp_sim::Simulator::Instance().Shutdown(s);
}
inline int lwip_close(int s) {
    return dmq_tcp_sim::Simulator::Instance().Close(s);
}

#endif // DMQ_TEST_MOCK_LWIP_SOCKETS_H
