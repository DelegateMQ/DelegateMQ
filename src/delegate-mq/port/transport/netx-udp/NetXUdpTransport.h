#ifndef NETX_UDP_TRANSPORT_H
#define NETX_UDP_TRANSPORT_H

/// @file NetXUdpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief NetX (ThreadX) UDP transport implementation for DelegateMQ.
///
/// @details
/// This class implements the ITransport interface using the Azure RTOS NetX (or NetX Duo)
/// network stack. It is designed for embedded targets running ThreadX.
///
/// **Dependencies:**
/// * ThreadX (`tx_api.h`)
/// * NetX (`nx_api.h`)
/// * A valid `NX_IP` instance and `NX_PACKET_POOL` must be provided at construction.
///
/// **Key Features:**
/// 1.  **Direct Execution**: Executes network operations directly on the calling thread.
/// 2.  **Thread Safety**: `dmq::RecursiveMutex` locks protect the NetX socket
///     (`m_recvMutex` for Receive(), `m_mutex` for Send() and setup).
/// 3.  **Reliability**: Integrated with `TransportMonitor` for ACKs/Retries.
/// 4.  **Robustness**: Validates packet allocation and append results to prevent corruption.
/// 5.  **Queue**: NetX holds up to `DMQ_NETX_UDP_QUEUE_MAX` datagrams for the
///     socket between Receive() calls and drops new ones beyond that.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "nx_api.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace dmq::transport {

class NetXUdpTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type
    {
        PUB,
        SUB
    };

    /// @brief Constructor
    /// @param ip_ptr Pointer to the initialized NetX IP instance.
    /// @param pool_ptr Pointer to the packet pool for allocating UDP packets.
    NetXUdpTransport(NX_IP* ip_ptr, NX_PACKET_POOL* pool_ptr)
        : m_ip(ip_ptr)
        , m_pool(pool_ptr)
        , m_sendTransport(this)
        , m_recvTransport(this)
    {
        memset(&m_socket, 0, sizeof(m_socket));
    }

    ~NetXUdpTransport()
    {
        Close();
    }

    NetXUdpTransport(const NetXUdpTransport&) = delete;
    NetXUdpTransport& operator=(const NetXUdpTransport&) = delete;

    /// @brief Initialize the UDP socket. PUB sends to addr:port (and drains ACKs);
    /// SUB binds port and receives.
    /// @return 0 on success, -1 on failure (logged).
    /// @note Receive() blocks up to the receive timeout when nothing arrives:
    /// DMQ_UDP_PUB_RECV_TIMEOUT_MS (2 ms) for PUB, DMQ_UDP_SUB_RECV_TIMEOUT_MS (2 s)
    /// for SUB. A thread that polls a SUB socket between other work (a timer, a
    /// loop that also drains ACKs) stalls for the full 2 s each idle poll: call
    /// SetRecvTimeout() with a short timeout after Create().
    int Create(Type type, const char* addr_str, uint16_t port)
    {
        const char* why = nullptr;
        UINT status = NX_SUCCESS;
        int rc = -1;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            rc = CreateLocked(type, addr_str, port, why, status);
        }
        // Logged with the locks released: a log sink may send over this transport
        if (rc != 0) {
            DMQ_LOG_ERR(NAME, "Create() failed: %s (status 0x%x)", why ? why : "?", static_cast<unsigned>(status));
        }
        return rc;
    }

    /// @details Waits for a Receive() in progress on another thread to return
    /// (at most its receive timeout) first.
    void Close()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        CloseLocked();
    }

    /// @brief How long Receive() waits for a datagram (0 = poll once).
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        // Convert ms to ThreadX ticks
        const auto ms = timeout.count();
        ULONG ticks = (ms <= 0) ? 0 : static_cast<ULONG>((static_cast<uint64_t>(ms) * TX_TIMER_TICKS_PER_SECOND) / 1000u);
        if (ticks == 0 && ms > 0) ticks = 1;
        m_recvTimeout.store(ticks, std::memory_order_relaxed);
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);

        if (os.fail() || m_socket.nx_udp_socket_id == 0) {
            return -1;
        }

        // Block regular data on SUB socket (only ACKs allowed)
        if (m_type == Type::SUB && header.GetId() != dmq::ACK_REMOTE_ID) {
            return -1;
        }

        if (m_sendTransport != this) {
            return -1;
        }

        const dmq::ByteWriter& payload = os;
        // The receiver's buffer (same DMQ_UDP_BUFFER_SIZE) must hold the datagram.
        if (payload.size() > dmq::UDP_BUFFER_SIZE - DmqHeader::HEADER_SIZE) {
            return -1;
        }

        // 1. Allocate NetX Packet
        NX_PACKET* packet_ptr = nullptr;
        UINT ret = nx_packet_allocate(m_pool, &packet_ptr, NX_UDP_PACKET, NX_NO_WAIT);
        if (ret != NX_SUCCESS) {
            return -1;
        }

        // 2. Prepare Header (Network Byte Order)
        DmqHeader headerCopy = header;
        headerCopy.SetLength(static_cast<uint16_t>(payload.size()));

        UCHAR headerBuf[DmqHeader::HEADER_SIZE];
        headerCopy.Encode(headerBuf);

        // 3. Append Data (With Error Checks)
        // Check return value of every append. If one fails, the packet is corrupted/partial.
        // An ACK has no payload, and NetX's checked API rejects a zero-byte
        // append (NX_SIZE_ERROR), which would drop every ACK.
        if (nx_packet_data_append(packet_ptr, headerBuf, sizeof(headerBuf), m_pool, NX_NO_WAIT) != NX_SUCCESS ||
            (payload.size() > 0 &&
             nx_packet_data_append(packet_ptr, const_cast<VOID*>(static_cast<const VOID*>(payload.data())),
                                   static_cast<ULONG>(payload.size()), m_pool, NX_NO_WAIT) != NX_SUCCESS)) {
            (void)nx_packet_release(packet_ptr);   // ours: never handed to NetX
            return -1;
        }

        // 4. Send. On failure the packet is still ours to release.
        ret = nx_udp_socket_send(&m_socket, packet_ptr, m_targetIp, m_port);
        if (ret != NX_SUCCESS) {
            (void)nx_packet_release(packet_ptr);
            return -1;
        }

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        int ackRc = 0;
        int rc = -1;
        {
            // m_recvMutex, not m_mutex: a Send() on another thread isn't held up
            // for the receive timeout.
            const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            rc = ReceiveLocked(is, header, ackRc);
        }
        // Reported with m_recvMutex released (the error handler may call back in)
        if (ackRc != 0) {
            ReportAckFailed(header.GetSeqNum(), ackRc, NAME);
        }
        return rc;
    }

    void SetTransportMonitor(ITransportMonitor* tm) { m_transportMonitor = tm; }
    void SetSendTransport(ITransport* st) { m_sendTransport = st; }
    void SetRecvTransport(ITransport* rt) { m_recvTransport = rt; }

