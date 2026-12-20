#ifndef NNG_TRANSPORT_H
#define NNG_TRANSPORT_H

/// @file NngTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief NNG transport implementation for DelegateMQ.
/// 
/// @details
/// This class implements the ITransport interface using the NNG (Nanomsg Next Gen) 
/// lightweight messaging library. It supports multiple scalability protocols including 
/// PAIR (1-to-1 bidrectional) and PUB/SUB (1-to-many unidirectional).
/// 
/// Key Features:
/// 1. **Thread Safety**: NNG sockets are thread-safe; separate send and receive
///    locks guard this class's buffers, so Send() and Receive() run concurrently.
/// 2. **Scalability Protocols**: flexible configuration for different topologies:
///    * `PAIR_CLIENT`/`PAIR_SERVER`: Exclusive 1-to-1 connection.
///    * `PUB`/`SUB`: Efficient distribution to multiple subscribers.
/// 3. **Non-Blocking**: Uses asynchronous messaging patterns provided by NNG.
/// 4. **Reliability**: Integrates with `TransportMonitor` to providing sequence tracking 
///    and ACKs even over PUB/SUB (when a return channel is available).
/// 
/// @note Requires the `libnng` library.

// Winsock before any windows.h (applications may rely on it)
#if defined(_WIN32) || defined(_WIN64)
    #include <winsock2.h>
    #pragma comment(lib, "ws2_32.lib")
#else
    #include <arpa/inet.h>
#endif

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/DeferredLog.h"
#include <nng/nng.h>
#include <nng/protocol/pair0/pair.h>
#include <nng/protocol/pubsub0/pub.h>
#include <nng/protocol/pubsub0/sub.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <atomic>
#include <climits>
#include <mutex>
#include <thread>
#include <vector>

namespace dmq::transport {

/// @brief NNG transport class.
/// @details NNG sockets are internally thread-safe; separate send/receive buffer locks
/// allow concurrent Send() and Receive() on full-duplex PAIR sockets without stalling,
/// and Close() immediately wakes any blocked Receive() via nng_close().
class NngTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type
    {
        PAIR_CLIENT,
        PAIR_SERVER,
        PUB,
        SUB
    };

    /// @brief Optional socket configuration applied before dial/listen in Create().
    struct Options
    {
        /// Receive timeout in milliseconds (< 0 = NNG_DURATION_INFINITE, 0 = non-blocking).
        int recvTimeoutMs = 100;

        /// PUB/SUB only: prepend a 2-byte big-endian remoteId prefix so NNG filters
        /// subscriptions on the sender side via SubscribeId()/UnsubscribeId().
        /// Both PUB and SUB endpoints must use the same setting.
        bool filterById = false;

        /// Optional hook invoked right after nng_*_open() and before dial/listen.
        /// Return 0 on success; non-zero aborts Create().
        std::function<int(nng_socket)> onSocketCreated;
    };

    NngTransport() : m_sendTransport(this), m_recvTransport(this)
    {
    }

    ~NngTransport()
    {
        Destroy();
    }

    NngTransport(const NngTransport&) = delete;
    NngTransport& operator=(const NngTransport&) = delete;

    /// @return 0 on success, -1 on failure (logged with NNG's reason).
    int Create(Type type, const char* addr)
    {
        Options opts;
        {
            std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
            opts.recvTimeoutMs = m_recvTimeoutMs;
        }
        return Create(type, addr, opts);
    }

