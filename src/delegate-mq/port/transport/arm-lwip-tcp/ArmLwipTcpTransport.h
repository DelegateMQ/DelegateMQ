#ifndef ARM_LWIP_TCP_TRANSPORT_H
#define ARM_LWIP_TCP_TRANSPORT_H

/// @file ArmLwipTcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief lwIP BSD-socket TCP transport implementation for DelegateMQ.
///
/// @details
/// Implements `ITransport` over TCP using the lwIP BSD-style socket API
/// (`lwip_socket`, `lwip_bind`, `lwip_listen`, `lwip_accept`, `lwip_connect`,
/// `lwip_send`, `lwip_recv`, `lwip_poll`/`lwip_select`). Designed for embedded
/// RTOS targets running lwIP (STM32 + FreeRTOS, ESP-IDF / ESP32, NXP, TI, etc.).
/// Despite the directory name, nothing in this header is ARM-specific.
///
/// Wire format is byte-for-byte identical to `LinuxTcpTransport` and
/// `Win32TcpTransport` (`[10-byte DmqHeader][payload]`), so an MCU running
/// `ArmLwipTcpTransport` interoperates directly with a PC running
/// `Win32TcpTransport` or `LinuxTcpTransport`.
///
/// Prerequisites in `lwipopts.h` / SDK config:
/// - `LWIP_SOCKET=1`
/// - `LWIP_TCP=1`
/// - `LWIP_SO_RCVTIMEO=1`
/// - `LWIP_SOCKET_POLL=1` or `LWIP_SOCKET_SELECT=1`
///
/// Key properties:
/// - **Zero heap allocation**: Fixed-size TX/RX buffers (`DMQ_TCP_BUFFER_SIZE`)
///   and fixed-size SERVER client table (`DMQ_TCP_MAX_CLIENTS`).
/// - **Full-duplex & deadlock-free**: Separate `m_recvMutex` and `m_mutex`
///   (lock order `m_recvMutex` -> `m_mutex`) so concurrent `Send()` never stalls
///   behind `Receive()`, and `Close()` wakes `Receive()` within one poll slice.
/// - **Two timeouts**: `SetRecvTimeout()` (`DMQ_TCP_RECV_TIMEOUT_MS`) is how long
///   `Receive()` waits for a frame to start. Once one has, the rest of it may
///   take up to `DMQ_TCP_FRAME_TIMEOUT_MS` (Wi-Fi retransmits can pause a stream
///   for hundreds of ms). A frame that stalls longer drops the connection,
///   since TCP has no resync point after a partial frame; the log says why.
/// - **Bounded sends**: a frame waits at most `DMQ_TCP_SEND_TIMEOUT_MS` for room
///   in the TCP send window (non-blocking sends, 10 ms poll slices). A peer that
///   hasn't taken it by then is treated as dead: the connection is shut down,
///   logged, and cleaned up by `Receive()`.
/// - **Keepalive (opt-in)**: `DMQ_TCP_KEEPALIVE_IDLE_S` > 0 sets `SO_KEEPALIVE`
///   and `TCP_KEEPIDLE`/`TCP_KEEPINTVL`/`TCP_KEEPCNT` on every connection, so a
///   peer that vanished without closing is detected (needs `LWIP_TCP_KEEPALIVE=1`).
/// - **Accept back-off**: when `accept()` fails (lwIP out of netconns,
///   `MEMP_NUM_NETCONN`), the waiting connection stays queued; the listen
///   socket is polled again only after 100 ms, logged and counted
///   (`GetAcceptFailureCount()`), instead of in a busy loop.
/// - **Interoperable**: Compatible with `LinkNode<ArmLwipTcpTransport>`,
///   `Participant`, `RemoteChannel`, and `ReliableTransport`.
///
/// The logic is shared with `ZephyrTcpTransport` (`common/SocketTcpTransport.h`);
/// this header supplies the lwIP socket calls.

#include "port/transport/common/SocketTcpTransport.h"

// lwIP Includes
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>

