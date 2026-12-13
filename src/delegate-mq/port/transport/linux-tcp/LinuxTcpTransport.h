#ifndef LINUX_TCP_TRANSPORT_H
#define LINUX_TCP_TRANSPORT_H

/// @file LinuxTcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief Linux TCP transport implementation for DelegateMQ.
/// 
/// @details
/// This class implements the ITransport interface using standard Linux BSD sockets. 
/// It supports both CLIENT and SERVER modes for reliable, stream-based communication.
/// In SERVER mode, it supports multiple simultaneous client connections and broadcasts
/// outgoing messages to all connected participants.
/// 
/// Key Features:
/// 1. **Thread-Safe I/O**: Executes socket operations directly on the calling thread, 
///    relying on OS-level thread safety for concurrent Send/Receive operations.
/// 2. **Low Latency**: Configures `TCP_NODELAY` to disable Nagle's algorithm, optimized 
///    for the small, frequent packets typical of RPC/delegate calls.
/// 3. **Non-Blocking Poll**: Utilizes `select()` in the receive loop to prevent 
///    thread blocking when no data is available, facilitating clean shutdowns.
/// 4. **Multi-Client Multiplexing**: SERVER mode manages a list of clients and 
///    polls them for data using `select()`.
/// 5. **Reliability**: Fully integrated with `TransportMonitor` to handle sequence 
///    tracking and ACK generation.
/// 
/// @note This class is specific to Linux and uses POSIX socket APIs.

#include <cstring>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <errno.h>
#include <vector>
#include <algorithm>
#include <mutex>
#include <thread>

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/TransportError.h"

namespace dmq::transport {

/// @brief A TCP transport implementation for Linux using BSD sockets.
class LinuxTcpTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type { SERVER, CLIENT };

    LinuxTcpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
    }

    ~LinuxTcpTransport() { Close(); }

    LinuxTcpTransport(const LinuxTcpTransport&) = delete;
    LinuxTcpTransport& operator=(const LinuxTcpTransport&) = delete;

    /// @brief Create a TCP transport.
    /// @param type SERVER or CLIENT.
    /// @param addr The IP address string (nullptr allowed for SERVER -> INADDR_ANY).
    /// @param port The TCP port.
    /// @return 0 on success, -1 on failure.
    int Create(Type type, const char* addr, uint16_t port)
    {
        Close();    // a second Create() replaces the sockets instead of leaking them

        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_type = type;

        sockaddr_in srv_addr{};
        srv_addr.sin_family = AF_INET;
        srv_addr.sin_port = htons(port);
        if (addr == nullptr || addr[0] == '\0') {
            if (type == Type::SERVER) {
                srv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
            } else {
                return -1;
            }
        } else if (inet_aton(addr, &srv_addr.sin_addr) == 0) {
            DMQ_LOG_ERR("LinuxTcpTransport", "invalid IP address: %s", addr);
            return -1;
        }

        m_socket = socket(AF_INET, SOCK_STREAM, 0);
        if (m_socket < 0) return -1;

        // Set TCP_NODELAY to disable Nagle's algorithm for low-latency RPC
        int flag = 1;
        setsockopt(m_socket, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(int));

        if (type == Type::SERVER) {
            int opt = 1;
            setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
            if (bind(m_socket, reinterpret_cast<struct sockaddr*>(&srv_addr), sizeof(srv_addr)) < 0) { Close(); return -1; }
            if (listen(m_socket, 5) < 0) { Close(); return -1; }
        }
        else if (type == Type::CLIENT) {
            if (connect(m_socket, reinterpret_cast<struct sockaddr*>(&srv_addr), sizeof(srv_addr)) < 0) { Close(); return -1; }
            m_connFd = m_socket;

            struct timeval tv = ToTimeval(m_recvTimeout);
            setsockopt(m_connFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
        else {
            Close();
            return -1;
        }

        return 0;
    }

    /// @brief Close all sockets and clean up.
    void Close()
    {
        // Receive() reads without m_mutex (Send() must not wait behind it), so
        // a descriptor can't be closed while a read is on it: the number could
        // be reused at once and the read would consume another socket's bytes.
        // shutdown() first wakes a blocked read, then m_recvMutex waits for
        // Receive() to leave before the descriptors are closed.
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_connFd >= 0) shutdown(m_connFd, SHUT_RDWR);
            for (auto s : m_serverClients) shutdown(s, SHUT_RDWR);
            if (m_socket >= 0) shutdown(m_socket, SHUT_RDWR);
        }
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);

        // Close Connected Socket
        if (m_connFd >= 0)
        {
            shutdown(m_connFd, SHUT_RDWR);
            if (m_connFd != m_socket)
            {
                close(m_connFd);
            }
        }

        // Close all server-accepted clients
        for (auto s : m_serverClients) {
            shutdown(s, SHUT_RDWR);
            close(s);
        }
        m_serverClients.clear();

        // Close Listen Socket
        if (m_socket >= 0) 
        {
            shutdown(m_socket, SHUT_RDWR);
            close(m_socket);
        }

        m_connFd = m_socket = -1;
    }

    /// @brief Set the receive timeout for all active sockets.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_recvTimeout = (timeout.count() < 0) ? std::chrono::milliseconds(0) : timeout;
        struct timeval tv = ToTimeval(m_recvTimeout);

        if (m_connFd >= 0)
        {
            setsockopt(m_connFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
        for (auto s : m_serverClients) {
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
    }

    /// @brief Send data over the TCP link.
    /// @details In SERVER mode, this broadcasts to all connected clients.
    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        // m_mutex guards m_sendBuffer and keeps frames from different threads
        // (including ACKs written by Receive()) from interleaving on the stream.
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type == Type::CLIENT) {
            return SendToSocket(m_connFd, os, header);
        } else {
            int lastErr = 0;
            for (auto fd : m_serverClients) {
                if (SendToSocket(fd, os, header) != 0) lastErr = -1;
            }
            return lastErr;
        }
    }

    /// @brief Receive data from the TCP link.
    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        std::chrono::milliseconds idle{0};
        {
            // Held for the whole receive: Close() waits on it before closing
            // the descriptors this call reads (see Close()).
            const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            const int rc = ReceiveLocked(is, header, idle);
            if (idle.count() == 0) return rc;
        }
        // The connection was dropped. Wait out one receive timeout before
        // reporting it again, so a caller polling in a tight loop
        // (RemoteDispatcher's receive thread) doesn't spin. Not under
        // m_recvMutex, so Close() doesn't wait for the sleep.
        std::this_thread::sleep_for(idle);
        return -1;
    }

    /// @brief True if a CLIENT is connected, or a SERVER has at least one client.
    /// @note A connection is known lost once Receive() sees it close.
    bool IsConnected()
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type == Type::CLIENT) {
            return m_connFd >= 0;
        }
        return !m_serverClients.empty();
    }

    void SetTransportMonitor(ITransportMonitor* tm) {
        m_transportMonitor = tm;
    }
    void SetSendTransport(ITransport* st) {
        m_sendTransport = st;
    }
    void SetRecvTransport(ITransport* rt) {
        m_recvTransport = rt;
    }