    /// @return 0 on success, -1 on failure (logged with NNG's reason).
    int Create(Type type, const char* addr, const Options& opts)
    {
        if (addr == nullptr) {
            DMQ_LOG_ERR("NngTransport", "Create: no address");
            return -1;
        }

        Close();

        nng_socket sock = NNG_SOCKET_INITIALIZER;
        bool isListen = false;
        int rc = 0;

        switch (type)
        {
        case Type::PAIR_CLIENT:
            rc = nng_pair0_open(&sock);
            isListen = false;
            break;
        case Type::PAIR_SERVER:
            rc = nng_pair0_open(&sock);
            isListen = true;
            break;
        case Type::PUB:
            rc = nng_pub0_open(&sock);
            isListen = true;
            break;
        case Type::SUB:
            rc = nng_sub0_open(&sock);
            isListen = false;
            break;
        default:
            DMQ_LOG_ERR("NngTransport", "invalid socket type");
            return -1;
        }

        if (rc != 0) {
            DMQ_LOG_ERR("NngTransport", "failed to open socket: %s", nng_strerror(rc));
            return -1;
        }

        // Called on the spot, never stored. Close the half-made socket, -1.
        auto failClose = [&](int errCode) {
            (void)errCode;      // logged by the caller where it has a reason
            nng_close(sock);
            return -1;
        };

        if (type != Type::PUB) {
            nng_duration timeout = (opts.recvTimeoutMs < 0)
                ? NNG_DURATION_INFINITE
                : static_cast<nng_duration>(opts.recvTimeoutMs);
            rc = nng_socket_set_ms(sock, NNG_OPT_RECVTIMEO, timeout);
            if (rc != 0) {
                DMQ_LOG_ERR("NngTransport", "failed to set the receive timeout: %s", nng_strerror(rc));
                return failClose(rc);
            }
        }

        const bool useIdPrefix = opts.filterById && (type == Type::PUB || type == Type::SUB);

        if (type == Type::SUB) {
            if (!useIdPrefix) {
                rc = nng_socket_set(sock, NNG_OPT_SUB_SUBSCRIBE, "", 0);
            } else {
                uint8_t ackPrefix[PREFIX_SIZE] = {
                    static_cast<uint8_t>(dmq::ACK_REMOTE_ID >> 8),
                    static_cast<uint8_t>(dmq::ACK_REMOTE_ID & 0xFF)
                };
                rc = nng_socket_set(sock, NNG_OPT_SUB_SUBSCRIBE, ackPrefix, PREFIX_SIZE);
            }
            if (rc != 0) {
                DMQ_LOG_ERR("NngTransport", "failed to set subscription filter: %s", nng_strerror(rc));
                return failClose(rc);
            }
        }

        if (opts.onSocketCreated) {
            rc = opts.onSocketCreated(sock);
            if (rc != 0) {
                DMQ_LOG_ERR("NngTransport", "onSocketCreated failed (%d)", rc);
                return failClose(rc);
            }
        }

        rc = isListen ? nng_listen(sock, addr, nullptr, 0) : nng_dial(sock, addr, nullptr, 0);
        if (rc != 0) {
            DMQ_LOG_ERR("NngTransport", "failed to %s address: %s",
                        isListen ? "listen on" : "dial", nng_strerror(rc));
            return failClose(rc);
        }

        nng_socket raced = NNG_SOCKET_INITIALIZER;
        {
            std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
            raced = m_nngSocket;    // another Create() finished meanwhile: replace it
            m_type = type;
            m_nngSocket = sock;
            m_recvTimeoutMs = opts.recvTimeoutMs;
            m_useIdPrefix = useIdPrefix;
        }
        m_errLatched.store(false);
        if (nng_socket_id(raced) != 0) {
            nng_close(raced);
        }

        return 0;
    }

    /// @brief Subscribe a filtered SUB socket (`Options::filterById = true`) to a remote ID.
    int SubscribeId(dmq::DelegateRemoteId id)
    {
        std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
        if (nng_socket_id(m_nngSocket) == 0 || m_type != Type::SUB || !m_useIdPrefix) {
            return -1;
        }
        uint8_t prefix[PREFIX_SIZE] = {
            static_cast<uint8_t>(id >> 8),
            static_cast<uint8_t>(id & 0xFF)
        };
        return (nng_socket_set(m_nngSocket, NNG_OPT_SUB_SUBSCRIBE, prefix, PREFIX_SIZE) == 0) ? 0 : -1;
    }

