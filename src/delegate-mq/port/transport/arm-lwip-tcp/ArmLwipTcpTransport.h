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
/// - **Interoperable**: Compatible with `LinkNode<ArmLwipTcpTransport>`,
///   `Participant`, `RemoteChannel`, and `ReliableTransport`.

#include "delegate/DelegateOpt.h"
#include "port/transport/common/ITransport.h"
#include "port/transport/common/TransportAck.h"
#include "port/transport/common/DmqHeader.h"
#include "port/transport/common/ITransportMonitor.h"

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

/// @brief lwIP TCP transport supporting SERVER (multi-client) and CLIENT modes.
class ArmLwipTcpTransport : public ITransport
{
public:
    enum class Type
    {
        SERVER,
        CLIENT
    };

    static constexpr size_t BUFFER_SIZE = dmq::TCP_BUFFER_SIZE;
    static constexpr size_t MAX_CLIENTS = dmq::TCP_MAX_CLIENTS;

    ArmLwipTcpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            m_clients[i] = -1;
        }
    }

    ~ArmLwipTcpTransport()
    {
        Close();
    }

    ArmLwipTcpTransport(const ArmLwipTcpTransport&) = delete;
    ArmLwipTcpTransport& operator=(const ArmLwipTcpTransport&) = delete;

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
        } else if (inet_aton(addr, &sa.sin_addr) == 0) {
            DMQ_LOG_ERR("ArmLwipTcpTransport", "invalid IP address: %s", addr);
            return -1;
        }

        if (type == Type::SERVER) {
            int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0) {
                return -1;
            }

            int opt = 1;
            (void)lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

            if (lwip_bind(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
                DMQ_LOG_ERR("ArmLwipTcpTransport", "bind failed (%d)", errno);
                lwip_close(fd);
                return -1;
            }

            if (lwip_listen(fd, static_cast<int>(MAX_CLIENTS)) < 0) {
                DMQ_LOG_ERR("ArmLwipTcpTransport", "listen failed (%d)", errno);
                lwip_close(fd);
                return -1;
            }

            m_listenFd = fd;
            m_roundRobin = 0;
            DMQ_LOG_INF("ArmLwipTcpTransport", "server listening on %u", static_cast<unsigned>(port));
            return 0;
        }

        if (type == Type::CLIENT) {
            int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0) {
                return -1;
            }

            int nodelay = 1;
            (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

            if (lwip_connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
                lwip_close(fd);
                return -1;
            }

            ApplySliceTimeout(fd);
            ApplyKeepalive(fd);
            m_clientFd = fd;
            DMQ_LOG_INF("ArmLwipTcpTransport", "client connected to %s:%u",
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
            (void)lwip_shutdown(m_clientFd, SHUT_RDWR);
            (void)lwip_close(m_clientFd);
            m_clientFd = -1;
        }

        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] >= 0) {
                (void)lwip_shutdown(m_clients[i], SHUT_RDWR);
                (void)lwip_close(m_clients[i]);
                m_clients[i] = -1;
            }
        }

        if (m_listenFd >= 0) {
            (void)lwip_close(m_listenFd);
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
            // Avoid tight spin when a receive loop polls a dropped CLIENT transport
            SleepInterruptible((timeout.count() > 0) ? timeout : std::chrono::milliseconds(10));
            return -1;
        }

        int result = ReceiveClient(clientFd, is, header, timeout);
        if (result == -2) {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_clientFd == clientFd && m_clientFd >= 0) {
                (void)lwip_shutdown(m_clientFd, SHUT_RDWR);
                (void)lwip_close(m_clientFd);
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
#if defined(LWIP_SO_SNDRCVTIMEO_NONSTANDARD) && LWIP_SO_SNDRCVTIMEO_NONSTANDARD
        int ms = POLL_SLICE_MS;
        (void)lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &ms, sizeof(ms));