private:
    static constexpr const char* NAME = "NetXUdpTransport";

    /// Dotted IPv4 ("192.168.1.10", nothing after it) to a host-order ULONG.
    static bool ParseIpv4(const char* s, ULONG& out)
    {
        unsigned int a = 0, b = 0, c = 0, d = 0;
        char extra = 0;
        if (s == nullptr ||
            std::sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4 ||
            a > 255u || b > 255u || c > 255u || d > 255u) {
            return false;
        }
        out = (static_cast<ULONG>(a) << 24) | (static_cast<ULONG>(b) << 16) |
              (static_cast<ULONG>(c) << 8) | static_cast<ULONG>(d);
        return true;
    }

    /// Create() body; caller holds both locks. On failure sets why and
    /// status for the caller to log once the locks are released.
    int CreateLocked(Type type, const char* addr_str, uint16_t port, const char*& why, UINT& status)
    {
        CloseLocked();    // a second Create() replaces the socket instead of leaking it

        if (m_ip == nullptr || m_pool == nullptr) {
            why = "no NX_IP or NX_PACKET_POOL";
            return -1;
        }

        m_type = type;
        m_port = port;

        // Parse IP Address (required for PUB). NetX takes host byte order.
        m_targetIp = 0;
        if (type == Type::PUB && !ParseIpv4(addr_str, m_targetIp)) {
            why = "invalid IP address";
            return -1;
        }

        // Create the UDP Socket
        status = nx_udp_socket_create(m_ip, &m_socket, const_cast<CHAR*>("DelegateMQ_Sock"),
                                      NX_IP_NORMAL, NX_FRAGMENT_OKAY, 0x80, dmq::NETX_UDP_QUEUE_MAX);
        if (status != NX_SUCCESS) {
            memset(&m_socket, 0, sizeof(m_socket));
            why = "nx_udp_socket_create";
            return -1;
        }

        // Bind
        status = nx_udp_socket_bind(&m_socket, (type == Type::SUB) ? port : NX_ANY_PORT, NX_WAIT_FOREVER);
        if (status != NX_SUCCESS) {
            (void)nx_udp_socket_delete(&m_socket);   // unbound: nothing else to undo
            memset(&m_socket, 0, sizeof(m_socket));
            why = "nx_udp_socket_bind";
            return -1;
        }

        SetRecvTimeout(type == Type::PUB ? dmq::UDP_PUB_RECV_TIMEOUT : dmq::UDP_SUB_RECV_TIMEOUT);
        return 0;
    }

    /// Caller holds both locks.
    void CloseLocked()
    {
        if (m_socket.nx_udp_socket_id != 0)
        {
            // Nothing to do about a failure: the socket is abandoned either way
            (void)nx_udp_socket_unbind(&m_socket);
            (void)nx_udp_socket_delete(&m_socket);
            memset(&m_socket, 0, sizeof(m_socket));
        }
    }

    /// Receive() body; caller holds m_recvMutex. ackRc is the failed ACK send's
    /// result, for the caller to report after releasing it.
    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header, int& ackRc)
    {
        if (m_recvTransport != this || m_socket.nx_udp_socket_id == 0) {
            return -1;
        }

        NX_PACKET* packet_ptr = nullptr;

        // Use configured timeout
        UINT ret = nx_udp_socket_receive(&m_socket, &packet_ptr, m_recvTimeout.load(std::memory_order_relaxed));
        if (ret == NX_NO_PACKET) {
            return RECEIVE_NO_DATA;
        }
        if (ret != NX_SUCCESS) {
            return -1;
        }

        // --- Extract Source Info for ACKs ---
        // A datagram whose sender can't be read can't be ACKed (a SUB would
        // otherwise reply to 0.0.0.0:0 from now on): dropped as malformed.
        ULONG srcIp = 0;
        UINT srcPort = 0;
        if (nx_udp_source_extract(packet_ptr, &srcIp, &srcPort) != NX_SUCCESS) {
            (void)nx_packet_release(packet_ptr);
            return -1;
        }

        // Validate total length before attempting retrieve
        if (packet_ptr->nx_packet_length > sizeof(m_recvBuffer)) {
            (void)nx_packet_release(packet_ptr);
            return -1; // Packet too large for buffer
        }

        // Retrieve copies data out of packet (handling chained packets if necessary)
        ULONG bytesRead = 0;
        ret = nx_packet_data_retrieve(packet_ptr, m_recvBuffer, &bytesRead);
        (void)nx_packet_release(packet_ptr);   // ours since the receive; can't fail usefully

        if (ret != NX_SUCCESS || bytesRead < DmqHeader::HEADER_SIZE) {
            return -1;
        }

        // Parse Header
        header.Decode(m_recvBuffer);
        if (!header.IsValid()) {
            return -1;
        }

        // One datagram is one message: the header length must match exactly.
        // Anything else is malformed and must not be delivered or ACKed.
        if (bytesRead != static_cast<ULONG>(DmqHeader::HEADER_SIZE + header.GetLength())) {
            return -1;
        }

        // A SUB replies to whoever sent the last valid message. Updated only
        // now, after validation, and under m_mutex since Send() uses it.
        if (m_type == Type::SUB) {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            m_targetIp = srcIp;
            m_port = srcPort;
        }

        // The payload, viewed in place in m_recvBuffer
        is.assign(reinterpret_cast<const char*>(m_recvBuffer + DmqHeader::HEADER_SIZE), header.GetLength());

        // ACK step (common/TransportAck.h): clear a received ACK in the monitor,
        // or ACK the message back through the send transport. Sent here, so a
        // SUB's ACK goes to this datagram's sender; a failure is reported by
        // Receive() once m_recvMutex is released.
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            ackRc = SendAck(*m_sendTransport, header.GetSeqNum());
        }

        return 0;
    }

    NX_IP* m_ip = nullptr;
    NX_PACKET_POOL* m_pool = nullptr;
    NX_UDP_SOCKET m_socket;
    dmq::RecursiveMutex m_mutex;        ///< Socket setup and Send() state (target address)
    dmq::RecursiveMutex m_recvMutex;    ///< Held by Receive(); taken before m_mutex

    /// Receive buffer (header + payload), DMQ_UDP_BUFFER_SIZE. A member, not a
    /// stack array: thread stacks on these targets are small.
    UCHAR m_recvBuffer[dmq::UDP_BUFFER_SIZE];

    ULONG m_targetIp = 0;
    UINT  m_port = 0;

    Type m_type = Type::PUB;

    std::atomic<ULONG> m_recvTimeout{ 1 }; // Default 1 tick

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;
};

}

#endif // NETX_UDP_TRANSPORT_H
