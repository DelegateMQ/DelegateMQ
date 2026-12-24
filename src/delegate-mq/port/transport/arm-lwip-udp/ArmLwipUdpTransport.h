#ifndef ARM_LWIP_UDP_TRANSPORT_H
#define ARM_LWIP_UDP_TRANSPORT_H

/// @file ArmLwipUdpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief ARM lwIP UDP transport implementation for DelegateMQ.
///
/// @details
/// This class implements the ITransport interface using the lwIP (Lightweight IP)
/// BSD-style socket API. It is designed for embedded ARM targets running FreeRTOS
/// (or similar) with the lwIP stack.
///
/// Prerequisites:
/// - lwIP must be compiled with `LWIP_SOCKET=1`
/// - lwIP must be compiled with `LWIP_SO_RCVTIMEO=1` (for non-blocking timeouts);
///   either form of the option value works (`LWIP_SO_SNDRCVTIMEO_NONSTANDARD`)

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"

// lwIP Includes
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/sys.h"
#include "lwip/api.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <climits>

// Ensure lwIP is configured correctly
#if !defined(LWIP_SO_RCVTIMEO) || LWIP_SO_RCVTIMEO == 0
    #error "ArmLwipUdpTransport requires LWIP_SO_RCVTIMEO=1 in lwipopts.h"
#endif

namespace dmq::transport {

class UdpTransport : public ITransport
{
public:
    enum class Type
    {
        PUB,
        SUB
    };

    UdpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
    }