    /// @brief Unsubscribe a filtered SUB socket (`Options::filterById = true`) from a remote ID.
    int UnsubscribeId(dmq::DelegateRemoteId id)
    {
        std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
        if (nng_socket_id(m_nngSocket) == 0 || m_type != Type::SUB || !m_useIdPrefix) {
            return -1;
        }
        uint8_t prefix[PREFIX_SIZE] = {
            static_cast<uint8_t>(id >> 8),
            static_cast<uint8_t>(id & 0xFF)
        };
        return (nng_socket_set(m_nngSocket, NNG_OPT_SUB_UNSUBSCRIBE, prefix, PREFIX_SIZE) == 0) ? 0 : -1;
    }

    /// @brief Return a copy of the underlying NNG socket handle.
    nng_socket GetSocket()
    {
        std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
        return m_nngSocket;
    }

    void Close()
    {
        nng_socket sock = NNG_SOCKET_INITIALIZER;
        {
            std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
            sock = m_nngSocket;
            m_nngSocket = NNG_SOCKET_INITIALIZER;
        }

        // nng_close() immediately unblocks any thread waiting in nng_recv()
        if (nng_socket_id(sock) != 0) {
            nng_close(sock);
        }
    }

    /// @brief Receive timeout; 0 = check once without waiting, negative = wait
    /// until a message arrives or Close(). A value past INT_MAX ms
    /// (dmq::WAIT_INFINITE) is clamped to INT_MAX (about 24 days).
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        DeferredLog<> log("NngTransport");   // first: logs after the lock is released
        std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
        const auto raw = timeout.count();
        m_recvTimeoutMs = (raw < 0) ? -1 : (raw > INT_MAX ? INT_MAX : static_cast<int>(raw));
        if (nng_socket_id(m_nngSocket) != 0 && m_type != Type::PUB)
        {
            nng_duration ms = (m_recvTimeoutMs < 0)
                ? NNG_DURATION_INFINITE
                : static_cast<nng_duration>(m_recvTimeoutMs);
            const int rc = nng_socket_set_ms(m_nngSocket, NNG_OPT_RECVTIMEO, ms);
            if (rc != 0)
                log.Wrn("failed to set the receive timeout: %s", nng_strerror(rc));
        }
    }

    /// @brief Close, then wait for a Send() or Receive() in progress on another
    /// thread to return (the destructor calls it).
    /// @note Don't call it from code that Receive() runs (a transport monitor
    /// or error handler on the receive thread): it would wait for itself.
    void Destroy()
    {
        Close();
        // Receive() releases m_recvMutex before its ACK, log and wait-out:
        // wait for it to return, not just to leave the lock
        while (m_receiving.load() != 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        std::lock_guard<dmq::RecursiveMutex> sendLock(m_sendMutex);
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        std::lock_guard<dmq::RecursiveMutex> sendLock(m_sendMutex);

        nng_socket sock = NNG_SOCKET_INITIALIZER;
        Type type = Type::PAIR_CLIENT;
        bool useIdPrefix = false;
        {
            std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
            sock = m_nngSocket;
            type = m_type;
            useIdPrefix = m_useIdPrefix;
        }

        if (os.fail() || nng_socket_id(sock) == 0) {
            return -1;
        }

        if (type == Type::SUB) {
            return -1;
        }

        if (m_sendTransport != this) {
            return -1;
        }

        const size_t prefixSize = useIdPrefix ? PREFIX_SIZE : 0;

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - prefixSize - DmqHeader::HEADER_SIZE)) {
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);

        if (useIdPrefix) {
            uint16_t id = wireHeader.GetId();
            m_sendBuffer[0] = static_cast<char>(id >> 8);
            m_sendBuffer[1] = static_cast<char>(id & 0xFF);
        }

        wireHeader.Encode(m_sendBuffer.data() + prefixSize);

        if (payloadLen > 0) {
            memcpy(m_sendBuffer.data() + prefixSize + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        size_t totalSize = prefixSize + DmqHeader::HEADER_SIZE + payloadLen;

        // Use NNG_FLAG_NONBLOCK to prevent deadlocks if peer is gone
        int err = nng_send(sock, static_cast<void*>(m_sendBuffer.data()), totalSize, NNG_FLAG_NONBLOCK);
        if (err != 0)
        {
            // NNG_EAGAIN means queue full (congestion), treat as error to trigger retry logic
            return -1;
        }

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        const InFlight busy(m_receiving);   // Destroy() waits for it
        is.assign(nullptr, 0);   // nothing until a message arrives
        RecvOutcome out;
        int rc = -1;
        {
            std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            rc = ReceiveLocked(is, header, out);
        }

        // Out of m_recvMutex: the ACK sends through a transport (maybe this
        // one) and reports a failure, the monitor calls the application, and
        // a log handler may do anything
        if (rc == 0)
            AckReceived(header, m_transportMonitor, out.ackPath, "NngTransport");
        if (out.oversize != 0)
            DMQ_LOG_WRN("NngTransport", "message of %u bytes larger than the buffer, dropped", static_cast<unsigned>(out.oversize));
        if (out.fail != nullptr) {
            // Every call would fail at once: log the first of a run, and wait
            // out the timeout so a polling loop can't spin
            if (!m_errLatched.exchange(true)) {
                if (out.err != 0)
                    DMQ_LOG_ERR("NngTransport", "%s failed: %s", out.fail, nng_strerror(out.err));
                else
                    DMQ_LOG_ERR("NngTransport", "%s", out.fail);
            }
            WaitOut(out.sock, out.timeoutMs);
        }
        return rc;
    }

    // Set a transport monitor for checking message ack
    void SetTransportMonitor(ITransportMonitor* transportMonitor)
    {
        m_transportMonitor = transportMonitor;
    }

    // Set an alternative send transport
    void SetSendTransport(ITransport* sendTransport)
    {
        m_sendTransport = sendTransport;
    }

    // Set an alternative receive transport
    void SetRecvTransport(ITransport* recvTransport)
    {
        m_recvTransport = recvTransport;
    }

private:
    /// Counts a call in progress for its whole scope.
    struct InFlight
    {
        explicit InFlight(std::atomic<int>& n) : m_n(n) { ++m_n; }   // dmq-allow: atomic-rmw (desktop-only transport)
        ~InFlight() { --m_n; }   // dmq-allow: atomic-rmw (desktop-only transport)
        InFlight(const InFlight&) = delete;
        InFlight& operator=(const InFlight&) = delete;
        std::atomic<int>& m_n;
    };

    /// What Receive() does once m_recvMutex is released.
    struct RecvOutcome
    {
        ITransport* ackPath = nullptr;  ///< ACK the message through this (none: nullptr)
        size_t oversize = 0;            ///< An oversize message was dropped
        const char* fail = nullptr;     ///< A failure that would repeat at once
        int err = 0;                    ///< Its NNG error, if any
        nng_socket sock = NNG_SOCKET_INITIALIZER;
        int timeoutMs = 0;
    };

    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header, RecvOutcome& out)
    {
        nng_socket sock = NNG_SOCKET_INITIALIZER;
        Type type = Type::PAIR_CLIENT;
        bool useIdPrefix = false;
        {
            std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
            sock = m_nngSocket;
            type = m_type;
            useIdPrefix = m_useIdPrefix;
            out.timeoutMs = m_recvTimeoutMs;
        }
        out.sock = sock;

        if (nng_socket_id(sock) == 0) {
            return -1;      // closed
        }

        if (type == Type::PUB) {
            out.fail = "Receive() on a PUB socket";
            return -1;
        }

        if (m_recvTransport != this) {
            out.fail = "Receive() with another receive transport set";
            return -1;
        }

        size_t size = m_buffer.size();

        // Receive with configured timeout (unblocked immediately if Close() closes sock)
        int err = nng_recv(sock, m_buffer.data(), &size, 0);
        if (err == NNG_ETIMEDOUT || err == NNG_EAGAIN) {
            m_errLatched.store(false);
            return RECEIVE_NO_DATA;
        }
        if (err == NNG_ECLOSED) {
            return -1;      // Close() ended the wait
        }
        if (err != 0) {
            out.fail = "nng_recv";
            out.err = err;
            return -1;
        }
        m_errLatched.store(false);

        const size_t prefixSize = useIdPrefix ? PREFIX_SIZE : 0;

        if (size < prefixSize + DmqHeader::HEADER_SIZE) {
            return -1;
        }

        // Never trust a size beyond what the buffer holds.
        if (size > m_buffer.size()) {
            out.oversize = size;
            return -1;
        }

        // 1. Read Header (Network Byte Order)
        header.Decode(m_buffer.data() + prefixSize);

        if (!header.IsValid()) {
            return -1;
        }

        if (useIdPrefix) {
            uint16_t prefixId = static_cast<uint16_t>(
                (static_cast<uint16_t>(static_cast<uint8_t>(m_buffer[0])) << 8) |
                static_cast<uint8_t>(m_buffer[1]));
            if (prefixId != header.GetId()) {
                return -1;
            }
        }

        // 2. Write payload
        // One message per NNG message: the header length must match exactly. Anything
        // else is malformed and must not be delivered (cut short) or ACKed.
        uint16_t payloadSize = header.GetLength();
        if (payloadSize != size - prefixSize - DmqHeader::HEADER_SIZE)
            return -1;

        if (payloadSize > 0) {
            is.assign(m_buffer.data() + prefixSize + DmqHeader::HEADER_SIZE, payloadSize);
        }

        // ACK step (common/TransportAck.h), run by Receive() after the lock:
        // clear a received ACK in the monitor, or ACK the message back
        // through the send transport. A SUB socket can't send: with no other
        // send transport set it has no path for an ACK (each attempt used to
        // fail and be reported).
        out.ackPath = (m_sendTransport == this && type == Type::SUB) ? nullptr : m_sendTransport;

        return 0;  // Success
    }

    /// Sleep for the receive timeout (FAIL_WAIT_MS if it has none) in
    /// slices; Close() or Create() replacing the socket cuts it short.
    void WaitOut(nng_socket sock, int timeoutMs)
    {
        const int ms = (timeoutMs >= 0) ? timeoutMs : FAIL_WAIT_MS;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<dmq::RecursiveMutex> lock(m_stateMutex);
                if (nng_socket_id(m_nngSocket) != nng_socket_id(sock))
                    return;
            }
            const auto left = deadline - std::chrono::steady_clock::now();
            const auto slice = std::chrono::milliseconds(WAIT_SLICE_MS);
            std::this_thread::sleep_for(left < slice ? left : slice);
        }
    }

    static constexpr int FAIL_WAIT_MS = 100;   ///< Failure wait when the receive timeout is infinite
    static constexpr int WAIT_SLICE_MS = 5;
    std::atomic<bool> m_errLatched{ false };   ///< A failing run was logged
    std::atomic<int> m_receiving{ 0 };         ///< Receive() calls in progress (Destroy() waits for 0)

    nng_socket m_nngSocket = NNG_SOCKET_INITIALIZER;
    Type m_type = Type::PAIR_CLIENT;
    int m_recvTimeoutMs = 100;
    bool m_useIdPrefix = false;

    dmq::RecursiveMutex m_stateMutex;
    dmq::RecursiveMutex m_sendMutex;
    dmq::RecursiveMutex m_recvMutex;

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    static constexpr size_t PREFIX_SIZE = 2;
    /// A whole message (DMQ_MAX_MESSAGE_SIZE) plus header and ID prefix
    static constexpr size_t BUFFER_SIZE = PREFIX_SIZE + DmqHeader::HEADER_SIZE + dmq::MAX_MESSAGE_SIZE;
    std::vector<char> m_buffer = std::vector<char>(BUFFER_SIZE);       // heap: desktop only
    std::vector<char> m_sendBuffer = std::vector<char>(BUFFER_SIZE);
};

} // namespace dmq::transport

#endif