#else
        struct timeval tv = ToTimeval(std::chrono::milliseconds(POLL_SLICE_MS));
        (void)lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }

    /// @brief TCP keepalive on a connection (DMQ_TCP_KEEPALIVE_IDLE_S > 0).
    static void ApplyKeepalive(int fd)
    {
#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0)
        int on = 1;
        int idle = dmq::TCP_KEEPALIVE_IDLE_S;
        int intvl = dmq::TCP_KEEPALIVE_INTERVAL_S;
        int cnt = dmq::TCP_KEEPALIVE_COUNT;
        (void)lwip_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
        (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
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
            DMQ_LOG_ERR("ArmLwipTcpTransport", "payload too large for static buffer");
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

            int ready = PollSingle(fd, sliceMs);
            if (ready > 0) {
                return ReceiveSocketFrame(fd, is, header);
            }
            if (ready < 0) {
                return (ready == -2) ? -2 : -1;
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

            // Snapshot active client FDs without holding m_mutex across poll/select
            int clientFds[MAX_CLIENTS];
            size_t clientCount = 0;
            {
                const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_listenFd < 0) {
                    return -1;
                }
                for (size_t i = 0; i < MAX_CLIENTS; ++i) {
                    if (m_clients[i] >= 0) {
                        clientFds[clientCount++] = m_clients[i];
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

            bool listenReady = false;
            int readyFd = -1;
            bool readyErr = false;
            int pollRes = PollServer(listenFd, clientFds, clientCount, sliceMs,
                                     listenReady, readyFd, readyErr);
            if (pollRes < 0) {
                return -1;
            }

            if (listenReady) {
                AcceptClient(listenFd);
            }

            if (readyFd >= 0) {
                int result = readyErr ? -2 : ReceiveSocketFrame(readyFd, is, header);
                if (result == -2) {
                    DropServerClient(readyFd);
                    // Continue waiting within remaining timeout for another client or message
                    if (timeout.count() <= 0) {
                        return RECEIVE_NO_DATA;
                    }
                    continue;
                }
                return result;
            }

            if (timeout.count() <= 0) {
                return RECEIVE_NO_DATA;
            }
        }
    }

    void AcceptClient(int listenFd)
    {
        int client = lwip_accept(listenFd, nullptr, nullptr);
        if (client < 0) {
            return;
        }

        int nodelay = 1;
        (void)lwip_setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        ApplySliceTimeout(client);
        ApplyKeepalive(client);

        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_listenFd < 0 || m_closing.load(std::memory_order_acquire)) {
            (void)lwip_close(client);
            return;
        }

        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] < 0) {
                m_clients[i] = client;
                DMQ_LOG_INF("ArmLwipTcpTransport", "accepted client connection (slot %u)",
                            static_cast<unsigned>(i));
                return;
            }
        }

        DMQ_LOG_WRN("ArmLwipTcpTransport", "max clients (%u) reached, rejecting connection",
                    static_cast<unsigned>(MAX_CLIENTS));
        (void)lwip_close(client);
    }

    void DropServerClient(int fd)
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] == fd) {
                (void)lwip_shutdown(fd, SHUT_RDWR);
                (void)lwip_close(fd);
                m_clients[i] = -1;
                DMQ_LOG_WRN("ArmLwipTcpTransport", "client disconnected (slot %u)",
                            static_cast<unsigned>(i));
                break;
            }
        }
    }

    /// @brief Poll a single socket for readability.
    /// @return 1 if readable, 0 on timeout, -2 on socket error/invalid, -1 on poll failure.
    static int PollSingle(int fd, int timeoutMs)
    {
#if defined(LWIP_SOCKET_POLL) && LWIP_SOCKET_POLL
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int ready = lwip_poll(&pfd, 1, timeoutMs);
        if (ready == 0) {
            return 0;
        }
        if (ready < 0) {
            return (errno == EINTR) ? 0 : -1;
        }
        if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
            return -2;
        }
        return ((pfd.revents & (POLLIN | POLLHUP)) != 0) ? 1 : 0;
#else
        fd_set readSet;
        fd_set errSet;
        FD_ZERO(&readSet);
        FD_ZERO(&errSet);
        FD_SET(fd, &readSet);
        FD_SET(fd, &errSet);
        struct timeval tv = ToTimeval(std::chrono::milliseconds(timeoutMs));
        int ready = lwip_select(fd + 1, &readSet, nullptr, &errSet, &tv);
        if (ready == 0) {
            return 0;
        }
        if (ready < 0) {
            return (errno == EINTR) ? 0 : -1;
        }
        if (FD_ISSET(fd, &errSet)) {
            return -2;
        }
        return FD_ISSET(fd, &readSet) ? 1 : 0;
