#ifndef ARM_LWIP_NETCONN_UDP_TRANSPORT_H
#define ARM_LWIP_NETCONN_UDP_TRANSPORT_H

/// @file ArmLwipNetconnUdpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
/// 
/// @brief ARM lwIP Netconn UDP transport implementation for DelegateMQ.
/// 
/// @details
/// This class implements the ITransport interface using the lwIP "Netconn" API.
/// This API is specific to lwIP+FreeRTOS and is more efficient than the BSD 
/// Socket API as it avoids the socket wrapper overhead.
/// 
/// Prerequisites:
/// - lwIP must be compiled with `LWIP_NETCONN=1`
/// - FreeRTOS must be running (Netconn relies on OS primitives)

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"


// lwIP Netconn Includes
#include "lwip/api.h"
#include "lwip/inet.h" 
#include "lwip/ip_addr.h"

#include <atomic>
#include <cstring>
#include <chrono>
#include <climits>

#if !defined(LWIP_SO_RCVTIMEO) || LWIP_SO_RCVTIMEO == 0
#error "ArmLwipNetconnUdpTransport needs LWIP_SO_RCVTIMEO 1 in lwipopts.h (receive timeouts)"
#endif

namespace dmq::transport {

class NetconnUdpTransport : public ITransport
{
public:
    enum class Type
    {
        PUB,
        SUB
    };

    NetconnUdpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
    }

    ~NetconnUdpTransport()
    {
        Close();
    }

    NetconnUdpTransport(const NetconnUdpTransport&) = delete;
    NetconnUdpTransport& operator=(const NetconnUdpTransport&) = delete;

    /// Initialize the Netconn UDP connection
    /// @param type PUB or SUB
    /// @param addr Target IP string (e.g. "192.168.1.50") for PUB; Ignored for SUB.
    /// @param port Local port to bind (SUB) or Remote port to target (PUB).
    /// @return 0 on success, -1 on failure (logged)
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

