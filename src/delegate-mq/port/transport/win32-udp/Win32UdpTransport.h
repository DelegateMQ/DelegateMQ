#ifndef WIN32_UDP_TRANSPORT_H
#define WIN32_UDP_TRANSPORT_H

/// @file Win32UdpTransport.h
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
/// 3. **Socket Management**: a `dmq::util::NetworkContext` (`extras/util/NetworkConnect.h`)
///    must be alive for `WSAStartup`/`WSACleanup`.
/// 
/// @note Receive() waits in WSAPoll() slices up to the receive timeout (0 = check
/// once without waiting), so it never blocks indefinitely and Close() wakes it.

#if !defined(_WIN32) && !defined(_WIN64)
#error This code must be compiled as a Win32 or Win64 application.
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#pragma comment(lib, "ws2_32.lib")  // Link with Winsock library

#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/DeferredLog.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <vector>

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

    Win32UdpTransport(const Win32UdpTransport&) = delete;
    Win32UdpTransport& operator=(const Win32UdpTransport&) = delete;

    /// @brief Open the socket. PUB sends to addr:port (and drains ACKs); SUB binds
    /// port and receives.
    /// @note Receive() blocks up to the receive timeout when nothing arrives:
    /// DMQ_UDP_PUB_RECV_TIMEOUT_MS (2 ms) for PUB, DMQ_UDP_SUB_RECV_TIMEOUT_MS (2 s)
    /// for SUB. A thread that polls a SUB socket between other work (a timer, a
    /// loop that also drains ACKs) stalls for the full 2 s each idle poll: call
    /// SetRecvTimeout() with a short timeout after Create().
    int Create(Type type, LPCSTR addr, USHORT port)
    {
        DeferredLog<> log("Win32UdpTransport");   // first: logs and reports after the locks are released
        m_closing.store(true, std::memory_order_release);   // wakes a Receive() in progress
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        Close();    // a second Create() replaces the socket instead of leaking it
        m_closing.store(false, std::memory_order_release);
        m_sendOnlyLatched = false;
        m_type = type;

        // Create a UDP socket
        m_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_socket == INVALID_SOCKET)
        {
            log.Err("socket creation failed (%d)", WSAGetLastError());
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
            m_addr = {};
            m_addr.sin_family = AF_INET;
            m_addr.sin_port = htons(port);  // Convert port to network byte order

            // Convert IP address string to binary form
            if (addr == nullptr || inet_pton(AF_INET, addr, &m_addr.sin_addr) != 1)
            {
                log.Err("invalid IP address format: %s", addr ? addr : "");
                Close();
                return -1;
            }

            // A short timeout (DMQ_UDP_PUB_RECV_TIMEOUT_MS) so polling for ACKs
            // doesn't hold up the sender. Receive() waits via WSAPoll() rather
            // than short SO_RCVTIMEO (Windows afd.sys drops UDP datagrams that
            // race an SO_RCVTIMEO IRP cancellation); keep a generous SO_RCVTIMEO
            // floor only as a safety net against spurious wakeups.
            m_bound.store(false, std::memory_order_release);
            SetRecvTimeoutLocked(dmq::UDP_PUB_RECV_TIMEOUT, log);
        }
        else if (type == Type::SUB)
        {
            // Set up the server address structure
            m_addr = {};
            m_addr.sin_family = AF_INET;
            m_addr.sin_port = htons(port);  // Convert port to network byte order
            m_addr.sin_addr.s_addr = INADDR_ANY;  // Bind to all available interfaces

            // Bind the socket to the address and port
            int err = ::bind(m_socket, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr));
            if (err == SOCKET_ERROR)
            {
                int wsaErr = WSAGetLastError();
                log.Err("bind failed on port %u (error %d)", static_cast<unsigned>(port), wsaErr);
                Close();
                return -1;
            }

            // DMQ_UDP_SUB_RECV_TIMEOUT_MS: Receive() returns RECEIVE_NO_DATA after
            // it, so the receiving thread can check for exit.
            m_bound.store(true, std::memory_order_release);
            SetRecvTimeoutLocked(dmq::UDP_SUB_RECV_TIMEOUT, log);
        }

        return 0;
    }

    /// @details Signals any blocked Receive() to wake up promptly and waits for
    /// it to exit before closing the socket.
    void Close()
    {
        m_closing.store(true, std::memory_order_release);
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
    /// @note 0 checks once without waiting (it used to wait indefinitely).
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        DeferredLog<> log("Win32UdpTransport");   // first: logs after the lock is released
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        SetRecvTimeoutLocked(timeout, log);
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        DeferredLog<> log("Win32UdpTransport");   // first: logs and reports after the locks are released
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail()) {
            log.Err("ByteWriter is in a failed state");
            return -1;
        }
        if (m_socket == INVALID_SOCKET) {
            return -1;
        }

        if (m_type == Type::SUB && header.GetId() != dmq::ACK_REMOTE_ID) {
            log.Err("cannot send non-ACK on SUB socket");
            return -1;
        }

        if (m_sendTransport != this) {
            log.Err("transport is receive-only");
            return -1;
        }

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            log.Err("payload too large for static buffer");
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer.data());

        // Copy payload after header
        if (payloadLen > 0) {
            memcpy(m_sendBuffer.data() + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        int totalSize = DmqHeader::HEADER_SIZE + payloadLen;

        int err = sendto(m_socket, m_sendBuffer.data(), totalSize, 0, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr));

        if (err == SOCKET_ERROR) {
            log.Err("sendto failed (%d)", WSAGetLastError());
        } else {
            // A PUB socket is implicitly bound by Winsock on its first sendto().
            m_bound.store(true, std::memory_order_release);
        }

        return (err == SOCKET_ERROR) ? -1 : 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        DeferredLog<> log("Win32UdpTransport");   // first: logs and reports after the locks are released
        is.assign(nullptr, 0);   // nothing until a message arrives
        // m_recvMutex, not m_mutex: a Send() on another thread (e.g. a PUB socket
        // that also drains its ACKs here) isn't held up for the receive timeout.
        std::unique_lock<dmq::RecursiveMutex> recvLock(m_recvMutex);
        if (m_recvTransport != this) {
            // Every call fails: log once, and wait out the timeout so a polling
            // loop can't spin
            if (!m_sendOnlyLatched) {
                m_sendOnlyLatched = true;
                log.Err("Receive() on a send-only transport (another receive transport is set)");
            }
            const auto ms = m_recvTimeoutMs.load(std::memory_order_relaxed);
            WaitOutFor(std::chrono::milliseconds(ms));
            return -1;
        }
        if (m_socket == INVALID_SOCKET)
            return -1;

        const uint32_t ms = m_recvTimeoutMs.load(std::memory_order_relaxed);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);

        // A PUB socket that has not sent yet is unbound; nothing can arrive on
        // it. Wait out the timeout all the same, so a polling loop can't spin.
        if (!m_bound.load(std::memory_order_acquire))
            return WaitOut(deadline, true);

        // Wait for readability with WSAPoll() in bounded slices so Close() never
        // waits out a long receive timeout; 0 checks once. Using WSAPoll()
        // before recvfrom() also avoids Windows afd.sys dropping UDP datagrams
        // that race a short SO_RCVTIMEO IRP cancellation.
        for (;;)
        {
            if (m_closing.load(std::memory_order_acquire))
                return -1;
            const INT sliceMs = SliceMs(deadline);

            WSAPOLLFD pfd{};
            pfd.fd = m_socket;
            pfd.events = POLLRDNORM;
            const int ready = WSAPoll(&pfd, 1, sliceMs);
            if (ready > 0)
                break;
            if (ready == SOCKET_ERROR)
            {
                const int err = WSAGetLastError();
                // WSAEINVAL: not bound after all; nothing to read
                if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK || err == WSAEINVAL)
                    return WaitOut(deadline);
                // Would fail again at once: log the first of a run, and wait
                // out the timeout so a polling loop can't spin
                if (!m_pollErrLatched) {
                    m_pollErrLatched = true;
                    log.Err("WSAPoll() failed (%d)", err);
                }
                (void)WaitOut(deadline);   // -1 is returned either way
                return -1;
            }
            m_pollErrLatched = false;
            if (sliceMs == 0)
                return RECEIVE_NO_DATA;
        }

        sockaddr_in fromAddr{};
        int addrLen = sizeof(fromAddr);
        int size = recvfrom(m_socket, m_buffer.data(), static_cast<int>(m_buffer.size()), 0, reinterpret_cast<sockaddr*>(&fromAddr), &addrLen);
        if (size == SOCKET_ERROR)
        {
            const int err = WSAGetLastError();
            // Windows UDP surfaces ICMP Port Unreachable from a prior sendto (e.g.
            // an ACK sent to a peer that just restarted) as WSAECONNRESET on the
            // next recvfrom. Treat it like no data rather than a transport fault.
            if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK || err == WSAECONNRESET)
                return RECEIVE_NO_DATA;
            if (err == WSAEMSGSIZE)
                log.Wrn("datagram exceeds the %u-byte buffer, dropped", static_cast<unsigned>(m_buffer.size()));
            return -1;
        }
        if (size < static_cast<int>(DmqHeader::HEADER_SIZE))
        {
            return -1;
        }

        // 1. Read Header directly from m_buffer (Network Byte Order)
        header.Decode(m_buffer.data());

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
            is.assign(m_buffer.data() + DmqHeader::HEADER_SIZE, payloadSize);
        }

        // 3. Handle Acknowledgment
        // ACK step (common/TransportAck.h). A SUB socket ACKs straight back to the
        // sender's address (recvfrom()'s)
        if (header.GetId() == dmq::ACK_REMOTE_ID)
        {
            // An ACK (no payload): clear it in the monitor after the lock,
            // whose OnSendStatus subscribers run application code
            ITransportMonitor* const monitor = m_transportMonitor;
            recvLock.unlock();
            (void)HandleAck(header, monitor);   // true: it is an ACK
            return 0;
        }
        if (m_sendTransport && m_type == Type::SUB)
        {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            if (sendto(m_socket, ackBuf, static_cast<int>(DmqHeader::HEADER_SIZE), 0, reinterpret_cast<sockaddr*>(&fromAddr), sizeof(fromAddr)) == SOCKET_ERROR)
                log.AckFailed(header.GetSeqNum(), WSAGetLastError());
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
    bool m_pollErrLatched = false;     ///< A failing WSAPoll() run was logged (m_recvMutex)
    bool m_sendOnlyLatched = false;     ///< "send-only" was logged (m_recvMutex)
    std::atomic<uint32_t> m_recvTimeoutMs{ static_cast<uint32_t>(dmq::UDP_SUB_RECV_TIMEOUT.count()) };
    std::atomic<bool>     m_bound{ false };
    std::atomic<bool>     m_closing{ false };

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    /// @note UDP datagrams larger than the network MTU (typically 1500 bytes) will be 
    /// fragmented by the IP layer. If any fragment is lost, the entire message is 
    /// discarded. For maximum reliability, keep serialized messages under 1400 bytes.
    /// A datagram larger than BUFFER_SIZE is dropped (Receive() returns -1).
    static constexpr INT POLL_SLICE_MS = 20;
    /// A whole message (DMQ_MAX_MESSAGE_SIZE) plus header, at most the largest UDP payload
    static constexpr size_t BUFFER_SIZE = (dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE < 65507u)
        ? dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE : 65507u;
    std::vector<char> m_buffer = std::vector<char>(BUFFER_SIZE);       // heap: desktop only
    std::vector<char> m_sendBuffer = std::vector<char>(BUFFER_SIZE);

    /// WSAPoll() timeout for the next slice before `deadline` (0 once it passed)
    static INT SliceMs(std::chrono::steady_clock::time_point deadline)
    {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0)
            return 0;
        return (left < POLL_SLICE_MS) ? static_cast<INT>(left) : POLL_SLICE_MS;
    }

    /// SetRecvTimeout() under m_mutex; a refused option goes to `log`.
    void SetRecvTimeoutLocked(std::chrono::milliseconds timeout, DeferredLog<>& log)
    {
        const auto raw = timeout.count();
        const uint32_t ms = raw <= 0 ? 0u : (raw > 0x7FFFFFFFLL ? 0x7FFFFFFFu : static_cast<uint32_t>(raw));
        m_recvTimeoutMs.store(ms, std::memory_order_relaxed);
        if (m_socket != INVALID_SOCKET)
        {
            // Only a safety net: Receive() waits in WSAPoll(), so recvfrom()
            // finds a datagram ready
            DWORD safetyTimeout = (ms < 1000u) ? 1000u : ms;
            if (setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&safetyTimeout), sizeof(safetyTimeout)) == SOCKET_ERROR)
                log.Wrn("SO_RCVTIMEO refused (%d)", WSAGetLastError());
        }
    }

    /// Nothing can arrive: sleep until `deadline` in slices (Close() cuts it
    /// short), then report no data. Receive lock held.
    /// @param untilBound also return (RECEIVE_NO_DATA) once a Send() binds
    /// the socket, so the next Receive() can read its ACK
    int WaitOut(std::chrono::steady_clock::time_point deadline, bool untilBound = false)
    {
        for (INT ms = SliceMs(deadline); ms > 0; ms = SliceMs(deadline)) {
            if (m_closing.load(std::memory_order_acquire))
                return -1;
            if (untilBound && m_bound.load(std::memory_order_acquire))
                return RECEIVE_NO_DATA;
            Sleep(static_cast<DWORD>(ms));
        }
        return RECEIVE_NO_DATA;
    }

    /// Sleep for `dur` in slices (Close() cuts it short).
    void WaitOutFor(std::chrono::milliseconds dur)
    {
        (void)WaitOut(std::chrono::steady_clock::now() + dur);   // -1 or RECEIVE_NO_DATA: the caller fails either way
    }
    dmq::RecursiveMutex m_mutex;        ///< Socket open/close and Send() state (m_addr)
    dmq::RecursiveMutex m_recvMutex;    ///< Held by Receive(); taken before m_mutex
};

using UdpTransport = Win32UdpTransport;

} // namespace dmq::transport


#endif