    ~UdpTransport()
    {
        Close();
    }

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    /// @brief Open the socket. PUB sends to addr:port (and drains ACKs); SUB binds
    /// port and receives.
    /// @return 0 on success, -1 on failure (logged).
    /// @note Receive() blocks up to the receive timeout when nothing arrives:
    /// DMQ_UDP_PUB_RECV_TIMEOUT_MS (2 ms) for PUB, DMQ_UDP_SUB_RECV_TIMEOUT_MS (2 s)
    /// for SUB. A thread that polls a SUB socket between other work (a timer, a
    /// loop that also drains ACKs) stalls for the full 2 s each idle poll: call
    /// SetRecvTimeout() with a short timeout after Create().
    int Create(Type type, const char* addr, uint16_t port)
    {
        const char* why = nullptr;
        int err = 0;
        int rc = -1;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            rc = CreateLocked(type, addr, port, why, err);
        }
        // Logged with the locks released: a log sink may send over this transport
        if (rc != 0) {
            DMQ_LOG_ERR(NAME, "Create() failed: %s (%d)", why ? why : "?", err);
        }
        return rc;
    }

    /// @details Waits for a Receive() in progress on another thread to return
    /// (at most its receive timeout) before closing, so the socket is never
    /// closed under it.
    void Close()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        CloseLocked();
    }

    /// @brief Change how long Receive() waits for a datagram (after Create();
    /// Create() sets DMQ_UDP_PUB_RECV_TIMEOUT_MS or DMQ_UDP_SUB_RECV_TIMEOUT_MS).
    /// A thread that polls this socket between other work wants a short one.
    /// @param timeout 0 (or negative): each Receive() polls once and returns
    /// RECEIVE_NO_DATA at once when nothing is waiting.
    /// @return false if the socket isn't open or lwIP refused the timeout
    /// (logged); the previous timeout then stays in effect.
    bool SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        int err = 0;
        bool ok = false;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_socket < 0) {
                return false;
            }
            if (timeout.count() <= 0) {
                m_noWait.store(true, std::memory_order_relaxed);
                return true;
            }
            ok = SetRcvTimeo(m_socket, timeout);
            if (ok) {
                m_noWait.store(false, std::memory_order_relaxed);
            } else {
                err = errno;
            }
        }
        if (!ok) {
            // As SO_RCVTIMEO got it (clamped); %d: nano printf has no %lld
            const int ms = (timeout.count() > INT_MAX) ? INT_MAX : static_cast<int>(timeout.count());
            DMQ_LOG_ERR(NAME, "SetRecvTimeout(%d ms): SO_RCVTIMEO refused (%d)", ms, err);
        }
        return ok;
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail() || m_socket < 0) {
            return -1;
        }

        // Allow ACKs on SUB sockets. Block only regular data.
        if (m_type == Type::SUB && header.GetId() != dmq::ACK_REMOTE_ID) {
            return -1;
        }

        if (m_sendTransport != this) {
            return -1;
        }

        // Get payload and set length on the copy
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Convert header fields to Network Byte Order (Big Endian)
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer);

        if (payloadLen > 0) {
            memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;

        ssize_t sent = lwip_sendto(m_socket, m_sendBuffer, totalSize, 0,
            reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr));

        if (sent != static_cast<ssize_t>(totalSize)) return -1;

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        int ackRc = 0;
        int rc = -1;
        {
            // m_recvMutex, not m_mutex: a Send() on another thread (e.g. a PUB socket
            // that also drains its ACKs here) isn't held up for the receive timeout.
            const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            rc = ReceiveLocked(is, header, ackRc);
        }
        // Reported with m_recvMutex released (the error handler may call back in)
        if (ackRc != 0) {
            ReportAckFailed(header.GetSeqNum(), ackRc, NAME);
        }
        return rc;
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
    static constexpr const char* NAME = "ArmLwipUdpTransport";

    /// Create() body; caller holds both locks. On failure sets why and err
    /// for the caller to log once the locks are released.
    int CreateLocked(Type type, const char* addr, uint16_t port, const char*& why, int& err)
    {
        CloseLocked();    // a second Create() replaces the socket instead of leaking it
        m_type = type;
        m_noWait.store(false, std::memory_order_relaxed);

        // Create lwIP UDP socket
        m_socket = lwip_socket(AF_INET, SOCK_DGRAM, 0);
        if (m_socket < 0)
        {
            why = "socket";
            err = errno;
            return -1;
        }

        memset(&m_addr, 0, sizeof(m_addr));
        m_addr.sin_family = AF_INET;
        m_addr.sin_port = htons(port);

        if (type == Type::PUB)
        {
            // Note: inet_aton in lwIP returns 1 on success
            if (addr == nullptr || inet_aton(addr, &m_addr.sin_addr) == 0)
            {
                why = "invalid IP address";
                CloseLocked();
                return -1;
            }
        }
        else
        {
            m_addr.sin_addr.s_addr = INADDR_ANY;

            if (lwip_bind(m_socket, reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr)) < 0)
            {
                why = "bind";
                err = errno;
                CloseLocked();
                return -1;
            }
        }

        // PUB: a short timeout, so polling this socket for ACKs doesn't hang.
        // SUB: a timeout, so the receive thread can check for exit. 0 (or
        // less) polls once, as SetRecvTimeout(0): SO_RCVTIMEO 0 would block.
        const auto t = (type == Type::PUB) ? dmq::UDP_PUB_RECV_TIMEOUT : dmq::UDP_SUB_RECV_TIMEOUT;
        m_noWait.store(t.count() <= 0, std::memory_order_relaxed);
        if (t.count() > 0 && !SetRcvTimeo(m_socket, t))
        {
            why = "SO_RCVTIMEO refused";
            err = errno;
            CloseLocked();
            return -1;
        }

        return 0;
    }

    /// Caller holds both locks.
    void CloseLocked()
    {
        if (m_socket >= 0)
        {
            (void)lwip_close(m_socket);   // nothing to do about a failed close
            m_socket = -1;
        }
    }

    /// Receive() body; caller holds m_recvMutex. ackRc is the failed ACK send's
    /// result, for the caller to report after releasing it.
    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header, int& ackRc)
    {
        if (m_recvTransport != this || m_socket < 0) {
            return -1;
        }

        sockaddr_in fromAddr;
        socklen_t addrLen = sizeof(fromAddr);

        // SetRecvTimeout(0): one poll, no wait
        const int flags = m_noWait.load(std::memory_order_relaxed) ? MSG_DONTWAIT : 0;
        ssize_t size = lwip_recvfrom(m_socket, m_buffer, sizeof(m_buffer), flags,
            reinterpret_cast<struct sockaddr*>(&fromAddr), &addrLen);

        if (size < 0)
        {
            // Explicit check for timeout vs real error
            if (errno == EWOULDBLOCK || errno == EAGAIN)
                return RECEIVE_NO_DATA;

            // Real socket error
            return -1;
        }

        if (static_cast<size_t>(size) < DmqHeader::HEADER_SIZE) {  // size >= 0 here (checked above)
            return -1;
        }

        // 1. Read Header (Network Byte Order)
        header.Decode(m_buffer);

        if (!header.IsValid())
        {
            return -1; // Sync marker mismatch
        }

        // 2. Extract Payload. One datagram is one message, so the header length
        // must match exactly; anything else (including a datagram cut short by
        // the buffer) is malformed and must not be delivered or ACKed.
        uint16_t payloadSize = header.GetLength();
        if (payloadSize != static_cast<size_t>(size) - DmqHeader::HEADER_SIZE)
            return -1;

        // Update m_addr to the sender's address so we can ACK back. Only after
        // validation, and under m_mutex since Send() uses it.
        if (m_type == Type::SUB) {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            m_addr = fromAddr;
        }

        if (payloadSize > 0) {
            is.assign(m_buffer + DmqHeader::HEADER_SIZE, payloadSize);
        }

        // ACK step (common/TransportAck.h): clear a received ACK in the monitor,
        // or ACK the message back through the send transport. Sent here, so a
        // SUB's ACK goes to this datagram's sender; a failure is reported by
        // Receive() once m_recvMutex is released.
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            ackRc = SendAck(*m_sendTransport, header.GetSeqNum());
        }

        return 0;
    }

    int m_socket = -1;
    sockaddr_in m_addr{};
    Type m_type = Type::PUB;
    std::atomic<bool> m_noWait{ false };   ///< SetRecvTimeout(0): poll once (MSG_DONTWAIT)

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    /// SO_RCVTIMEO in the form this lwIP build expects: an int of
    /// milliseconds with LWIP_SO_SNDRCVTIMEO_NONSTANDARD, else a timeval (read
    /// the wrong way, 2 ms became tv_sec 0: no timeout at all).
    static bool SetRcvTimeo(int fd, std::chrono::milliseconds ms)
    {
        // Capped where an int of milliseconds (or seconds) still holds it
        if (ms.count() > INT_MAX) {
            ms = std::chrono::milliseconds(INT_MAX);
        }
#if defined(LWIP_SO_SNDRCVTIMEO_NONSTANDARD) && LWIP_SO_SNDRCVTIMEO_NONSTANDARD
        int v = static_cast<int>(ms.count());
        return lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &v, sizeof(v)) == 0;
#else
        struct timeval tv{};
        tv.tv_sec = static_cast<long>(ms.count() / 1000);
        tv.tv_usec = static_cast<long>((ms.count() % 1000) * 1000);
        return lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
#endif
    }

    // Datagram buffer (header + payload): DMQ_UDP_BUFFER_SIZE, default the
    // 1500-byte Ethernet MTU.
    static constexpr size_t BUFFER_SIZE = dmq::UDP_BUFFER_SIZE;
    char m_buffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;        ///< Socket open/close and Send() state (m_addr)
    dmq::RecursiveMutex m_recvMutex;    ///< Held by Receive(); taken before m_mutex
};

}

#endif // ARM_LWIP_UDP_TRANSPORT_H
