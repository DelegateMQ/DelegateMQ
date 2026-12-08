#ifndef WIN32_TCP_TRANSPORT_H
#define WIN32_TCP_TRANSPORT_H

/// @file Win32TcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief Win32 TCP transport implementation for DelegateMQ.
/// 
/// @details
/// This class implements the ITransport interface using Windows Sockets (Winsock2). 
/// It supports both CLIENT and SERVER modes for transmitting serialized delegate data.
/// In SERVER mode, it supports multiple simultaneous client connections and broadcasts
/// outgoing messages to all connected participants.
/// 
/// Key Features:
/// 1. **Direct I/O**: Executes socket operations directly on the calling thread, 
///    relying on OS-level thread safety to avoid deadlocks.
/// 2. **Reliability Support**: Integrates with `TransportMonitor` to track sequence 
///    numbers and acknowledge (ACK) receipts.
/// 3. **Non-Blocking I/O**: Utilizes `select()` in the receive loop to prevent 
///    thread blocking when no data is available, facilitating clean shutdowns.
/// 4. **Multi-Client Multiplexing**: SERVER mode manages a list of clients and 
///    polls them for data using `select()`.
/// 5. **Socket Management**: Use WinsockConnect class in main() for `WSAStartup` and 
///    socket creation/cleanup.

#if !defined(_WIN32) && !defined(_WIN64)
#error This code must be compiled as a Win32 or Win64 application.
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/TransportError.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include <windows.h>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <mutex>
#include <thread>

namespace dmq::transport {

/// @brief A TCP transport implementation for Win32 using Winsock.
class Win32TcpTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type
    {
        SERVER,
        CLIENT
    };