#endif
    }

    /// @brief Poll listenFd and clientFds[] together with fair round-robin client selection.
    int PollServer(int listenFd, const int* clientFds, size_t clientCount, int timeoutMs,
                   bool& listenReady, int& readyFd, bool& readyErr)
    {
        listenReady = false;
        readyFd = -1;
        readyErr = false;

#if defined(LWIP_SOCKET_POLL) && LWIP_SOCKET_POLL
        struct pollfd pfds[1 + MAX_CLIENTS]{};
        pfds[0].fd = listenFd;
        pfds[0].events = POLLIN;
        for (size_t i = 0; i < clientCount; ++i) {
            pfds[1 + i].fd = clientFds[i];
            pfds[1 + i].events = POLLIN;
        }

        int ready = lwip_poll(pfds, static_cast<nfds_t>(1 + clientCount), timeoutMs);
        if (ready == 0) {
            return 0;
        }
        if (ready < 0) {
            return (errno == EINTR) ? 0 : -1;
        }

        if ((pfds[0].revents & POLLIN) != 0) {
            listenReady = true;
        }

        if (clientCount > 0) {
            const size_t start = m_roundRobin % clientCount;
            for (size_t offset = 0; offset < clientCount; ++offset) {
                const size_t idx = (start + offset) % clientCount;
                const auto rev = pfds[1 + idx].revents;
                if ((rev & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
                    readyFd = pfds[1 + idx].fd;
                    readyErr = ((rev & (POLLERR | POLLNVAL)) != 0);
                    m_roundRobin = (idx + 1) % clientCount;
                    break;
                }
            }
        }
        return ready;
#else
        fd_set readSet;
        fd_set errSet;
        FD_ZERO(&readSet);
        FD_ZERO(&errSet);
        FD_SET(listenFd, &readSet);
        int maxFd = listenFd;
        for (size_t i = 0; i < clientCount; ++i) {
            FD_SET(clientFds[i], &readSet);
            FD_SET(clientFds[i], &errSet);
            if (clientFds[i] > maxFd) {
                maxFd = clientFds[i];
            }
        }

        struct timeval tv = ToTimeval(std::chrono::milliseconds(timeoutMs));
        int ready = lwip_select(maxFd + 1, &readSet, nullptr, &errSet, &tv);
        if (ready == 0) {
            return 0;
        }
        if (ready < 0) {
            return (errno == EINTR) ? 0 : -1;
        }

        if (FD_ISSET(listenFd, &readSet)) {
            listenReady = true;
        }

        if (clientCount > 0) {
            const size_t start = m_roundRobin % clientCount;
            for (size_t offset = 0; offset < clientCount; ++offset) {
                const size_t idx = (start + offset) % clientCount;
                const int fd = clientFds[idx];
                if (FD_ISSET(fd, &errSet) || FD_ISSET(fd, &readSet)) {
                    readyFd = fd;
                    readyErr = (FD_ISSET(fd, &errSet) != 0);
                    m_roundRobin = (idx + 1) % clientCount;
                    break;
                }
            }
        }
        return ready;
#endif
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
            DMQ_LOG_WRN("ArmLwipTcpTransport", "invalid frame header, dropping connection");
            return -2;
        }

        // 2. Read exact payload
        const uint16_t payloadSize = header.GetLength();
        if (payloadSize > 0) {
            if (payloadSize > BUFFER_SIZE) {
                DMQ_LOG_WRN("ArmLwipTcpTransport", "frame payload %u exceeds DMQ_TCP_BUFFER_SIZE %u, dropping connection",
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
    /// shut down (not closed: Receive() sees the EOF and cleans up, so a
    /// reused descriptor number can't be closed by mistake), since a partly
    /// written frame leaves the stream unrecoverable.
    bool WriteAll(int fd, const char* buf, size_t len)
    {
        const auto deadline = dmq::Clock::now() + dmq::TCP_SEND_TIMEOUT;
        size_t total = 0;
        while (total < len) {
            if (m_closing.load(std::memory_order_acquire)) {
                return false;
            }
            const ssize_t w = lwip_send(fd, buf + total, len - total, MSG_DONTWAIT);
            if (w > 0) {
                total += static_cast<size_t>(w);
                continue;
            }
            if (w < 0 && errno == EINTR) {
                continue;
            }
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (dmq::Clock::now() < deadline) {
                    PollWritable(fd, POLL_SLICE_MS);
                    continue;
                }
                DMQ_LOG_WRN("ArmLwipTcpTransport", "send stalled (%u of %u bytes in %u ms), dropping connection",
                            static_cast<unsigned>(total), static_cast<unsigned>(len),
                            static_cast<unsigned>(dmq::TCP_SEND_TIMEOUT.count()));
            } else {
                DMQ_LOG_WRN("ArmLwipTcpTransport", "send error %d, dropping connection", errno);
            }
            (void)lwip_shutdown(fd, SHUT_RDWR);
            return false;
        }
        return true;
    }

    /// @brief Wait up to timeoutMs for room to send on fd.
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
        struct timeval tv = ToTimeval(std::chrono::milliseconds(timeoutMs));
        (void)lwip_select(fd + 1, nullptr, &writeSet, nullptr, &tv);
#endif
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
            ssize_t r = lwip_recv(fd, buf + total, len - total, 0);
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
                DMQ_LOG_WRN("ArmLwipTcpTransport", "frame stalled (%u of %u bytes in %u ms), dropping connection",
                            static_cast<unsigned>(total), static_cast<unsigned>(len),
                            static_cast<unsigned>(dmq::TCP_FRAME_TIMEOUT.count()));
                return false;
            }
            DMQ_LOG_WRN("ArmLwipTcpTransport", "recv error %d, dropping connection", errno);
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

using TcpTransport = ArmLwipTcpTransport;

} // namespace dmq::transport

#endif // ARM_LWIP_TCP_TRANSPORT_H