    /// Clean up the netconn resources. Waits for a Receive() in progress on
    /// another thread to return (at most its receive timeout) first.
    void Close()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        CloseLocked();
    }

    /// @brief Change how long Receive() waits for a datagram (Create() sets
    /// DMQ_UDP_PUB_RECV_TIMEOUT_MS or DMQ_UDP_SUB_RECV_TIMEOUT_MS). A thread
    /// that polls this connection between other work wants a short one.
    /// @param timeout 0 (or negative): each Receive() polls once and returns
    /// RECEIVE_NO_DATA at once when nothing is waiting.
    /// @details Takes effect at the next Receive(), which applies it under its
    /// own lock (lwIP doesn't guard a netconn's timeout against a receive in
    /// progress); a Receive() already waiting keeps its old timeout.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        m_recvTimeoutMs.store(ClampMs(timeout), std::memory_order_relaxed);
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail() || !m_conn) {
            return -1;
        }

        // Only SUBs should block non-ACK traffic
        if (m_type == Type::SUB && header.GetId() != dmq::ACK_REMOTE_ID) {
            return -1;
        }

        if (m_sendTransport != this) {
            return -1;
        }

        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Allocate a Netbuf
        struct netbuf* buf = netbuf_new();
        if (!buf) return -1;

        char* dataPtr = static_cast<char*>(netbuf_alloc(buf, DmqHeader::HEADER_SIZE + payloadLen));
        if (!dataPtr) {
            netbuf_delete(buf);
            return -1;
        }

        // Header (Network Byte Order) and payload straight into lwIP's buffer
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(dataPtr);
        if (payloadLen > 0) {
            memcpy(dataPtr + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        // PUB uses pre-configured IP; SUB uses last-received IP (Reply)
        err_t err = netconn_sendto(m_conn, buf, &m_remoteIp, m_remotePort);

        netbuf_delete(buf); 

        if (err != ERR_OK) return -1;

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        int ackRc = 0;
        int rc = -1;
        {
            // m_recvMutex, not m_mutex: a Send() on another thread (e.g. a PUB that
            // also drains its ACKs here) isn't held up for the receive timeout.
            const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            rc = ReceiveLocked(is, header, ackRc);
        }
        // Reported with m_recvMutex released (the error handler may call back in)
        if (ackRc != 0) {
            ReportAckFailed(header.GetSeqNum(), ackRc, NAME);
        }
        return rc;
    }

    void SetTransportMonitor(ITransportMonitor* monitor) { m_transportMonitor = monitor; }
    void SetSendTransport(ITransport* transport) { m_sendTransport = transport; }
    void SetRecvTransport(ITransport* transport) { m_recvTransport = transport; }

private:
    static constexpr const char* NAME = "ArmLwipNetconnUdpTransport";

    /// Create() body; caller holds both locks. On failure sets why and err
    /// for the caller to log once the locks are released.
    int CreateLocked(Type type, const char* addr, uint16_t port, const char*& why, int& err)
    {
        CloseLocked();    // a second Create() replaces the connection instead of leaking it
        m_type = type;
        m_remotePort = port;

        // 1. Create a new UDP connection
        m_conn = netconn_new(NETCONN_UDP);
        if (m_conn == nullptr)
        {
            why = "netconn_new";
            return -1;
        }

        // 2. Configure Address
        if (type == Type::PUB)
        {
            // Parse string IP to LwIP ip_addr_t
            if (addr == nullptr || ipaddr_aton(addr, &m_remoteIp) == 0)
            {
                why = "invalid IP address";
                CloseLocked(); // Prevent memory leak on invalid IP
                return -1;
            }
        }
        else
        {
            // Bind to all interfaces (IP_ADDR_ANY) on the specified port
            const err_t e = netconn_bind(m_conn, IP_ADDR_ANY, port);
            if (e != ERR_OK)
            {
                why = "bind";
                err = e;
                CloseLocked(); // Prevent memory leak on bind failure
                return -1;
            }
        }

        // PUB: a short timeout, so polling for ACKs doesn't hang. SUB: a
        // timeout, so the receive thread can check for exit. Receive() applies it.
        const auto t = (type == Type::PUB) ? dmq::UDP_PUB_RECV_TIMEOUT : dmq::UDP_SUB_RECV_TIMEOUT;
        m_recvTimeoutMs.store(ClampMs(t), std::memory_order_relaxed);
        m_appliedTimeoutMs = -1;
        return 0;
    }

    /// A timeout as the netconn takes it: 0 (poll once) for 0 or less, at
    /// most INT_MAX ms. Never negative: -1 marks "not applied yet".
    static int ClampMs(std::chrono::milliseconds t)
    {
        if (t.count() <= 0) {
            return 0;
        }
        return (t.count() > INT_MAX) ? INT_MAX : static_cast<int>(t.count());
    }

    /// Caller holds both locks.
    void CloseLocked()
    {
        if (m_conn)
        {
            (void)netconn_delete(m_conn);   // nothing to do about a failed delete
            m_conn = nullptr;
        }
    }

    /// Receive() body; caller holds m_recvMutex. ackRc is the failed ACK send's
    /// result, for the caller to report after releasing it.
    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header, int& ackRc)
    {
        if (m_recvTransport != this || !m_conn) {
            return -1;
        }

        // The timeout SetRecvTimeout() asked for, applied here where no
        // netconn_recv() can be running. 0: one poll, by a per-call flag (not
        // netconn_set_nonblocking(), which rewrites flags lwIP's thread also
        // writes).
        const int timeoutMs = m_recvTimeoutMs.load(std::memory_order_relaxed);
        if (timeoutMs != m_appliedTimeoutMs) {
            netconn_set_recvtimeout(m_conn, timeoutMs);
            m_appliedTimeoutMs = timeoutMs;
        }

        struct netbuf* buf = nullptr;
        err_t err = netconn_recv_udp_raw_netbuf_flags(m_conn, &buf,
                                                      static_cast<u8_t>(timeoutMs == 0 ? NETCONN_DONTBLOCK : 0));

        if (err == ERR_TIMEOUT || err == ERR_WOULDBLOCK) return RECEIVE_NO_DATA;
        if (err != ERR_OK || buf == nullptr) return -1;

        uint16_t len = netbuf_len(buf);
        if (len < DmqHeader::HEADER_SIZE) {
            netbuf_delete(buf);
            return -1;
        }

        // Read Header (Network Byte Order)
        char headerBuf[DmqHeader::HEADER_SIZE];
        netbuf_copy(buf, headerBuf, DmqHeader::HEADER_SIZE);

        header.Decode(headerBuf);

        // One datagram is one message: the header length must match exactly
        // and fit the buffer. Anything else is malformed and must not be
        // delivered (cut short) or ACKed.
        const uint16_t payloadSize = header.GetLength();
        if (!header.IsValid() || len != DmqHeader::HEADER_SIZE + payloadSize ||
            payloadSize > BUFFER_SIZE) {
            netbuf_delete(buf);
            return -1;
        }

        // A SUB replies to whoever sent the last valid message. Only a SUB, and
        // only now: a stray or malformed datagram must never redirect where a
        // PUB sends.
        if (m_type == Type::SUB) {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            ip_addr_t* addr = netbuf_fromaddr(buf);
            if (addr) ip_addr_copy(m_remoteIp, *addr);
            m_remotePort = netbuf_fromport(buf);
        }

        // Extract Payload
        if (payloadSize > 0) {
            netbuf_copy_partial(buf, m_recvBuffer, payloadSize, DmqHeader::HEADER_SIZE);
            is.assign(m_recvBuffer, payloadSize);
        }

        netbuf_delete(buf);

        // ACK step (common/TransportAck.h): clear a received ACK in the monitor,
        // or ACK the message back through the send transport. Sent here, so a
        // SUB's ACK goes to this datagram's sender; a failure is reported by
        // Receive() once m_recvMutex is released.
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            ackRc = SendAck(*m_sendTransport, header.GetSeqNum());
        }

        return 0;
    }

    struct netconn* m_conn = nullptr;
    std::atomic<int> m_recvTimeoutMs{ 0 };   ///< SetRecvTimeout(); 0 = poll once
    int m_appliedTimeoutMs = -1;             ///< What the netconn has; under m_recvMutex
    ip_addr_t m_remoteIp{};
    uint16_t  m_remotePort = 0;
    Type m_type = Type::PUB;

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    // Datagram buffer (header + payload): DMQ_UDP_BUFFER_SIZE, default the
    // 1500-byte Ethernet MTU.
    static constexpr size_t BUFFER_SIZE = dmq::UDP_BUFFER_SIZE;
    char m_recvBuffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;        ///< Connection open/close and Send() state (remote address)
    dmq::RecursiveMutex m_recvMutex;    ///< Held by Receive(); taken before m_mutex
};

}

#endif // ARM_LWIP_NETCONN_UDP_TRANSPORT_H