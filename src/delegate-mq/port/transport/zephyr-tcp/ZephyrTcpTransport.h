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
/// - `CONFIG_NET_CONTEXT_RCVTIMEO=y`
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

#include "delegate/DelegateOpt.h"
#include "port/transport/common/ITransport.h"
#include "port/transport/common/TransportAck.h"
#include "port/transport/common/DmqHeader.h"
#include "port/transport/common/ITransportMonitor.h"

#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>

#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0) && !defined(CONFIG_NET_TCP_KEEPALIVE)
    #error "DMQ_TCP_KEEPALIVE_IDLE_S needs CONFIG_NET_TCP_KEEPALIVE=y in prj.conf"
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>

namespace dmq::transport {

/// @brief Zephyr RTOS TCP transport supporting SERVER (multi-client) and CLIENT modes.
class ZephyrTcpTransport : public ITransport
{
public:
    enum class Type
    {
        SERVER,
        CLIENT
    };

    static constexpr size_t BUFFER_SIZE = dmq::TCP_BUFFER_SIZE;
    static constexpr size_t MAX_CLIENTS = dmq::TCP_MAX_CLIENTS;

    ZephyrTcpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            m_clients[i] = -1;
        }
    }

    ~ZephyrTcpTransport()
    {
        Close();
    }

    ZephyrTcpTransport(const ZephyrTcpTransport&) = delete;
    ZephyrTcpTransport& operator=(const ZephyrTcpTransport&) = delete;

    /// @brief Create a TCP transport in SERVER or CLIENT mode.
    /// @param type SERVER (bind + listen) or CLIENT (connect to remote server).
    /// @param addr IPv4 address string (nullptr or "" allowed for SERVER -> INADDR_ANY).
    /// @param port TCP port number (host byte order).
    /// @return 0 on success, -1 on failure.
    int Create(Type type, const char* addr, uint16_t port)
    {
        Close();

        const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_closing.store(false, std::memory_order_release);
        m_type = type;

        struct sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);

        if (addr == nullptr || addr[0] == '\0') {
            if (type == Type::SERVER) {
                sa.sin_addr.s_addr = htonl(INADDR_ANY);
            } else {
                return -1;
            }
        } else if (zsock_inet_pton(AF_INET, addr, &sa.sin_addr) != 1) {
            DMQ_LOG_ERR("ZephyrTcpTransport", "invalid IP address: %s", addr);
            return -1;
        }

        if (type == Type::SERVER) {
            int fd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0) {
                return -1;
            }

            int opt = 1;
            (void)zsock_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

            if (zsock_bind(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
                DMQ_LOG_ERR("ZephyrTcpTransport", "bind failed (%d)", errno);
                (void)zsock_close(fd);
                return -1;
            }

            if (zsock_listen(fd, static_cast<int>(MAX_CLIENTS)) < 0) {
                DMQ_LOG_ERR("ZephyrTcpTransport", "listen failed (%d)", errno);
                (void)zsock_close(fd);
                return -1;
            }

            m_listenFd = fd;
            m_roundRobin = 0;
            DMQ_LOG_INF("ZephyrTcpTransport", "server listening on %u", static_cast<unsigned>(port));
            return 0;
        }

        if (type == Type::CLIENT) {
            int fd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0) {
                return -1;
            }

