#ifndef WIN32_UDP_TRANSPORT_H
#define WIN32_UDP_TRANSPORT_H

/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief Win32 UDP transport implementation for DelegateMQ.
/// 
/// @details
/// This class implements the ITransport interface using Windows Sockets (Winsock2) 
/// for connectionless UDP communication. It supports two modes: PUB (Publisher/Sender) 
/// and SUB (Subscriber/Receiver).
/// 
/// Key Features:
/// 1. **Message Oriented**: Transmits discrete packets containing serialized delegate 
///    arguments and framing headers.
/// 2. **Reliability Support**: Integrates with `TransportMonitor` to track outgoing 
///    sequence numbers and process incoming ACKs to detect packet loss.
/// 3. **Socket Management**: Use WinsockConnect class in main() for `WSAStartup` and 
///    socket creation/cleanup.
/// 
/// @note This implementation uses blocking sockets with timeouts (`SO_RCVTIMEO`) to 
/// prevent indefinite blocking during receive operations.

#if !defined(_WIN32) && !defined(_WIN64)
#error This code must be compiled as a Win32 or Win64 application.
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#pragma comment(lib, "ws2_32.lib")  // Link with Winsock library

#include "port/transport/common/ITransport.h"
#include "port/transport/common/TransportAck.h"
#include "port/transport/common/ITransportMonitor.h"
#include "port/transport/common/DmqHeader.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>

namespace dmq::transport {

/// @brief Win32 UDP transport example. 
class Win32UdpTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type
    {
        PUB,
        SUB
    };