    Win32TcpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
    }

    ~Win32TcpTransport()
    {
        Close();
    }

    Win32TcpTransport(const Win32TcpTransport&) = delete;
    Win32TcpTransport& operator=(const Win32TcpTransport&) = delete;

    /// @brief Create a TCP transport.
    /// @param type SERVER or CLIENT.
    /// @param addr The IP address string (nullptr allowed for SERVER -> INADDR_ANY).
    /// @param port The TCP port.
    /// @return 0 on success, -1 on failure.
    int Create(Type type, LPCSTR addr, USHORT port)
    {
        Close();    // a second Create() replaces the sockets instead of leaking them

        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_type = type;

        sockaddr_in service{};
        service.sin_family = AF_INET;
        service.sin_port = htons(port);
        if (addr == nullptr || addr[0] == '\0') {
            if (type == Type::SERVER) {
                service.sin_addr.s_addr = htonl(INADDR_ANY);
            } else {
                return -1;
            }
        } else if (inet_pton(AF_INET, addr, &service.sin_addr) != 1) {
            DMQ_LOG_ERR("Win32TcpTransport", "invalid IP address: %s", addr);
            return -1;
        }

        if (type == Type::SERVER)
        {
            m_listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (m_listenSocket == INVALID_SOCKET) return -1;

            // Allow address reuse to facilitate quick restarts during development
            int opt = 1;
            setsockopt(m_listenSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

            if (bind(m_listenSocket, reinterpret_cast<SOCKADDR*>(&service), sizeof(service)) == SOCKET_ERROR)
            {
                DMQ_LOG_ERR("Win32TcpTransport", "bind failed (%d)", WSAGetLastError());
                Close();
                return -1;
            }

            if (listen(m_listenSocket, SOMAXCONN) == SOCKET_ERROR) {
                DMQ_LOG_ERR("Win32TcpTransport", "listen failed (%d)", WSAGetLastError());
                Close();
                return -1;
            }
            DMQ_LOG_INF("Win32TcpTransport", "server listening on %u", static_cast<unsigned>(port));
        }
        else if (type == Type::CLIENT)
        {
            m_clientSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (m_clientSocket == INVALID_SOCKET) return -1;

            int nodelay = 1;
            setsockopt(m_clientSocket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

            if (connect(m_clientSocket, reinterpret_cast<SOCKADDR*>(&service), sizeof(service)) == SOCKET_ERROR)
            {
                // Silent fail for clients to support polling/retries in application layer
                closesocket(m_clientSocket);
                m_clientSocket = INVALID_SOCKET;
                return -1;
            }
            DMQ_LOG_INF("Win32TcpTransport", "client connected to %s:%u", addr ? addr : "", static_cast<unsigned>(port));

            setsockopt(m_clientSocket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&m_recvTimeoutMs), sizeof(m_recvTimeoutMs));
        }
        else
        {
            return -1;
        }

        return 0;
    }

    /// @brief Close all sockets and clean up.
    void Close()
    {
        // Receive() reads without m_mutex (Send() must not wait behind it), so
        // a socket can't be closed while a read is on it: the handle could be
        // reused at once and the read would consume another socket's bytes.
        // shutdown() first ends the connections (a blocked recv() returns at
        // the latest after SO_RCVTIMEO), then m_recvMutex waits for Receive()
        // to leave before the sockets are closed.
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_clientSocket != INVALID_SOCKET) shutdown(m_clientSocket, SD_BOTH);
            for (auto s : m_serverClients) shutdown(s, SD_BOTH);
        }
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);

        // Close Client Socket
        if (m_clientSocket != INVALID_SOCKET) {
            shutdown(m_clientSocket, SD_BOTH);
            closesocket(m_clientSocket);
            m_clientSocket = INVALID_SOCKET;
        }

        // Close all server-accepted clients
        for (auto s : m_serverClients) {
            shutdown(s, SD_BOTH);
            closesocket(s);
        }
        m_serverClients.clear();

        // Close Listen Socket
        if (m_listenSocket != INVALID_SOCKET) {
            closesocket(m_listenSocket);
            m_listenSocket = INVALID_SOCKET;
        }
    }

    /// @brief Set the receive timeout for all active sockets.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_recvTimeoutMs = (timeout.count() < 0) ? 0 : static_cast<DWORD>(timeout.count());
        if (m_clientSocket != INVALID_SOCKET)
        {
            setsockopt(m_clientSocket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&m_recvTimeoutMs), sizeof(m_recvTimeoutMs));
        }
        for (auto s : m_serverClients) {
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&m_recvTimeoutMs), sizeof(m_recvTimeoutMs));
        }
    }

    /// @brief Send data over the TCP link.
    /// @details In SERVER mode, this broadcasts to all connected clients.
    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        // m_mutex guards m_sendBuffer and keeps frames from different threads
        // (including ACKs sent by Receive()) from interleaving on the stream.
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type == Type::CLIENT) {
            return SendToSocket(m_clientSocket, os, header);
        } else {
            int lastErr = 0;
            for (auto s : m_serverClients) {
                if (SendToSocket(s, os, header) != 0) lastErr = -1;
            }
            return lastErr;
        }
    }

    /// @brief Receive data from the TCP link.
    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        DWORD idleMs = 0;
        {
            // Held for the whole receive: Close() waits on it before closing
            // the sockets this call reads (see Close()).
            const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            const int rc = ReceiveLocked(is, header, idleMs);
            if (idleMs == 0) return rc;
        }
        // The connection was dropped. Wait out one receive timeout before
        // reporting it again, so a caller polling in a tight loop
        // (RemoteDispatcher's receive thread) doesn't spin. Not under
        // m_recvMutex, so Close() doesn't wait for the sleep.
        std::this_thread::sleep_for(std::chrono::milliseconds(idleMs));
        return -1;
    }

    /// @brief True if a CLIENT is connected, or a SERVER has at least one client.
    /// @note A connection is known lost once Receive() sees it close.
    bool IsConnected()
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type == Type::CLIENT) {
            return m_clientSocket != INVALID_SOCKET;
        }
        return !m_serverClients.empty();
    }

    void SetTransportMonitor(ITransportMonitor* tm) { m_transportMonitor = tm; }
    void SetSendTransport(ITransport* st) { m_sendTransport = st; }
    void SetRecvTransport(ITransport* rt) { m_recvTransport = rt; }