#ifdef TCP_NODELAY
            int nodelay = 1;
            (void)zsock_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#endif

            if (zsock_connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
                (void)zsock_close(fd);
                return -1;
            }

            ApplySliceTimeout(fd);
            ApplyKeepalive(fd);
            m_clientFd = fd;
            DMQ_LOG_INF("ZephyrTcpTransport", "client connected to %s:%u",
                        addr ? addr : "", static_cast<unsigned>(port));
            return 0;
        }

        return -1;
    }

    /// @brief Close all sockets and unblock any in-progress Receive().
    void Close()
    {
        m_closing.store(true, std::memory_order_release);

        const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);

        if (m_clientFd >= 0) {
            (void)zsock_shutdown(m_clientFd, ZSOCK_SHUT_RDWR);
            (void)zsock_close(m_clientFd);
            m_clientFd = -1;
        }

        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] >= 0) {
                (void)zsock_shutdown(m_clients[i], ZSOCK_SHUT_RDWR);
                (void)zsock_close(m_clients[i]);
                m_clients[i] = -1;
            }
        }

        if (m_listenFd >= 0) {
            (void)zsock_close(m_listenFd);
            m_listenFd = -1;
        }

        m_closing.store(false, std::memory_order_release);
    }

    /// @brief Set how long Receive() waits for a frame to start (0 = poll once).
    /// @note Once a frame has started, the rest of it may take up to
    ///       `DMQ_TCP_FRAME_TIMEOUT_MS`, whatever this is set to.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_recvTimeout = (timeout.count() < 0) ? std::chrono::milliseconds(0) : timeout;
    }

    /// @brief Returns true if CLIENT is connected or SERVER has at least one client.
    bool IsConnected()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type == Type::CLIENT) {
            return m_clientFd >= 0;
        }
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] >= 0) {
                return true;
            }
        }
        return false;
    }

    /// @brief Returns number of currently connected peer sockets (0..1 for CLIENT, 0..MAX_CLIENTS for SERVER).
    size_t GetClientCount()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type == Type::CLIENT) {
            return (m_clientFd >= 0) ? 1u : 0u;
        }
        size_t count = 0;
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] >= 0) {
                ++count;
            }
        }
        return count;
    }

    /// @brief Send a framed DelegateMQ message over TCP.
    /// @details In SERVER mode, broadcasts to all connected clients.
    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail()) {
            return -1;
        }

        if (m_type == Type::CLIENT) {
            return SendToSocket(m_clientFd, os, header);
        }

        int lastErr = 0;
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] >= 0) {
                if (SendToSocket(m_clients[i], os, header) != 0) {
                    lastErr = -1;
                }
            }
        }
        return lastErr;
    }

    /// @brief Receive one DelegateMQ frame over TCP.
    /// @return 0 on frame received, RECEIVE_NO_DATA (1) on timeout, -1 on error, -2 on disconnect/framing loss.
    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);

        const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        if (m_closing.load(std::memory_order_acquire)) {
            return -1;
        }

        Type type = Type::SERVER;
        int clientFd = -1;
        std::chrono::milliseconds timeout = dmq::TCP_RECV_TIMEOUT;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            type = m_type;
            clientFd = m_clientFd;
            timeout = m_recvTimeout;
        }

        if (type == Type::SERVER) {
            return ReceiveServer(is, header, timeout);
        }

        if (clientFd < 0) {
            SleepInterruptible((timeout.count() > 0) ? timeout : std::chrono::milliseconds(10));
            return -1;
        }

        int result = ReceiveClient(clientFd, is, header, timeout);
        if (result == -2) {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_clientFd == clientFd && m_clientFd >= 0) {
                (void)zsock_shutdown(m_clientFd, ZSOCK_SHUT_RDWR);
                (void)zsock_close(m_clientFd);
                m_clientFd = -1;
            }
        }
        return result;
    }

    void SetTransportMonitor(ITransportMonitor* tm) { m_transportMonitor = tm; }
    void SetSendTransport(ITransport* st) { m_sendTransport = st; }
    void SetRecvTransport(ITransport* rt) { m_recvTransport = rt; }