    Win32UdpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
    }

    ~Win32UdpTransport()
    {
        Close();
    }

    /// @brief Open the socket. PUB sends to addr:port (and drains ACKs); SUB binds
    /// port and receives.
    /// @note Receive() blocks up to the receive timeout when nothing arrives:
    /// DMQ_UDP_PUB_RECV_TIMEOUT_MS (2 ms) for PUB, DMQ_UDP_SUB_RECV_TIMEOUT_MS (2 s)
    /// for SUB. A thread that polls a SUB socket between other work (a timer, a
    /// loop that also drains ACKs) stalls for the full 2 s each idle poll: call
    /// SetRecvTimeout() with a short timeout after Create().
    int Create(Type type, LPCSTR addr, USHORT port)
    {
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        Close();    // a second Create() replaces the socket instead of leaking it
        m_type = type;

        // Create a UDP socket
        m_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_socket == INVALID_SOCKET)
        {
            DMQ_LOG_ERR("Win32UdpTransport", "socket creation failed (%d)", WSAGetLastError());
            return -1;
        }

        // Disable Windows ICMP Port Unreachable -> WSAECONNRESET on UDP recvfrom
        // (e.g. after sending an ACK to a peer that just closed or restarted).
        BOOL connReset = FALSE;
        DWORD bytesReturned = 0;
        WSAIoctl(m_socket, SIO_UDP_CONNRESET, &connReset, sizeof(connReset),
                 nullptr, 0, &bytesReturned, nullptr, nullptr);

        if (type == Type::PUB)
        {
            // Set up the server address structure
            m_addr.sin_family = AF_INET;
            m_addr.sin_port = htons(port);  // Convert port to network byte order

            // Convert IP address string to binary form
            if (inet_pton(AF_INET, addr, &m_addr.sin_addr) != 1)
            {
                DMQ_LOG_ERR("Win32UdpTransport", "invalid IP address format: %s", addr ? addr : "");
                Close();
                return -1;
            }

            // A short timeout (DMQ_UDP_PUB_RECV_TIMEOUT_MS) so polling for ACKs
            // doesn't hold up the sender. Receive() waits via WSAPoll() rather
            // than short SO_RCVTIMEO (Windows afd.sys drops UDP datagrams that
            // race an SO_RCVTIMEO IRP cancellation); keep a generous SO_RCVTIMEO
            // floor only as a safety net against spurious wakeups.
            const uint32_t pubMs = static_cast<uint32_t>(dmq::UDP_PUB_RECV_TIMEOUT.count());
            m_recvTimeoutMs.store(pubMs, std::memory_order_relaxed);
            m_bound.store(false, std::memory_order_release);
            DWORD safetyTimeout = (pubMs < 1000u) ? 1000u : pubMs;
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&safetyTimeout), sizeof(safetyTimeout));
        }
        else if (type == Type::SUB)
        {
            // Set up the server address structure
            m_addr.sin_family = AF_INET;
            m_addr.sin_port = htons(port);  // Convert port to network byte order
            m_addr.sin_addr.s_addr = INADDR_ANY;  // Bind to all available interfaces

            // Bind the socket to the address and port
            int err = ::bind(m_socket, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr));
            if (err == SOCKET_ERROR)
            {
                int wsaErr = WSAGetLastError();
                DMQ_LOG_ERR("Win32UdpTransport", "bind failed on port %u (error %d)", static_cast<unsigned>(port), wsaErr);
                Close();
                return -1;
            }

            // DMQ_UDP_SUB_RECV_TIMEOUT_MS: Receive() returns RECEIVE_NO_DATA after
            // it, so the receiving thread can check for exit.
            const uint32_t subMs = static_cast<uint32_t>(dmq::UDP_SUB_RECV_TIMEOUT.count());
            m_recvTimeoutMs.store(subMs, std::memory_order_relaxed);
            m_bound.store(true, std::memory_order_release);
            DWORD safetyTimeout = (subMs < 1000u) ? 1000u : subMs;
            err = setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&safetyTimeout), sizeof(safetyTimeout));
            if (err == SOCKET_ERROR)
            {
                DMQ_LOG_ERR("Win32UdpTransport", "setsockopt(SO_RCVTIMEO) failed (%d)", WSAGetLastError());
                Close();
                return -1;
            }
        }

        return 0;
    }

    /// @details Waits for a Receive() in progress on another thread to return
    /// (at most its receive timeout) before closing, so the socket is never
    /// closed under it.
    void Close()
    {
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_socket != INVALID_SOCKET)
        {
            closesocket(m_socket);
            m_socket = INVALID_SOCKET;
        }
        m_bound.store(false, std::memory_order_release);
    }

    /// @brief Change how long Receive() waits for a datagram.
    /// @note 0 waits indefinitely (matching SO_RCVTIMEO and LinuxUdpTransport).
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto raw = timeout.count();
        const uint32_t ms = raw <= 0 ? 0u : (raw > 0x7FFFFFFFLL ? 0x7FFFFFFFu : static_cast<uint32_t>(raw));
        m_recvTimeoutMs.store(ms, std::memory_order_relaxed);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_socket != INVALID_SOCKET)
        {
            DWORD safetyTimeout = (ms < 1000u) ? 1000u : ms;
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&safetyTimeout), sizeof(safetyTimeout));
        }
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail()) {
            DMQ_LOG_ERR("Win32UdpTransport", "ByteWriter is in a failed state");
            return -1;
        }

        if (m_type == Type::SUB && header.GetId() != dmq::ACK_REMOTE_ID) {
            DMQ_LOG_ERR("Win32UdpTransport", "cannot send non-ACK on SUB socket");
            return -1;
        }

        if (m_sendTransport != this) {
            DMQ_LOG_ERR("Win32UdpTransport", "transport is receive-only");
            return -1;
        }

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            DMQ_LOG_ERR("Win32UdpTransport", "payload too large for static buffer");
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

        int totalSize = DmqHeader::HEADER_SIZE + payloadLen;

        int err = sendto(m_socket, m_sendBuffer, totalSize, 0, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr));

        if (err == SOCKET_ERROR) {
            DMQ_LOG_ERR("Win32UdpTransport", "sendto failed (%d)", WSAGetLastError());
        } else {
            // A PUB socket is implicitly bound by Winsock on its first sendto().
            m_bound.store(true, std::memory_order_release);
        }

        return (err == SOCKET_ERROR) ? -1 : 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        // m_recvMutex, not m_mutex: a Send() on another thread (e.g. a PUB socket
        // that also drains its ACKs here) isn't held up for the receive timeout.
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        if (m_recvTransport != this) {
            DMQ_LOG_ERR("Win32UdpTransport", "transport is send-only");
            return -1;
        }
        if (m_socket == INVALID_SOCKET)
            return -1;

        // A PUB socket that has not sent yet is unbound; nothing can arrive on it.
        if (!m_bound.load(std::memory_order_acquire))
            return RECEIVE_NO_DATA;

        // Wait for readability with WSAPoll() before calling recvfrom(): Windows
        // afd.sys drops UDP datagrams that arrive concurrently with a short
        // SO_RCVTIMEO IRP cancellation in recvfrom().
        WSAPOLLFD pfd{};
        pfd.fd = m_socket;
        pfd.events = POLLRDNORM;
        const uint32_t ms = m_recvTimeoutMs.load(std::memory_order_relaxed);
        const INT timeoutMs = (ms == 0u) ? -1 : static_cast<INT>(ms);
        const int ready = WSAPoll(&pfd, 1, timeoutMs);
        if (ready == 0)
            return RECEIVE_NO_DATA;
        if (ready == SOCKET_ERROR)
        {
            const int err = WSAGetLastError();
            if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK || err == WSAEINVAL)
                return RECEIVE_NO_DATA;
            return -1;
        }

        sockaddr_in fromAddr{};
        int addrLen = sizeof(fromAddr);
        int size = recvfrom(m_socket, m_buffer, sizeof(m_buffer), 0, reinterpret_cast<sockaddr*>(&fromAddr), &addrLen);
        if (size == SOCKET_ERROR)
        {
            const int err = WSAGetLastError();
            // Windows UDP surfaces ICMP Port Unreachable from a prior sendto (e.g.
            // an ACK sent to a peer that just restarted) as WSAECONNRESET on the
            // next recvfrom. Treat it like no data rather than a transport fault.
            if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK || err == WSAECONNRESET)
                return RECEIVE_NO_DATA;
            return -1;  // includes WSAEMSGSIZE: datagram larger than the buffer
        }
        if (size < static_cast<int>(DmqHeader::HEADER_SIZE))
        {
            return -1;
        }

        // 1. Read Header directly from m_buffer (Network Byte Order)
        header.Decode(m_buffer);

        if (!header.IsValid()) {
            return -1;
        }

        // 2. Write payload to provided stream. One datagram is one message, so
        // the header length must match exactly; anything else is malformed and
        // must not be delivered or ACKed.
        uint16_t payloadSize = header.GetLength();
        if (payloadSize != static_cast<size_t>(size) - DmqHeader::HEADER_SIZE)
            return -1;

        // A SUB replies to whoever sent the last valid message. Updated only
        // now, after validation: a failed or stray read must not change it.
        if (m_type == Type::SUB)
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            m_addr = fromAddr;
        }

        if (payloadSize > 0) {
            is.assign(m_buffer + DmqHeader::HEADER_SIZE, payloadSize);
        }

        // 3. Handle Acknowledgment
        // ACK step (common/TransportAck.h). A SUB socket ACKs straight back to the
        // sender's address (recvfrom()'s)
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport && m_type == Type::SUB)
        {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            sendto(m_socket, ackBuf, static_cast<int>(DmqHeader::HEADER_SIZE), 0, reinterpret_cast<sockaddr*>(&fromAddr), sizeof(fromAddr));
        }

        return 0;
    }

    void SetTransportMonitor(ITransportMonitor* transportMonitor)
    {
        m_transportMonitor = transportMonitor;
    }

    void SetSendTransport(ITransport* sendTransport)
    {
        m_sendTransport = sendTransport;
    }

    void SetRecvTransport(ITransport* recvTransport)
    {
        m_recvTransport = recvTransport;
    }


private:
    SOCKET m_socket = INVALID_SOCKET;
    sockaddr_in m_addr{};

    Type m_type = Type::PUB;
    std::atomic<uint32_t> m_recvTimeoutMs{ static_cast<uint32_t>(dmq::UDP_SUB_RECV_TIMEOUT.count()) };
    std::atomic<bool>     m_bound{ false };

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    /// @note UDP datagrams larger than the network MTU (typically 1500 bytes) will be 
    /// fragmented by the IP layer. If any fragment is lost, the entire message is 
    /// discarded. For maximum reliability, keep serialized messages under 1400 bytes.
    /// Messages exceeding BUFFER_SIZE will be truncated and discarded by the OS.
    static const int BUFFER_SIZE = 4096;
    char m_buffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;        ///< Socket open/close and Send() state (m_addr)
    dmq::RecursiveMutex m_recvMutex;    ///< Held by Receive(); taken before m_mutex
};

using UdpTransport = Win32UdpTransport;

} // namespace dmq::transport


#endif