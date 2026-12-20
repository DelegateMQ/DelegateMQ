#ifndef LINUX_TCP_TRANSPORT_H
#define LINUX_TCP_TRANSPORT_H

/// @file LinuxTcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Linux TCP transport implementation for DelegateMQ.
///
/// @details
/// Implements `ITransport` over TCP with POSIX sockets, in CLIENT or SERVER
/// mode; a SERVER serves up to `DMQ_TCP_MAX_CLIENTS` clients at once and
/// broadcasts each `Send()` to all of them. The logic is shared with the MCU
/// TCP transports (`common/SocketTcpTransport.h`); this header supplies the
/// POSIX socket calls. What that gives:
/// - **Two timeouts**: `SetRecvTimeout()` (`DMQ_TCP_RECV_TIMEOUT_MS`) is how long
///   `Receive()` waits for a frame to start, in 10 ms poll slices, so `Close()`
///   ends it promptly; the rest of a started frame may take up to
///   `DMQ_TCP_FRAME_TIMEOUT_MS`, after which the connection is dropped (TCP has
///   no resync point after a partial frame).
/// - **Bounded sends**: a frame waits at most `DMQ_TCP_SEND_TIMEOUT_MS` for room
///   in the send window. A peer that hasn't taken it by then is treated as dead:
///   the connection is shut down, reported, and closed by `Receive()`.
/// - **A fair server**: ready clients are served in turn; a failed `accept()`
///   (descriptor table full) backs off instead of spinning; every dropped or
///   rejected client is logged and reported (`TRANSPORT_ERR_*`).
/// - Log lines and error reports are written with no lock held, so an error
///   handler may use the transport.
///
/// Wire format is byte-for-byte identical to the other TCP transports
/// (`[10-byte DmqHeader][payload]`).

#if !defined(__linux__)
#error LinuxTcpTransport needs Linux (accept4, MSG_NOSIGNAL).
#endif

#include "delegate-mq/port/transport/common/SocketTcpTransport.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

namespace detail {

/// POSIX socket calls for SocketTcpTransport (see common/SocketTcpTransport.h).
struct PosixSocketApi
{
    static constexpr const char* NAME = "LinuxTcpTransport";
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

    static int Socket() { return ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP); }
    static int Bind(int fd, const Addr& sa) { return ::bind(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)); }
    /// Non-blocking listen socket: a connection reset between poll() and
    /// accept() makes accept() fail with EAGAIN (ignored) instead of blocking
    /// Receive(), and so Close(). Accepted sockets stay blocking (accept4()
    /// doesn't inherit O_NONBLOCK).
    static int Listen(int fd, int backlog)
    {
        if (::listen(fd, backlog) != 0)
            return -1;
        const int flags = ::fcntl(fd, F_GETFL, 0);
        return (flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) ? 0 : -1;
    }
    static int Connect(int fd, const Addr& sa)
    {
        if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)) == 0)
            return 0;
        if (errno != EINTR)
            return -1;
        // Interrupted: the connect carries on in the background (calling
        // connect() again would fail with EALREADY). Wait for it to finish.
        struct pollfd p{};
        p.fd = fd;
        p.events = POLLOUT;
        int ready = 0;
        do {
            ready = ::poll(&p, 1, -1);      // a blocking connect() would wait as long
        } while (ready < 0 && errno == EINTR);
        if (ready < 0)
            return -1;
        int err = 0;
        socklen_t len = sizeof(err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
            return -1;
        if (err != 0) {
            errno = err;
            return -1;
        }
        return 0;
    }
    static int Accept(int fd) { return ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC); }
    static void Shutdown(int fd) { (void)::shutdown(fd, SHUT_RDWR); }   // ENOTCONN on a dead socket: harmless
    static void Close(int fd) { (void)::close(fd); }                    // nothing to do if it fails

    static void SetReuseAddr(int fd)
    {
        // Best effort: without it a quick restart may fail to bind (logged then)
        int opt = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    }
    static void SetNoDelay(int fd)
    {
        // Best effort: only latency suffers without it
        int nodelay = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }
    /// Each blocking recv() returns after one poll slice, so ReadExact()
    /// can check Close() and its frame deadline between reads.
    static bool SetRecvSlice(int fd, int ms)
    {
        struct timeval tv{};
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
    }
    /// TCP keepalive on a connection (DMQ_TCP_KEEPALIVE_IDLE_S > 0). Returns
    /// nullptr, or the option the kernel refused (`Errno()` has the reason).
    static const char* SetKeepalive(int fd)
    {
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0)
        int on = 1;
        int idle = dmq::TCP_KEEPALIVE_IDLE_S;
        int intvl = dmq::TCP_KEEPALIVE_INTERVAL_S;
        int cnt = dmq::TCP_KEEPALIVE_COUNT;
        if (::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) != 0) return "SO_KEEPALIVE";
        if (::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) != 0) return "TCP_KEEPIDLE";
        if (::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)) != 0) return "TCP_KEEPINTVL";
        if (::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt)) != 0) return "TCP_KEEPCNT";
#else
        (void)fd;
#endif
        return nullptr;
    }

    /// MSG_NOSIGNAL: a peer that closed gives EPIPE, not a SIGPIPE that ends the process
    static ptrdiff_t SendNoWait(int fd, const char* buf, size_t len) { return ::send(fd, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL); }
    static ptrdiff_t Recv(int fd, char* buf, size_t len) { return ::recv(fd, buf, len, 0); }

    static int Errno() { return errno; }
    static bool IsWouldBlock(int err) { return err == EAGAIN || err == EWOULDBLOCK; }
    static bool IsInterrupted(int err) { return err == EINTR; }

    static int Poll(const int* fds, uint8_t* revents, size_t n, int timeoutMs)
    {
        constexpr size_t MAX_FDS = 1u + dmq::TCP_MAX_CLIENTS;
        if (n > MAX_FDS) {
            errno = EINVAL;
            return -1;
        }
        struct pollfd pfds[MAX_FDS]{};
        for (size_t i = 0; i < n; ++i) {
            pfds[i].fd = fds[i];
            pfds[i].events = POLLIN;
        }
        const int ready = ::poll(pfds, static_cast<nfds_t>(n), timeoutMs);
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
    }

    static void PollWritable(int fd, int timeoutMs)
    {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        (void)::poll(&pfd, 1, timeoutMs);   // the send that follows reports any error
    }
};

} // namespace detail

/// @brief Linux TCP transport supporting SERVER (multi-client) and CLIENT modes.
class LinuxTcpTransport : public SocketTcpTransport<detail::PosixSocketApi>
{
    XALLOCATOR
};

using TcpTransport = LinuxTcpTransport;

} // namespace dmq::transport

#endif // LINUX_TCP_TRANSPORT_H