// Ensure lwIP is configured with the required TCP socket options
#if !defined(LWIP_SOCKET) || LWIP_SOCKET == 0
    #error "ArmLwipTcpTransport requires LWIP_SOCKET=1 in lwipopts.h"
#endif
#if !defined(LWIP_TCP) || LWIP_TCP == 0
    #error "ArmLwipTcpTransport requires LWIP_TCP=1 in lwipopts.h"
#endif
#if !defined(LWIP_SO_RCVTIMEO) || LWIP_SO_RCVTIMEO == 0
    #error "ArmLwipTcpTransport requires LWIP_SO_RCVTIMEO=1 in lwipopts.h"
#endif
#if (!defined(LWIP_SOCKET_POLL) || LWIP_SOCKET_POLL == 0) && \
    (!defined(LWIP_SOCKET_SELECT) || LWIP_SOCKET_SELECT == 0)
    #error "ArmLwipTcpTransport requires LWIP_SOCKET_POLL=1 or LWIP_SOCKET_SELECT=1 in lwipopts.h"
#endif
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0) && (!defined(LWIP_TCP_KEEPALIVE) || LWIP_TCP_KEEPALIVE == 0)
    // Without it, SO_KEEPALIVE uses lwIP's 2-hour default idle time
    #error "DMQ_TCP_KEEPALIVE_IDLE_S needs LWIP_TCP_KEEPALIVE=1 in lwipopts.h (per-socket keepalive timing)"
#endif

namespace dmq::transport {

namespace detail {

/// lwIP socket calls for SocketTcpTransport (see common/SocketTcpTransport.h).
struct LwipSocketApi
{
    static constexpr const char* NAME = "ArmLwipTcpTransport";
    using Addr = struct sockaddr_in;

    static bool MakeAddr(const char* addr, uint16_t port, Addr& sa)
    {
        sa = Addr{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        if (addr == nullptr || addr[0] == '\0') {
            sa.sin_addr.s_addr = htonl(INADDR_ANY);
            return true;
        }
        return inet_aton(addr, &sa.sin_addr) != 0;
    }

    static int Socket() { return lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); }
    static int Bind(int fd, const Addr& sa) { return lwip_bind(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)); }
    static int Listen(int fd, int backlog) { return lwip_listen(fd, backlog); }
    static int Connect(int fd, const Addr& sa) { return lwip_connect(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)); }
    static int Accept(int fd) { return lwip_accept(fd, nullptr, nullptr); }
    static void Shutdown(int fd) { (void)lwip_shutdown(fd, SHUT_RDWR); }
    static void Close(int fd) { (void)lwip_close(fd); }

    static void SetReuseAddr(int fd)
    {
        int opt = 1;
        (void)lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    }
    static void SetNoDelay(int fd)
    {
        int nodelay = 1;
        (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }
    /// Each blocking recv() returns after one poll slice, so ReadExact()
    /// can check Close() and its frame deadline between reads.
    static bool SetRecvSlice(int fd, int ms)
    {
#if defined(LWIP_SO_SNDRCVTIMEO_NONSTANDARD) && LWIP_SO_SNDRCVTIMEO_NONSTANDARD
        return lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &ms, sizeof(ms)) == 0;
#else
        struct timeval tv = ToTimeval(ms);
        return lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
#endif
    }
    /// TCP keepalive on a connection (DMQ_TCP_KEEPALIVE_IDLE_S > 0).
    static void SetKeepalive(int fd)
    {
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0)
        int on = 1;
        int idle = dmq::TCP_KEEPALIVE_IDLE_S;
        int intvl = dmq::TCP_KEEPALIVE_INTERVAL_S;
        int cnt = dmq::TCP_KEEPALIVE_COUNT;
        // Asked for with DMQ_TCP_KEEPALIVE_IDLE_S: a connection without it can't
        // detect a dead peer, so a refusal is logged (the connection still works)
        const bool ok = lwip_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) == 0
            && lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) == 0
            && lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)) == 0
            && lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt)) == 0;
        if (!ok)
            DMQ_LOG_WRN("ArmLwipTcpTransport", "TCP keepalive not set on socket %d", fd);
#else
        (void)fd;
