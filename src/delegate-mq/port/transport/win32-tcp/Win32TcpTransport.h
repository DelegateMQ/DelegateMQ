#ifndef WIN32_TCP_TRANSPORT_H
#define WIN32_TCP_TRANSPORT_H

/// @file Win32TcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Win32 TCP transport implementation for DelegateMQ.
///
/// @details
/// Implements `ITransport` over TCP with Winsock 2, in CLIENT or SERVER mode;
/// a SERVER serves up to `DMQ_TCP_MAX_CLIENTS` clients at once and broadcasts
/// each `Send()` to all of them. The logic is shared with `LinuxTcpTransport`
/// and the MCU TCP transports (`common/SocketTcpTransport.h`); this header
/// supplies the Winsock calls. See `LinuxTcpTransport.h` for the timeouts,
/// bounded sends and error reporting that gives.
///
/// Winsock must be started first: keep a `dmq::util::NetworkContext`
/// (`extras/util/NetworkConnect.h`) alive in `main()`.
///
/// Connected sockets are non-blocking (Winsock has no per-call
/// `MSG_DONTWAIT`): `Recv()` waits for data one 10 ms slice at a time, as
/// `SO_RCVTIMEO` does on the other stacks, so `Close()` and the frame deadline
/// are seen between reads.
///
/// Wire format is byte-for-byte identical to the other TCP transports
/// (`[10-byte DmqHeader][payload]`).

#if !defined(_WIN32) && !defined(_WIN64)
#error This code must be compiled as a Win32 or Win64 application.
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include "delegate-mq/port/transport/common/SocketTcpTransport.h"

#include <climits>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

namespace detail {

/// Winsock calls for SocketTcpTransport (see common/SocketTcpTransport.h).
/// Sockets are carried as int: Winsock handles are small values in practice,
/// and Socket()/Accept() refuse one that wouldn't fit.
struct WinsockSocketApi
{
    static constexpr const char* NAME = "Win32TcpTransport";
    using Addr = struct sockaddr_in;

    /// How long Recv() waits for data: SocketTcpTransport's poll slice, the
    /// value it passes to SetRecvSlice()
    static constexpr int RECV_SLICE_MS = 10;

    static SOCKET S(int fd) { return static_cast<SOCKET>(fd); }

    static int FromSocket(SOCKET s)
    {
        if (s == INVALID_SOCKET) {
            return -1;
        }
        if (s > static_cast<SOCKET>(INT_MAX)) {
            (void)::closesocket(s);   // can't be carried as an int; never used
            ::WSASetLastError(WSAEMFILE);
            return -1;
        }
        return static_cast<int>(s);
    }

