#ifndef ZEPHYR_TCP_TRANSPORT_H
#define ZEPHYR_TCP_TRANSPORT_H

/// @file ZephyrTcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Zephyr RTOS TCP transport implementation for DelegateMQ.
///
/// @details
/// Implements `ITransport` over TCP using the Zephyr Networking `zsock_*` API
/// (`<zephyr/net/socket.h>`). Uses `zsock_*` functions exclusively so it builds
/// cleanly on both real boards and `native_sim` without `CONFIG_POSIX_API=y`.
///
/// Wire format is byte-for-byte identical to `LinuxTcpTransport`,
/// `Win32TcpTransport`, `ArmLwipTcpTransport`, and `NetXTcpTransport`
/// (`[10-byte DmqHeader][payload]`).
///
/// Prerequisites in `prj.conf`:
/// - `CONFIG_NETWORKING=y`
/// - `CONFIG_NET_IPV4=y`
/// - `CONFIG_NET_TCP=y`
/// - `CONFIG_NET_SOCKETS=y`
/// - `CONFIG_NET_CONTEXT_RCVTIMEO=y` (checked at compile time: without it
///   every recv() blocks with no bound; not needed with offloaded sockets,
///   `CONFIG_NET_SOCKETS_OFFLOAD`)
/// - `CONFIG_ZVFS_OPEN_MAX` (default 4) at least 1 listen socket +
///   `DMQ_TCP_MAX_CLIENTS` (default 4) + the app's other descriptors. Short of
///   that, a connecting peer can't be accepted: it waits in the listen queue,
///   accept() is retried every 100 ms, logged and counted
///   (`GetAcceptFailureCount()`).
///
/// Key properties:
/// - **Zero heap allocation**: Fixed-size TX/RX buffers (`DMQ_TCP_BUFFER_SIZE`)
///   and fixed-size SERVER client table (`DMQ_TCP_MAX_CLIENTS`).
/// - **Full-duplex & deadlock-free**: Separate `m_recvMutex` and `m_mutex`
///   (lock order `m_recvMutex` -> `m_mutex`) so concurrent `Send()` never stalls
///   behind `Receive()`, and `Close()` wakes `Receive()` within one poll slice.
/// - **Two timeouts**: `SetRecvTimeout()` (`DMQ_TCP_RECV_TIMEOUT_MS`) is how long
///   `Receive()` waits for a frame to start. Once one has, the rest of it may
///   take up to `DMQ_TCP_FRAME_TIMEOUT_MS`. A frame that stalls longer drops the
///   connection, since TCP has no resync point after a partial frame; the log
///   says why.
/// - **Bounded sends**: a frame waits at most `DMQ_TCP_SEND_TIMEOUT_MS` for room
///   in the TCP send window. A peer that hasn't taken it by then is treated as
///   dead: the connection is shut down, logged, and cleaned up by `Receive()`.
/// - **Keepalive (opt-in)**: `DMQ_TCP_KEEPALIVE_IDLE_S` > 0 sets `SO_KEEPALIVE`
///   and `TCP_KEEPIDLE`/`TCP_KEEPINTVL`/`TCP_KEEPCNT` on every connection
///   (needs `CONFIG_NET_TCP_KEEPALIVE=y`).
/// - **Interoperable**: Compatible with `LinkNode<ZephyrTcpTransport>`,
///   `Participant`, `RemoteChannel`, and `ReliableTransport`.
///
/// The logic is shared with `ArmLwipTcpTransport` (`common/SocketTcpTransport.h`);
/// this header supplies the Zephyr socket calls.

#include "delegate-mq/port/transport/common/SocketTcpTransport.h"

#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>

#if !defined(CONFIG_NET_CONTEXT_RCVTIMEO) && !defined(CONFIG_NET_SOCKETS_OFFLOAD)
    // Each recv() must return after one 10 ms slice, so Close() and the frame
    // deadline (DMQ_TCP_FRAME_TIMEOUT_MS) are seen; without the option
    // setsockopt(SO_RCVTIMEO) fails and recv() blocks indefinitely. Offloaded
    // sockets don't use net_context: the offload driver handles SO_RCVTIMEO,
    // and a refused one fails Create() (CLIENT) or the connection (SERVER)
    #error "ZephyrTcpTransport needs CONFIG_NET_CONTEXT_RCVTIMEO=y in prj.conf"
#endif
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0) && !defined(CONFIG_NET_TCP_KEEPALIVE)
    #error "DMQ_TCP_KEEPALIVE_IDLE_S needs CONFIG_NET_TCP_KEEPALIVE=y in prj.conf"
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>