private:
    static constexpr int POLL_SLICE_MS = 10;

    static struct timeval ToTimeval(std::chrono::milliseconds timeout)
    {
        struct timeval tv{};
        if (timeout.count() > 0) {
            tv.tv_sec = static_cast<decltype(tv.tv_sec)>(timeout.count() / 1000);
            tv.tv_usec = static_cast<decltype(tv.tv_usec)>((timeout.count() % 1000) * 1000);
        }
        return tv;
    }

    /// @brief Each blocking recv() returns after one poll slice, so ReadExact()
    /// can check m_closing and its frame deadline between reads.
    static void ApplySliceTimeout(int fd)
    {
        struct timeval tv = ToTimeval(std::chrono::milliseconds(POLL_SLICE_MS));
        (void)zsock_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    /// @brief TCP keepalive on a connection (DMQ_TCP_KEEPALIVE_IDLE_S > 0).
    static void ApplyKeepalive(int fd)
    {
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0)
        int on = 1;
        int idle = dmq::TCP_KEEPALIVE_IDLE_S;
        int intvl = dmq::TCP_KEEPALIVE_INTERVAL_S;
        int cnt = dmq::TCP_KEEPALIVE_COUNT;
        (void)zsock_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
        (void)zsock_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        (void)zsock_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        (void)zsock_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#else
        (void)fd;
#endif
    }

    void SleepInterruptible(std::chrono::milliseconds dur)
    {
        auto remaining = dur.count();
        while (remaining > 0 && !m_closing.load(std::memory_order_acquire)) {
            const auto step = (remaining > POLL_SLICE_MS) ? POLL_SLICE_MS : remaining;
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(step));
            remaining -= step;
        }
    }

    int SendToSocket(int fd, const dmq::ByteWriter& os, const DmqHeader& header)
    {
        if (fd < 0 || os.fail()) {
            return -1;
        }

        if (os.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            DMQ_LOG_ERR("ZephyrTcpTransport", "payload too large for static buffer");
            return -1;
        }

        const uint16_t payloadLen = static_cast<uint16_t>(os.size());

        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer);

        if (payloadLen > 0) {
            std::memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, os.data(), payloadLen);
        }

        const size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;
        return WriteAll(fd, m_sendBuffer, totalSize) ? 0 : -1;
    }

    int ReceiveClient(int fd, dmq::ByteReader& is, DmqHeader& header, std::chrono::milliseconds timeout)
    {
        const auto deadline = dmq::Clock::now() + timeout;

        for (;;) {
            if (m_closing.load(std::memory_order_acquire)) {
                return -1;
            }

            int sliceMs = 0;
            if (timeout.count() > 0) {
                const auto now = dmq::Clock::now();
                if (now >= deadline) {
                    return RECEIVE_NO_DATA;
                }
                const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                sliceMs = static_cast<int>((remMs > POLL_SLICE_MS) ? POLL_SLICE_MS : (remMs > 0 ? remMs : 1));
            }

            struct zsock_pollfd pfd{};
            pfd.fd = fd;
            pfd.events = ZSOCK_POLLIN;
            int ready = zsock_poll(&pfd, 1, sliceMs);
            if (ready > 0) {
                if ((pfd.revents & (ZSOCK_POLLERR | ZSOCK_POLLNVAL)) != 0) {
                    return -2;
                }
                if ((pfd.revents & (ZSOCK_POLLIN | ZSOCK_POLLHUP)) != 0) {
                    return ReceiveSocketFrame(fd, is, header);
                }
            } else if (ready < 0) {
                if (errno != EINTR) {
                    return -1;
                }
            }

            if (timeout.count() <= 0) {
                return RECEIVE_NO_DATA;
            }
        }
    }

    int ReceiveServer(dmq::ByteReader& is, DmqHeader& header, std::chrono::milliseconds timeout)
    {
        int listenFd = -1;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            listenFd = m_listenFd;
        }
        if (listenFd < 0) {
            return -1;
        }

        const auto deadline = dmq::Clock::now() + timeout;

        for (;;) {
            if (m_closing.load(std::memory_order_acquire)) {
                return -1;
            }

            struct zsock_pollfd pfds[1 + MAX_CLIENTS]{};
            pfds[0].fd = listenFd;
            pfds[0].events = ZSOCK_POLLIN;
            size_t clientCount = 0;
            {
                const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_listenFd < 0) {
                    return -1;
                }
                for (size_t i = 0; i < MAX_CLIENTS; ++i) {
                    if (m_clients[i] >= 0) {
                        pfds[1 + clientCount].fd = m_clients[i];
                        pfds[1 + clientCount].events = ZSOCK_POLLIN;
                        ++clientCount;
                    }
                }
            }

            int sliceMs = 0;
            if (timeout.count() > 0) {
                const auto now = dmq::Clock::now();
                if (now >= deadline) {
                    return RECEIVE_NO_DATA;
                }
                const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                sliceMs = static_cast<int>((remMs > POLL_SLICE_MS) ? POLL_SLICE_MS : (remMs > 0 ? remMs : 1));
            }

            int ready = zsock_poll(pfds, static_cast<int>(1u + clientCount), sliceMs);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }

            if (ready > 0) {
                if ((pfds[0].revents & ZSOCK_POLLIN) != 0) {
                    AcceptClient(listenFd);
                }

                if (clientCount > 0) {
                    const size_t start = m_roundRobin % clientCount;
                    for (size_t offset = 0; offset < clientCount; ++offset) {
                        const size_t idx = (start + offset) % clientCount;
                        const auto rev = pfds[1 + idx].revents;
                        if ((rev & (ZSOCK_POLLIN | ZSOCK_POLLHUP | ZSOCK_POLLERR | ZSOCK_POLLNVAL)) != 0) {
                            const int fd = pfds[1 + idx].fd;
                            m_roundRobin = (idx + 1) % clientCount;
                            int result = ((rev & (ZSOCK_POLLERR | ZSOCK_POLLNVAL)) != 0)
                                ? -2
                                : ReceiveSocketFrame(fd, is, header);
                            if (result == -2) {
                                DropServerClient(fd);
                                break;
                            }
                            return result;
                        }
                    }
                }
            }

            if (timeout.count() <= 0) {
                return RECEIVE_NO_DATA;
            }
        }
    }

    void AcceptClient(int listenFd)
    {
        int client = zsock_accept(listenFd, nullptr, nullptr);
        if (client < 0) {
            return;
        }

#ifdef TCP_NODELAY
        int nodelay = 1;
        (void)zsock_setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#endif
        ApplySliceTimeout(client);
        ApplyKeepalive(client);

        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_listenFd < 0 || m_closing.load(std::memory_order_acquire)) {
            (void)zsock_close(client);
            return;
        }

        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] < 0) {
                m_clients[i] = client;
                DMQ_LOG_INF("ZephyrTcpTransport", "accepted client connection (slot %u)",
                            static_cast<unsigned>(i));
                return;
            }
        }

        DMQ_LOG_WRN("ZephyrTcpTransport", "max clients (%u) reached, rejecting connection",
                    static_cast<unsigned>(MAX_CLIENTS));
        (void)zsock_close(client);
    }

    void DropServerClient(int fd)
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] == fd) {
                (void)zsock_shutdown(fd, ZSOCK_SHUT_RDWR);
                (void)zsock_close(fd);
                m_clients[i] = -1;
                DMQ_LOG_WRN("ZephyrTcpTransport", "client disconnected (slot %u)",
                            static_cast<unsigned>(i));
                break;
            }
        }
    }

    int ReceiveSocketFrame(int fd, dmq::ByteReader& is, DmqHeader& header)
    {
        if (fd < 0) {
            return -1;
        }

        // The whole frame, once started, must arrive within DMQ_TCP_FRAME_TIMEOUT_MS
        const auto deadline = dmq::Clock::now() + dmq::TCP_FRAME_TIMEOUT;

        // 1. Read exact 10-byte DmqHeader
        char headerBuf[DmqHeader::HEADER_SIZE];
        if (!ReadExact(fd, headerBuf, DmqHeader::HEADER_SIZE, deadline)) {
            return -2;
        }

        header.Decode(headerBuf);
        if (!header.IsValid()) {
            DMQ_LOG_WRN("ZephyrTcpTransport", "invalid frame header, dropping connection");
            return -2;
        }

        // 2. Read exact payload
        const uint16_t payloadSize = header.GetLength();
        if (payloadSize > 0) {
            if (payloadSize > BUFFER_SIZE) {
                DMQ_LOG_WRN("ZephyrTcpTransport", "frame payload %u exceeds DMQ_TCP_BUFFER_SIZE %u, dropping connection",
                            static_cast<unsigned>(payloadSize), static_cast<unsigned>(BUFFER_SIZE));
                return -2;
            }
            if (!ReadExact(fd, m_recvBuffer, payloadSize, deadline)) {
                return -2;
            }
            is.assign(m_recvBuffer, payloadSize);
        }

        // 3. ACK step (common/TransportAck.h): write ACK back on this peer's socket
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            (void)WriteAll(fd, ackBuf, DmqHeader::HEADER_SIZE);
        }

        return 0;
    }

    /// @brief Write a whole frame within DMQ_TCP_SEND_TIMEOUT_MS: non-blocking
    /// sends, waiting for room in 10 ms poll slices so Close() is seen promptly.
    /// @return false if the frame couldn't be written. The connection is then
    /// shut down (not closed: Receive() sees the EOF and cleans up), since a
    /// partly written frame leaves the stream unrecoverable.
    bool WriteAll(int fd, const char* buf, size_t len)
    {
        const auto deadline = dmq::Clock::now() + dmq::TCP_SEND_TIMEOUT;
        size_t total = 0;
        while (total < len) {
            if (m_closing.load(std::memory_order_acquire)) {
                return false;
            }
            const ssize_t w = zsock_send(fd, buf + total, len - total, ZSOCK_MSG_DONTWAIT);
            if (w > 0) {
                total += static_cast<size_t>(w);
                continue;
            }
            if (w < 0 && errno == EINTR) {
                continue;
            }
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (dmq::Clock::now() < deadline) {
                    struct zsock_pollfd pfd{};
                    pfd.fd = fd;
                    pfd.events = ZSOCK_POLLOUT;
                    (void)zsock_poll(&pfd, 1, POLL_SLICE_MS);
                    continue;
                }
                DMQ_LOG_WRN("ZephyrTcpTransport", "send stalled (%u of %u bytes in %u ms), dropping connection",
                            static_cast<unsigned>(total), static_cast<unsigned>(len),
                            static_cast<unsigned>(dmq::TCP_SEND_TIMEOUT.count()));
            } else {
                DMQ_LOG_WRN("ZephyrTcpTransport", "send error %d, dropping connection", errno);
            }
            (void)zsock_shutdown(fd, ZSOCK_SHUT_RDWR);
            return false;
        }
        return true;
    }

    /// @brief Read exactly `len` bytes of a frame by `deadline`, one poll slice
    /// per recv() so Close() is seen promptly.
    /// @return false on Close(), the peer closing, a socket error, or the deadline.
    bool ReadExact(int fd, char* buf, size_t len, dmq::Clock::time_point deadline)
    {
        size_t total = 0;
        while (total < len) {
            if (m_closing.load(std::memory_order_acquire)) {
                return false;
            }
            ssize_t r = zsock_recv(fd, buf + total, len - total, 0);
            if (r > 0) {
                total += static_cast<size_t>(r);
                continue;
            }
            if (r == 0) {
                return false;   // peer closed (the caller logs the disconnect)
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (dmq::Clock::now() < deadline) {
                    continue;   // one slice with no data: keep waiting
                }
                DMQ_LOG_WRN("ZephyrTcpTransport", "frame stalled (%u of %u bytes in %u ms), dropping connection",
                            static_cast<unsigned>(total), static_cast<unsigned>(len),
                            static_cast<unsigned>(dmq::TCP_FRAME_TIMEOUT.count()));
                return false;
            }
            DMQ_LOG_WRN("ZephyrTcpTransport", "recv error %d, dropping connection", errno);
            return false;
        }
        return true;
    }

    int m_listenFd = -1;
    int m_clientFd = -1;
    int m_clients[MAX_CLIENTS];
    size_t m_roundRobin = 0;

    char m_recvBuffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };

    std::chrono::milliseconds m_recvTimeout{ dmq::TCP_RECV_TIMEOUT };
    Type m_type = Type::SERVER;
    std::atomic<bool> m_closing{ false };

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    dmq::RecursiveMutex m_mutex;      ///< Socket setup, client table, and Send() serialization
    dmq::RecursiveMutex m_recvMutex;  ///< Held by Receive(); lock order: m_recvMutex -> m_mutex
};

using TcpTransport = ZephyrTcpTransport;

} // namespace dmq::transport

#endif // ZEPHYR_TCP_TRANSPORT_H