private:
    /// @brief Receive() body, under m_recvMutex. Sets idle (and returns -1)
    /// when a CLIENT has no connection, for the caller to sleep unlocked.
    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header, std::chrono::milliseconds& idle)
    {
        Type type;
        int connFd = -1;
        std::chrono::milliseconds timeout{2000};
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            type = m_type;
            connFd = m_connFd;
            timeout = m_recvTimeout;
        }

        if (type == Type::SERVER) {
            return ReceiveServer(is, header);
        } else {
            if (connFd < 0) {
                idle = (timeout.count() > 0) ? timeout : std::chrono::milliseconds(10);
                return -1;
            }
            int result = ReceiveSocket(connFd, is, header, false);
            if (result == -2) {
                // Disconnected, or the stream lost framing (bad header, partial
                // frame). Either way nothing more on it can be trusted. Close it.
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_connFd == connFd && m_connFd >= 0) {
                    shutdown(m_connFd, SHUT_RDWR);
                    close(m_connFd);
                    m_connFd = m_socket = -1;
                }
            }
            return result;
        }
    }

    static struct timeval ToTimeval(std::chrono::milliseconds timeout)
    {
        struct timeval tv{};
        if (timeout.count() > 0) {
            tv.tv_sec = static_cast<decltype(tv.tv_sec)>(timeout.count() / 1000);
            tv.tv_usec = static_cast<decltype(tv.tv_usec)>((timeout.count() % 1000) * 1000);
        }
        return tv;
    }

    /// @brief Internal helper to send to a specific socket.
    int SendToSocket(int fd, const dmq::ByteWriter& os, const DmqHeader& header) {
        if (fd < 0 || os.fail()) return -1;

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            DMQ_LOG_ERR("LinuxTcpTransport", "payload too large for static buffer");
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer);

        // Copy payload after header
        if (payloadLen > 0) {
            memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;

        return WriteAll(fd, m_sendBuffer, totalSize) ? 0 : -1;
    }

    /// @brief Internal helper to handle server-side multiplexing.
    int ReceiveServer(dmq::ByteReader& is, DmqHeader& header) {
        int listenFd = -1;
        std::chrono::milliseconds timeout{2000};
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            listenFd = m_socket;
            timeout = m_recvTimeout;
        }
        if (listenFd < 0) {
            return -1;
        }

        // 1. Lazy Accept: Check for new client connections
        struct pollfd listenPfd{};
        listenPfd.fd = listenFd;
        listenPfd.events = POLLIN;
        if (poll(&listenPfd, 1, 1) > 0 && (listenPfd.revents & POLLIN)) {
            int client = accept(listenFd, nullptr, nullptr);
            if (client >= 0) {
                int flag = 1;
                setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(int));
                struct timeval t = ToTimeval(timeout);
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_socket >= 0) {
                    m_serverClients.push_back(client);
                } else {
                    close(client);
                }
            }
        }

        // 2. Snapshot connected clients and poll without holding m_mutex
        // (m_recvMutex, held by Receive(), keeps Close() from closing them)
        std::vector<struct pollfd> pfds;
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_serverClients.empty()) return RECEIVE_NO_DATA;
            pfds.reserve(m_serverClients.size());
            for (auto s : m_serverClients) {
                struct pollfd pfd{};
                pfd.fd = s;
                pfd.events = POLLIN;
                pfds.push_back(pfd);
            }
        }

        if (poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 1) > 0) {
            for (const auto& pfd : pfds) {
                if (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                    int result = (pfd.revents & (POLLERR | POLLNVAL))
                        ? -2
                        : ReceiveSocket(pfd.fd, is, header, true);
                    if (result == -2) {
                        // Disconnected, or lost framing (bad header): drop this client.
                        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                        auto it = std::find(m_serverClients.begin(), m_serverClients.end(), pfd.fd);
                        if (it != m_serverClients.end()) {
                            shutdown(*it, SHUT_RDWR);
                            close(*it);
                            m_serverClients.erase(it);
                        }
                        continue;
                    }
                    return result;
                }
            }
        }
        return RECEIVE_NO_DATA;
    }

    /// @brief Internal helper to read from a specific socket and parse DMQ protocol.
    int ReceiveSocket(int fd, dmq::ByteReader& is, DmqHeader& header, bool alreadyPolled) {
        if (fd < 0) return -1;

        if (!alreadyPolled) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int ready = poll(&pfd, 1, 1);
            if (ready == 0) return RECEIVE_NO_DATA;
            if (ready < 0) return (errno == EINTR) ? RECEIVE_NO_DATA : -1;
            if (pfd.revents & (POLLERR | POLLNVAL)) return -2;
        }

        // 1. Read Header
        char headerBuf[DmqHeader::HEADER_SIZE];
        if (!ReadExact(fd, headerBuf, DmqHeader::HEADER_SIZE)) return -2; // Disconnected

        // Parse Header (Convert Network -> Host)
        header.Decode(headerBuf);

        // A stream has no resync point: after a bad header (or a payload we
        // can't hold and so can't skip), the next bytes aren't a header either.
        // Report it like a disconnect (-2) so the connection is dropped.
        if (!header.IsValid()) {
            DMQ_LOG_WRN("LinuxTcpTransport", "invalid frame header, dropping connection");
            dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, 0, 0, 0, "LinuxTcpTransport");
            return -2;
        }

        // 2. Read Payload
        uint16_t payloadSize = header.GetLength();
        if (payloadSize > 0) {
            if (payloadSize > BUFFER_SIZE) {
                DMQ_LOG_WRN("LinuxTcpTransport", "frame payload %u exceeds the %u-byte buffer, dropping connection",
                            static_cast<unsigned>(payloadSize), static_cast<unsigned>(BUFFER_SIZE));
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, static_cast<int>(payloadSize), 0, 0, "LinuxTcpTransport");
                return -2;
            }
            if (!ReadExact(fd, m_recvBuffer, payloadSize)) return -2;
            is.assign(m_recvBuffer, payloadSize);
        }

        // 3. Handle Acknowledgment
        // ACK step (common/TransportAck.h). The ACK goes back on this client's
        // socket, not through Send()
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            bool sent = false;
            int err = 0;
            {
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);  // don't interleave with Send()
                sent = WriteAll(fd, ackBuf, DmqHeader::HEADER_SIZE);
                err = errno;
            }
            if (!sent)
                ReportAckFailed(header.GetSeqNum(), err, "LinuxTcpTransport");
        }
        return 0;
    }

    /// @brief Write all 'len' bytes; a short write would otherwise leave half a
    /// frame on the stream. Uses MSG_NOSIGNAL to prevent SIGPIPE process termination.
    bool WriteAll(int fd, const char* buf, size_t len)
    {
        size_t total = 0;
        while (total < len) {
            ssize_t w = send(fd, buf + total, len - total, MSG_NOSIGNAL);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return false;
            total += static_cast<size_t>(w);
        }
        return true;
    }

    /// @brief Read exactly 'len' bytes from the socket.
    bool ReadExact(int fd, char* buf, size_t len)
    {
        size_t total = 0;
        while (total < len) {
            ssize_t r = read(fd, buf + total, len - total);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return false;
            total += static_cast<size_t>(r);
        }
        return true;
    }

    int m_socket = -1;
    int m_connFd = -1;
    std::vector<int> m_serverClients;
    static constexpr size_t BUFFER_SIZE = 4096;
    char m_recvBuffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    std::chrono::milliseconds m_recvTimeout{2000};
    Type m_type = Type::SERVER;
    
    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;
    dmq::RecursiveMutex m_mutex;       // sockets, client list, send buffer
    dmq::RecursiveMutex m_recvMutex;   // held by Receive(); lock order m_recvMutex, then m_mutex
};

using TcpTransport = LinuxTcpTransport;

} // namespace dmq::transport

#endif // LINUX_TCP_TRANSPORT_H