#endif
    }

    static ptrdiff_t SendNoWait(int fd, const char* buf, size_t len) { return lwip_send(fd, buf, len, MSG_DONTWAIT); }
    static ptrdiff_t Recv(int fd, char* buf, size_t len) { return lwip_recv(fd, buf, len, 0); }

    static int Errno() { return errno; }
    static bool IsWouldBlock(int err) { return err == EAGAIN || err == EWOULDBLOCK; }
    static bool IsInterrupted(int err) { return err == EINTR; }

    static int Poll(const int* fds, uint8_t* revents, size_t n, int timeoutMs)
    {
        constexpr size_t MAX_FDS = 1u + dmq::TCP_MAX_CLIENTS;
        if (n > MAX_FDS) {
            return -1;
        }
#if defined(LWIP_SOCKET_POLL) && LWIP_SOCKET_POLL
        struct pollfd pfds[MAX_FDS]{};
        for (size_t i = 0; i < n; ++i) {
            pfds[i].fd = fds[i];
            pfds[i].events = POLLIN;
        }
        const int ready = lwip_poll(pfds, static_cast<nfds_t>(n), timeoutMs);
        if (ready <= 0) {
            for (size_t i = 0; i < n; ++i) revents[i] = 0;
            return (ready < 0 && errno != EINTR) ? -1 : 0;
        }
        for (size_t i = 0; i < n; ++i) {
            uint8_t r = 0;
            if ((pfds[i].revents & POLLIN) != 0) r |= SOCK_POLL_IN;
            if ((pfds[i].revents & POLLHUP) != 0) r |= SOCK_POLL_HUP;
            if ((pfds[i].revents & (POLLERR | POLLNVAL)) != 0) r |= SOCK_POLL_ERR;
            revents[i] = r;
        }
        return ready;
#else
        fd_set readSet;
        fd_set errSet;
        FD_ZERO(&readSet);
        FD_ZERO(&errSet);
        int maxFd = -1;
        for (size_t i = 0; i < n; ++i) {
            FD_SET(fds[i], &readSet);
            FD_SET(fds[i], &errSet);
            if (fds[i] > maxFd) maxFd = fds[i];
        }
        struct timeval tv = ToTimeval(timeoutMs);
        const int ready = lwip_select(maxFd + 1, &readSet, nullptr, &errSet, &tv);
        if (ready <= 0) {
            for (size_t i = 0; i < n; ++i) revents[i] = 0;
            return (ready < 0 && errno != EINTR) ? -1 : 0;
        }
        for (size_t i = 0; i < n; ++i) {
            uint8_t r = 0;
            if (FD_ISSET(fds[i], &readSet)) r |= SOCK_POLL_IN;
            if (FD_ISSET(fds[i], &errSet)) r |= SOCK_POLL_ERR;
            revents[i] = r;
        }
        return ready;
#endif
    }

    static void PollWritable(int fd, int timeoutMs)
    {
#if defined(LWIP_SOCKET_POLL) && LWIP_SOCKET_POLL
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        (void)lwip_poll(&pfd, 1, timeoutMs);
#else
        fd_set writeSet;
        FD_ZERO(&writeSet);
        FD_SET(fd, &writeSet);
        struct timeval tv = ToTimeval(timeoutMs);
        (void)lwip_select(fd + 1, nullptr, &writeSet, nullptr, &tv);
#endif
    }

    static struct timeval ToTimeval(int ms)
    {
        struct timeval tv{};
        if (ms > 0) {
            tv.tv_sec = static_cast<decltype(tv.tv_sec)>(ms / 1000);
            tv.tv_usec = static_cast<decltype(tv.tv_usec)>((ms % 1000) * 1000);
        }
        return tv;
    }
};

} // namespace detail

/// @brief lwIP TCP transport supporting SERVER (multi-client) and CLIENT modes.
class ArmLwipTcpTransport : public SocketTcpTransport<detail::LwipSocketApi>
{
};

using TcpTransport = ArmLwipTcpTransport;

} // namespace dmq::transport

#endif // ARM_LWIP_TCP_TRANSPORT_H