private:
    /// @brief Receive() body, under m_recvMutex. Sets idleMs (and returns -1)
    /// when a CLIENT has no connection, for the caller to sleep unlocked.
    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header, DWORD& idleMs)
    {
        Type type;
        SOCKET clientSock = INVALID_SOCKET;
        DWORD timeoutMs = 2000;
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            type = m_type;
            clientSock = m_clientSocket;
            timeoutMs = m_recvTimeoutMs;
        }

        if (type == Type::SERVER) {
            return ReceiveServer(is, header);
        } else {
            if (clientSock == INVALID_SOCKET) {
                idleMs = (timeoutMs > 0) ? timeoutMs : 10;
                return -1;
            }
            int result = ReceiveSocket(clientSock, is, header, false);
            if (result == -2) {
                // Disconnected, or the stream lost framing (bad header, partial
                // frame). Either way nothing more on it can be trusted. Close it.
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_clientSocket == clientSock && m_clientSocket != INVALID_SOCKET) {
                    shutdown(m_clientSocket, SD_BOTH);
                    closesocket(m_clientSocket);
                    m_clientSocket = INVALID_SOCKET;
                }
            }
            return result;
        }
    }

    /// @brief Internal helper to send to a specific socket.
    int SendToSocket(SOCKET s, const dmq::ByteWriter& os, const DmqHeader& header) {
        if (s == INVALID_SOCKET || os.fail()) return -1;

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            DMQ_LOG_ERR("Win32TcpTransport", "payload too large for static buffer");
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

        int totalSize = static_cast<int>(DmqHeader::HEADER_SIZE + payloadLen);
        const char* ptr = m_sendBuffer;
        int remaining = totalSize;

        while (remaining > 0)
        {
            int sent = send(s, ptr, remaining, 0);
            if (sent == SOCKET_ERROR || sent == 0) return -1;
            ptr += sent;
            remaining -= sent;
        }

        return 0;
    }

    /// @brief Internal helper to handle server-side multiplexing.
    int ReceiveServer(dmq::ByteReader& is, DmqHeader& header) {
        SOCKET listenSock = INVALID_SOCKET;
        DWORD timeoutMs = 2000;
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            listenSock = m_listenSocket;
            timeoutMs = m_recvTimeoutMs;
        }
        if (listenSock == INVALID_SOCKET) {
            return -1;
        }

        // 1. Lazy Accept: Check for new client connections
        WSAPOLLFD listenPfd{};
        listenPfd.fd = listenSock;
        listenPfd.events = POLLRDNORM;
        if (WSAPoll(&listenPfd, 1, 1) > 0 && (listenPfd.revents & POLLRDNORM)) {
            SOCKET client = accept(listenSock, NULL, NULL);
            if (client != INVALID_SOCKET) {
                DMQ_LOG_INF("Win32TcpTransport", "accepted client connection");
                int nodelay = 1;
                setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_listenSocket != INVALID_SOCKET) {
                    m_serverClients.push_back(client);
                } else {
                    closesocket(client);
                }
            }
        }

        // 2. Snapshot connected clients and poll without holding m_mutex
        // (m_recvMutex, held by Receive(), keeps Close() from closing them)
        std::vector<WSAPOLLFD> pfds;
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_serverClients.empty()) return RECEIVE_NO_DATA;
            pfds.reserve(m_serverClients.size());
            for (auto s : m_serverClients) {
                WSAPOLLFD pfd{};
                pfd.fd = s;
                pfd.events = POLLRDNORM;
                pfds.push_back(pfd);
            }
        }

        if (WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), 1) > 0) {
            for (const auto& pfd : pfds) {
                if (pfd.revents & (POLLRDNORM | POLLHUP | POLLERR | POLLNVAL)) {
                    int result = (pfd.revents & (POLLERR | POLLNVAL))
                        ? -2
                        : ReceiveSocket(pfd.fd, is, header, true);
                    if (result == -2) { // Disconnected, or lost framing (bad header)
                        DMQ_LOG_WRN("Win32TcpTransport", "client disconnected");
                        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                        auto it = std::find(m_serverClients.begin(), m_serverClients.end(), pfd.fd);
                        if (it != m_serverClients.end()) {
                            shutdown(*it, SD_BOTH);
                            closesocket(*it);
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
    int ReceiveSocket(SOCKET s, dmq::ByteReader& is, DmqHeader& header, bool alreadyPolled) {
        if (s == INVALID_SOCKET) return -1;

        if (!alreadyPolled) {
            WSAPOLLFD pfd{};
            pfd.fd = s;
            pfd.events = POLLRDNORM;
            int ready = WSAPoll(&pfd, 1, 1);
            if (ready == 0) return RECEIVE_NO_DATA;
            if (ready < 0) return -1;
            if (pfd.revents & (POLLERR | POLLNVAL)) return -2;
        }

        // 1. Read Header
        char headerBuf[DmqHeader::HEADER_SIZE];
        if (!ReadExact(s, headerBuf, static_cast<int>(DmqHeader::HEADER_SIZE))) return -2; // Disconnected

        // Parse Header (Convert Network -> Host)
        header.Decode(headerBuf);

        // A stream has no resync point: after a bad header (or a payload we
        // can't hold and so can't skip), the next bytes aren't a header either.
        // Report it like a disconnect (-2) so the connection is dropped.
        if (!header.IsValid()) {
            DMQ_LOG_WRN("Win32TcpTransport", "invalid frame header, dropping connection");
            dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, 0, 0, 0, "Win32TcpTransport");
            return -2;
        }

        // 2. Read Payload
        uint16_t payloadSize = header.GetLength();
        if (payloadSize > 0)
        {
            if (payloadSize > BUFFER_SIZE) {
                DMQ_LOG_WRN("Win32TcpTransport", "frame payload %u exceeds the %u-byte buffer, dropping connection",
                            static_cast<unsigned>(payloadSize), static_cast<unsigned>(BUFFER_SIZE));
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, static_cast<int>(payloadSize), 0, 0, "Win32TcpTransport");
                return -2;
            }
            if (!ReadExact(s, m_recvBuffer, payloadSize)) return -2;
            is.assign(m_recvBuffer, payloadSize);
        }

        // 3. Handle Acknowledgment
        // ACK step (common/TransportAck.h). The ACK goes back on this client's
        // socket, not through Send()
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            int remaining = static_cast<int>(DmqHeader::HEADER_SIZE);
            int err = 0;
            {
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);  // don't interleave with Send()
                const char* ptr = ackBuf;
                while (remaining > 0) {
                    int sent = send(s, ptr, remaining, 0);
                    if (sent == SOCKET_ERROR || sent == 0) {
                        err = WSAGetLastError();
                        break;
                    }
                    ptr += sent;
                    remaining -= sent;
                }
            }
            if (remaining > 0)
                ReportAckFailed(header.GetSeqNum(), err, "Win32TcpTransport");
        }
        return 0;
    }

    /// @brief Read exactly 'size' bytes from the socket.
    bool ReadExact(SOCKET s, char* dest, int size)
    {
        int total = 0;
        while (total < size) {
            int r = recv(s, dest + total, size - total, 0);
            if (r <= 0) return false;
            total += r;
        }
        return true;
    }

    SOCKET m_listenSocket = INVALID_SOCKET;
    SOCKET m_clientSocket = INVALID_SOCKET;
    std::vector<SOCKET> m_serverClients;
    static constexpr size_t BUFFER_SIZE = 4096;
    char m_recvBuffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    DWORD m_recvTimeoutMs = 2000;
    Type m_type = Type::SERVER;
    
    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;
    dmq::RecursiveMutex m_mutex;       // sockets, client list, send buffer
    dmq::RecursiveMutex m_recvMutex;   // held by Receive(); lock order m_recvMutex, then m_mutex
};

} // namespace dmq::transport

#endif