    static bool MakeAddr(const char* addr, uint16_t port, Addr& sa)
    {
        sa = Addr{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        if (addr == nullptr || addr[0] == '\0') {
            sa.sin_addr.s_addr = htonl(INADDR_ANY);
            return true;
        }
        return ::inet_pton(AF_INET, addr, &sa.sin_addr) == 1;
    }

    static int Socket() { return FromSocket(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)); }
    static int Bind(int fd, const Addr& sa) { return ::bind(S(fd), reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)) == 0 ? 0 : -1; }
    /// Non-blocking listen socket: a connection reset between WSAPoll() and
    /// accept() makes accept() fail with WSAEWOULDBLOCK (ignored) instead of
    /// blocking Receive(), and so Close(). Accepted sockets inherit it, which
    /// SetRecvSlice() sets on them anyway.
    static int Listen(int fd, int backlog)
    {
        if (::listen(S(fd), backlog) != 0)
            return -1;
        u_long nonBlocking = 1;
        return ::ioctlsocket(S(fd), FIONBIO, &nonBlocking) == 0 ? 0 : -1;
    }
    static int Connect(int fd, const Addr& sa) { return ::connect(S(fd), reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)) == 0 ? 0 : -1; }
    static int Accept(int fd) { return FromSocket(::accept(S(fd), nullptr, nullptr)); }
    static void Shutdown(int fd) { (void)::shutdown(S(fd), SD_BOTH); }   // WSAENOTCONN on a dead socket: harmless
    static void Close(int fd) { (void)::closesocket(S(fd)); }           // nothing to do if it fails

    static void SetReuseAddr(int fd)
    {
        // Best effort: without it a quick restart may fail to bind (logged then)
        BOOL on = TRUE;
        (void)::setsockopt(S(fd), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    }
    static void SetNoDelay(int fd)
    {
        // Best effort: only latency suffers without it
        BOOL on = TRUE;
        (void)::setsockopt(S(fd), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
    }
    /// Makes a connected socket non-blocking: Recv() then waits one
    /// RECV_SLICE_MS slice itself, and SendNoWait() never blocks.
    static bool SetRecvSlice(int fd, int ms)
    {
        (void)ms;   // always SocketTcpTransport's slice, RECV_SLICE_MS
        u_long nonBlocking = 1;
        return ::ioctlsocket(S(fd), FIONBIO, &nonBlocking) == 0;
    }
    /// TCP keepalive on a connection (DMQ_TCP_KEEPALIVE_IDLE_S > 0). Returns
    /// nullptr, or the option Winsock refused (`Errno()` has the reason).
    static const char* SetKeepalive(int fd)
    {
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0)
        BOOL on = TRUE;
        DWORD idle = dmq::TCP_KEEPALIVE_IDLE_S;
        DWORD intvl = dmq::TCP_KEEPALIVE_INTERVAL_S;
        DWORD cnt = dmq::TCP_KEEPALIVE_COUNT;
        if (::setsockopt(S(fd), SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&on), sizeof(on)) != 0) return "SO_KEEPALIVE";
        if (::setsockopt(S(fd), IPPROTO_TCP, TCP_KEEPIDLE, reinterpret_cast<const char*>(&idle), sizeof(idle)) != 0) return "TCP_KEEPIDLE";
        if (::setsockopt(S(fd), IPPROTO_TCP, TCP_KEEPINTVL, reinterpret_cast<const char*>(&intvl), sizeof(intvl)) != 0) return "TCP_KEEPINTVL";
        if (::setsockopt(S(fd), IPPROTO_TCP, TCP_KEEPCNT, reinterpret_cast<const char*>(&cnt), sizeof(cnt)) != 0) return "TCP_KEEPCNT";
#else
        (void)fd;
#endif
        return nullptr;
    }

    static ptrdiff_t SendNoWait(int fd, const char* buf, size_t len)
    {
        const int n = (len > static_cast<size_t>(INT_MAX)) ? INT_MAX : static_cast<int>(len);
        const int w = ::send(S(fd), buf, n, 0);
        return (w == SOCKET_ERROR) ? -1 : w;
    }
    static ptrdiff_t Recv(int fd, char* buf, size_t len)
    {
        WSAPOLLFD pfd{};
        pfd.fd = S(fd);
        pfd.events = POLLRDNORM;
        const int ready = ::WSAPoll(&pfd, 1, RECV_SLICE_MS);
        if (ready == SOCKET_ERROR) {
            return -1;
        }
        if (ready == 0) {
            ::WSASetLastError(WSAEWOULDBLOCK);   // one slice with no data
            return -1;
        }
        const int n = (len > static_cast<size_t>(INT_MAX)) ? INT_MAX : static_cast<int>(len);
        const int r = ::recv(S(fd), buf, n, 0);
        return (r == SOCKET_ERROR) ? -1 : r;
    }

    static int Errno() { return ::WSAGetLastError(); }
    static bool IsWouldBlock(int err) { return err == WSAEWOULDBLOCK; }
    static bool IsInterrupted(int err) { return err == WSAEINTR; }

    static int Poll(const int* fds, uint8_t* revents, size_t n, int timeoutMs)
    {
        constexpr size_t MAX_FDS = 1u + dmq::TCP_MAX_CLIENTS;
        if (n > MAX_FDS) {
            ::WSASetLastError(WSAEINVAL);
            return -1;
        }
        WSAPOLLFD pfds[MAX_FDS]{};
        for (size_t i = 0; i < n; ++i) {
            pfds[i].fd = S(fds[i]);
            pfds[i].events = POLLRDNORM;
        }
        const int ready = ::WSAPoll(pfds, static_cast<ULONG>(n), timeoutMs);
        if (ready <= 0) {
            for (size_t i = 0; i < n; ++i) revents[i] = 0;
            return (ready == SOCKET_ERROR && ::WSAGetLastError() != WSAEINTR) ? -1 : 0;
        }
        for (size_t i = 0; i < n; ++i) {
            uint8_t r = 0;
            if ((pfds[i].revents & POLLRDNORM) != 0) r |= SOCK_POLL_IN;
            if ((pfds[i].revents & POLLHUP) != 0) r |= SOCK_POLL_HUP;
            if ((pfds[i].revents & (POLLERR | POLLNVAL)) != 0) r |= SOCK_POLL_ERR;
            revents[i] = r;
        }
        return ready;
    }

    static void PollWritable(int fd, int timeoutMs)
    {
        WSAPOLLFD pfd{};
        pfd.fd = S(fd);
        pfd.events = POLLWRNORM;
        (void)::WSAPoll(&pfd, 1, timeoutMs);   // the send that follows reports any error
    }
};

} // namespace detail

/// @brief Win32 TCP transport supporting SERVER (multi-client) and CLIENT modes.
class Win32TcpTransport : public SocketTcpTransport<detail::WinsockSocketApi>
{
    XALLOCATOR
};

using TcpTransport = Win32TcpTransport;

} // namespace dmq::transport

#endif // WIN32_TCP_TRANSPORT_H