namespace dmq::transport {

namespace detail {

/// Zephyr zsock_* calls for SocketTcpTransport (see common/SocketTcpTransport.h).
struct ZephyrSocketApi
{
    static constexpr const char* NAME = "ZephyrTcpTransport";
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
        return zsock_inet_pton(AF_INET, addr, &sa.sin_addr) == 1;
    }

    static int Socket() { return zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); }
    static int Bind(int fd, const Addr& sa) { return zsock_bind(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)); }
    static int Listen(int fd, int backlog) { return zsock_listen(fd, backlog); }
    static int Connect(int fd, const Addr& sa) { return zsock_connect(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)); }
    static int Accept(int fd) { return zsock_accept(fd, nullptr, nullptr); }
    static void Shutdown(int fd) { (void)zsock_shutdown(fd, ZSOCK_SHUT_RDWR); }
    static void Close(int fd) { (void)zsock_close(fd); }

    static void SetReuseAddr(int fd)
    {
        int opt = 1;
        (void)zsock_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    }
    static void SetNoDelay(int fd)
    {
#ifdef TCP_NODELAY
        int nodelay = 1;
        (void)zsock_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#else
        (void)fd;
#endif
    }
    /// Each blocking recv() returns after one poll slice, so ReadExact()
    /// can check Close() and its frame deadline between reads.
    static bool SetRecvSlice(int fd, int ms)
    {
        struct timeval tv{};
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(ms / 1000);
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>((ms % 1000) * 1000);
        return zsock_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
    }
    /// TCP keepalive on a connection (DMQ_TCP_KEEPALIVE_IDLE_S > 0). Returns
    /// nullptr, or the option the stack refused (`Errno()` has the reason).
    /// Doesn't log: SocketTcpTransport calls it under its locks.
    static const char* SetKeepalive(int fd)
    {
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0)
        int on = 1;
        int idle = dmq::TCP_KEEPALIVE_IDLE_S;
        int intvl = dmq::TCP_KEEPALIVE_INTERVAL_S;
        int cnt = dmq::TCP_KEEPALIVE_COUNT;
        if (zsock_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) != 0) return "SO_KEEPALIVE";
        if (zsock_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) != 0) return "TCP_KEEPIDLE";
        if (zsock_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)) != 0) return "TCP_KEEPINTVL";
        if (zsock_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt)) != 0) return "TCP_KEEPCNT";
#else
        (void)fd;
#endif
        return nullptr;
    }

    static ptrdiff_t SendNoWait(int fd, const char* buf, size_t len) { return zsock_send(fd, buf, len, ZSOCK_MSG_DONTWAIT); }
    static ptrdiff_t Recv(int fd, char* buf, size_t len) { return zsock_recv(fd, buf, len, 0); }

    static int Errno() { return errno; }
    static bool IsWouldBlock(int err) { return err == EAGAIN || err == EWOULDBLOCK; }
    static bool IsInterrupted(int err) { return err == EINTR; }

    static int Poll(const int* fds, uint8_t* revents, size_t n, int timeoutMs)
    {
        constexpr size_t MAX_FDS = 1u + dmq::TCP_MAX_CLIENTS;
        if (n > MAX_FDS) {
            return -1;
        }
        struct zsock_pollfd pfds[MAX_FDS]{};
        for (size_t i = 0; i < n; ++i) {
            pfds[i].fd = fds[i];
            pfds[i].events = ZSOCK_POLLIN;
        }
        const int ready = zsock_poll(pfds, static_cast<int>(n), timeoutMs);
        if (ready <= 0) {
            for (size_t i = 0; i < n; ++i) revents[i] = 0;
            return (ready < 0 && errno != EINTR) ? -1 : 0;
        }
        for (size_t i = 0; i < n; ++i) {
            uint8_t r = 0;
            if ((pfds[i].revents & ZSOCK_POLLIN) != 0) r |= SOCK_POLL_IN;
            if ((pfds[i].revents & ZSOCK_POLLHUP) != 0) r |= SOCK_POLL_HUP;
            if ((pfds[i].revents & (ZSOCK_POLLERR | ZSOCK_POLLNVAL)) != 0) r |= SOCK_POLL_ERR;
            revents[i] = r;
        }
        return ready;
    }

    static void PollWritable(int fd, int timeoutMs)
    {
        struct zsock_pollfd pfd{};
        pfd.fd = fd;
        pfd.events = ZSOCK_POLLOUT;
        (void)zsock_poll(&pfd, 1, timeoutMs);
    }
};

} // namespace detail

/// @brief Zephyr RTOS TCP transport supporting SERVER (multi-client) and CLIENT modes.
class ZephyrTcpTransport : public SocketTcpTransport<detail::ZephyrSocketApi>
{
};

using TcpTransport = ZephyrTcpTransport;

} // namespace dmq::transport

#endif // ZEPHYR_TCP_TRANSPORT_H
