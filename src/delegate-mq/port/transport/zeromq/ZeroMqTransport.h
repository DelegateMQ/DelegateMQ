#ifndef ZEROMQ_TRANSPORT_H
#define ZEROMQ_TRANSPORT_H

/// @file ZeroMqTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief ZeroMQ transport implementation for DelegateMQ.
/// 
/// @details
/// This class implements the ITransport interface using the ZeroMQ high-performance 
/// asynchronous messaging library. It supports multiple patterns including PAIR (1-to-1) 
/// and PUB/SUB (1-to-many).
/// 
/// Key Features:
/// 1. **Thread Safety**: Uses a `dmq::RecursiveMutex` to protect the ZeroMQ socket
///    and short `zmq_poll()` slices in `Receive()` so concurrent `Send()` and `Close()`
///    calls on a full-duplex PAIR socket are not stalled by a long receive timeout.
/// 2. **Flexible Patterns**: Supports both bidirectional (PAIR) and unidirectional (PUB/SUB)
///    communication topologies over `tcp://`, `ipc://`, or `inproc://`.
/// 3. **Optional Shared Context**: Pass an existing `zmq_ctx` to the constructor to share
///    ZeroMQ's I/O thread pool across multiple transport instances.
/// 4. **Socket Options & Filtering**: Optional `Options` struct configures HWM, TCP keepalive,
///    `ZMQ_CONFLATE`, a pre-bind/connect `onSocketCreated` hook (e.g., CURVE encryption),
///    and opt-in sender-side `PUB`/`SUB` filtering by `DelegateRemoteId`.
/// 5. **Reliability**: Integrates with `TransportMonitor` to provide sequence tracking 
///    and ACKs even over PUB/SUB (when a return channel is available).
/// 
/// @note Requires the `libzmq` library.

// Add Windows Sockets headers for htons/ntohs
#if defined(_WIN32) || defined(_WIN64)
    #include <winsock2.h>
    #pragma comment(lib, "ws2_32.lib")
#else
    #include <arpa/inet.h>
#endif

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include <zmq.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <functional>
#include <mutex>
#include <thread>

namespace dmq::transport {

/// @brief ZeroMQ transport class.
/// @details Executes directly on the caller's thread, protected by a mutex
/// to prevent concurrent access to the underlying ZeroMQ socket.
class ZeroMqTransport : public ITransport
{
public:
    enum class Type
    {
        PAIR_CLIENT,
        PAIR_SERVER,
        PUB,
        SUB
    };

    /// @brief Optional socket configuration applied before bind/connect in Create().
    struct Options
    {
        /// Receive timeout in milliseconds (-1 = infinite, 0 = non-blocking).
        int recvTimeoutMs = 100;

        /// ZMQ_SNDHWM (< 0 leaves ZeroMQ default unchanged).
        int sndHwm = -1;

        /// ZMQ_RCVHWM (< 0 leaves ZeroMQ default unchanged).
        int rcvHwm = -1;

        /// ZMQ_TCP_KEEPALIVE (-1 = default, 0 = disabled, 1 = enabled).
        int tcpKeepalive = -1;

        /// ZMQ_CONFLATE: keep only the last inbound/outbound message (PUB/SUB only;
        /// ZeroMQ does not conflate PAIR sockets).
        bool conflate = false;

        /// PUB/SUB only: prepend a 2-byte big-endian remoteId prefix so ZeroMQ filters
        /// subscriptions on the sender side via SubscribeId()/UnsubscribeId().
        /// Both PUB and SUB endpoints must use the same setting.
        bool filterById = false;

        /// Optional hook invoked right after zmq_socket() and before zmq_bind()/zmq_connect().
        /// Use for CURVE keys, ZMQ_HEARTBEAT_IVL, ZMQ_TCP_KEEPALIVE_IDLE, etc.
        /// Return 0 on success; non-zero aborts Create().
        std::function<int(void* zmqSocket)> onSocketCreated;
    };

    /// @brief Construct a ZeroMqTransport.
    /// @param[in] sharedContext Optional caller-owned ZeroMQ context (`zmq_ctx_new()`).
    ///            When nullptr (default), the transport creates and owns its own context.
    explicit ZeroMqTransport(void* sharedContext = nullptr)
        : m_zmqContext(sharedContext)
        , m_ownsContext(sharedContext == nullptr)
        , m_sendTransport(this)
        , m_recvTransport(this)
    {
    }

    ~ZeroMqTransport()
    {
        Destroy();
    }

    ZeroMqTransport(const ZeroMqTransport&) = delete;
    ZeroMqTransport& operator=(const ZeroMqTransport&) = delete;

    int Create(Type type, const char* addr)
    {
        return Create(type, addr, Options{});
    }

    int Create(Type type, const char* addr, const Options& opts)
    {
        if (addr == nullptr) {
            return 1;
        }

        Close();

        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);

        m_closing.store(false, std::memory_order_release);

        if (m_zmqContext == nullptr) {
            m_zmqContext = zmq_ctx_new();
            m_ownsContext = true;
            if (m_zmqContext == nullptr) {
                return 1;
            }
        }

        int zmqType = 0;
        bool isBind = false;
        switch (type)
        {
        case Type::PAIR_CLIENT:
            zmqType = ZMQ_PAIR;
            isBind = false;
            break;
        case Type::PAIR_SERVER:
            zmqType = ZMQ_PAIR;
            isBind = true;
            break;
        case Type::PUB:
            zmqType = ZMQ_PUB;
            isBind = true;
            break;
        case Type::SUB:
            zmqType = ZMQ_SUB;
            isBind = false;
            break;
        default:
            perror("Invalid socket type");
            return 1;
        }

        void* sock = zmq_socket(m_zmqContext, zmqType);
        if (sock == nullptr) {
            perror("zmq_socket failed");
            return 1;
        }

        auto failClose = [&]() {
            int linger = 0;
            zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof(linger));
            zmq_close(sock);
            return 1;
        };

        if (opts.sndHwm >= 0) {
            if (zmq_setsockopt(sock, ZMQ_SNDHWM, &opts.sndHwm, sizeof(opts.sndHwm)) != 0)
                return failClose();
        }
        if (opts.rcvHwm >= 0) {
            if (zmq_setsockopt(sock, ZMQ_RCVHWM, &opts.rcvHwm, sizeof(opts.rcvHwm)) != 0)
                return failClose();
        }
        if (opts.tcpKeepalive >= 0) {
            if (zmq_setsockopt(sock, ZMQ_TCP_KEEPALIVE, &opts.tcpKeepalive, sizeof(opts.tcpKeepalive)) != 0)
                return failClose();
        }
        if (opts.conflate) {
            int conflateVal = 1;
            if (zmq_setsockopt(sock, ZMQ_CONFLATE, &conflateVal, sizeof(conflateVal)) != 0)
                return failClose();
        }

        if (type != Type::PUB) {
            int timeout = opts.recvTimeoutMs;
            if (zmq_setsockopt(sock, ZMQ_RCVTIMEO, &timeout, sizeof(timeout)) != 0)
                return failClose();
        }

        if (opts.onSocketCreated) {
            if (opts.onSocketCreated(sock) != 0)
                return failClose();
        }

        int rc = isBind ? zmq_bind(sock, addr) : zmq_connect(sock, addr);
        if (rc != 0) {
            perror(isBind ? "zmq_bind failed" : "zmq_connect failed");
            return failClose();
        }

        m_type = type;
        m_zmq = sock;
        m_recvTimeoutMs.store(opts.recvTimeoutMs, std::memory_order_release);
        m_useIdPrefix = opts.filterById && (type == Type::PUB || type == Type::SUB);

        if (m_type == Type::SUB) {
            if (!m_useIdPrefix) {
                // Subscribe to all messages
                if (zmq_setsockopt(m_zmq, ZMQ_SUBSCRIBE, "", 0) != 0) {
                    Close();
                    return 1;
                }
            } else {
                // Always subscribe to ACK frames so TransportMonitor ACKs are received
                uint8_t ackPrefix[PREFIX_SIZE] = {
                    static_cast<uint8_t>(dmq::ACK_REMOTE_ID >> 8),
                    static_cast<uint8_t>(dmq::ACK_REMOTE_ID & 0xFF)
                };
                if (zmq_setsockopt(m_zmq, ZMQ_SUBSCRIBE, ackPrefix, PREFIX_SIZE) != 0) {
                    Close();
                    return 1;
                }
            }
        }

        return 0;
    }

    /// @brief Subscribe a filtered SUB socket (`Options::filterById = true`) to a remote ID.
    int SubscribeId(dmq::DelegateRemoteId id)
    {
        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_zmq == nullptr || m_type != Type::SUB || !m_useIdPrefix) {
            return -1;
        }
        uint8_t prefix[PREFIX_SIZE] = {
            static_cast<uint8_t>(id >> 8),
            static_cast<uint8_t>(id & 0xFF)
        };
        return (zmq_setsockopt(m_zmq, ZMQ_SUBSCRIBE, prefix, PREFIX_SIZE) == 0) ? 0 : -1;
    }

    /// @brief Unsubscribe a filtered SUB socket (`Options::filterById = true`) from a remote ID.
    int UnsubscribeId(dmq::DelegateRemoteId id)
    {
        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_zmq == nullptr || m_type != Type::SUB || !m_useIdPrefix) {
            return -1;
        }
        uint8_t prefix[PREFIX_SIZE] = {
            static_cast<uint8_t>(id >> 8),
            static_cast<uint8_t>(id & 0xFF)
        };
        return (zmq_setsockopt(m_zmq, ZMQ_UNSUBSCRIBE, prefix, PREFIX_SIZE) == 0) ? 0 : -1;
    }

    /// @brief Access the underlying ZeroMQ socket handle (nullptr if closed).
    void* GetSocket()
    {
        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        return m_zmq;
    }

    /// @brief Access the underlying ZeroMQ context handle (may be nullptr before Create()).
    void* GetContext()
    {
        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        return m_zmqContext;
    }

    void Close()
    {
        m_closing.store(true, std::memory_order_release);

        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);

        if (m_zmq) {
            // Linger 0 ensures close doesn't block waiting for unsent messages
            int linger = 0;
            zmq_setsockopt(m_zmq, ZMQ_LINGER, &linger, sizeof(linger));
            zmq_close(m_zmq);
            m_zmq = nullptr;
        }
    }

    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        int ms = static_cast<int>(timeout.count());
        m_recvTimeoutMs.store(ms, std::memory_order_release);

        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_zmq && m_type != Type::PUB)
        {
            zmq_setsockopt(m_zmq, ZMQ_RCVTIMEO, &ms, sizeof(ms));
        }
    }

    void Destroy()
    {
        Close();

        // Only terminate a context that this transport created; caller-owned
        // shared contexts remain valid for other transports.
        if (m_zmqContext && m_ownsContext) {
            zmq_ctx_term(m_zmqContext);
            m_zmqContext = nullptr;
        }
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        if (m_closing.load(std::memory_order_acquire)) {
            return -1;
        }

        // Notify an idle Receive() poll loop that a sender is waiting for m_mutex
        m_sendWaiters.fetch_add(1, std::memory_order_release);
        std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_sendWaiters.fetch_sub(1, std::memory_order_release);

        if (os.fail() || m_zmq == nullptr || m_closing.load(std::memory_order_acquire)) {
            return -1;
        }

        if (m_type == Type::SUB) {
            return -1;
        }

        if (m_sendTransport != this) {
            return -1;
        }

        const size_t prefixSize = m_useIdPrefix ? PREFIX_SIZE : 0;

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - prefixSize - DmqHeader::HEADER_SIZE)) {
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);

        if (m_useIdPrefix) {
            uint16_t id = wireHeader.GetId();
            m_sendBuffer[0] = static_cast<char>(id >> 8);
            m_sendBuffer[1] = static_cast<char>(id & 0xFF);
        }

        wireHeader.Encode(m_sendBuffer + prefixSize);

        if (payloadLen > 0) {
            memcpy(m_sendBuffer + prefixSize + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        size_t totalSize = prefixSize + DmqHeader::HEADER_SIZE + payloadLen;

        // Send data using ZeroMQ
        int err = zmq_send(m_zmq, m_sendBuffer, totalSize, ZMQ_DONTWAIT);
        if (err == -1)
        {
            // EAGAIN is common if queue is full
            return -1;
        }

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives

        if (m_closing.load(std::memory_order_acquire)) {
            return -1;
        }

        const int timeoutMs = m_recvTimeoutMs.load(std::memory_order_acquire);
        const auto deadline = (timeoutMs > 0)
            ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs))
            : std::chrono::steady_clock::time_point{};

        for (;;)
        {
            if (m_closing.load(std::memory_order_acquire)) {
                return -1;
            }

            {
                std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);

                if (m_zmq == nullptr || m_closing.load(std::memory_order_acquire)) {
                    return -1;
                }

                if (m_type == Type::PUB || m_recvTransport != this) {
                    return -1;
                }

                // Fast path: drain immediately if a frame is already queued
                int size = zmq_recv(m_zmq, m_buffer, BUFFER_SIZE, ZMQ_DONTWAIT);
                if (size >= 0) {
                    return ProcessReceivedFrame(size, is, header);
                }
                if (zmq_errno() != EAGAIN) {
                    return -1;
                }

                if (timeoutMs == 0) {
                    return RECEIVE_NO_DATA;
                }

                long sliceMs = POLL_SLICE_MS;
                if (timeoutMs > 0) {
                    auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) {
                        return RECEIVE_NO_DATA;
                    }
                    auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                    if (remMs <= 0) {
                        remMs = 1;
                    }
                    sliceMs = (remMs < POLL_SLICE_MS) ? static_cast<long>(remMs) : POLL_SLICE_MS;
                }

                zmq_pollitem_t item = { m_zmq, 0, ZMQ_POLLIN, 0 };
                int rc = zmq_poll(&item, 1, sliceMs);
                if (rc < 0) {
                    if (zmq_errno() == EINTR) {
                        continue;
                    }
                    return -1;
                }

                if (rc > 0 && (item.revents & ZMQ_POLLIN)) {
                    size = zmq_recv(m_zmq, m_buffer, BUFFER_SIZE, ZMQ_DONTWAIT);
                    if (size >= 0) {
                        return ProcessReceivedFrame(size, is, header);
                    }
                    if (zmq_errno() != EAGAIN) {
                        return -1;
                    }
                }
            }

            // Let a waiting Send() on a full-duplex PAIR socket acquire m_mutex promptly
            if (m_sendWaiters.load(std::memory_order_acquire) > 0) {
                std::this_thread::yield();
            }
        }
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
    int ProcessReceivedFrame(int size, dmq::ByteReader& is, DmqHeader& header)
    {
        // zmq_recv() truncates a message longer than the buffer but returns its
        // full length. Drop it: only BUFFER_SIZE bytes were stored.
        if (size < 0 || static_cast<size_t>(size) > BUFFER_SIZE) {
            return -1;
        }

        const size_t prefixSize = m_useIdPrefix ? PREFIX_SIZE : 0;

        if (static_cast<size_t>(size) < prefixSize + DmqHeader::HEADER_SIZE) {
            return -1;
        }

        // 1. Read Header (Network Byte Order)
        header.Decode(m_buffer + prefixSize);

        if (!header.IsValid()) {
            return -1;
        }

        if (m_useIdPrefix) {
            uint16_t prefixId = static_cast<uint16_t>(
                (static_cast<uint16_t>(static_cast<uint8_t>(m_buffer[0])) << 8) |
                static_cast<uint8_t>(m_buffer[1]));
            if (prefixId != header.GetId()) {
                return -1;
            }
        }

        // 2. Write payload
        // One message per ZeroMQ message: the header length must match exactly. Anything
        // else is malformed and must not be delivered (cut short) or ACKed.
        uint16_t payloadSize = header.GetLength();
        if (payloadSize != static_cast<size_t>(size) - prefixSize - DmqHeader::HEADER_SIZE)
            return -1;

        if (payloadSize > 0) {
            is.assign(m_buffer + prefixSize + DmqHeader::HEADER_SIZE, payloadSize);
        }

        // ACK step (common/TransportAck.h): clear a received ACK in the monitor,
        // or ACK the message back through the send transport
        AckReceived(header, m_transportMonitor, m_sendTransport, "ZeroMqTransport");

        return 0;  // Success
    }

    void* m_zmqContext = nullptr;
    bool m_ownsContext = true;
    void* m_zmq = nullptr;
    Type m_type = Type::PAIR_CLIENT;
    bool m_useIdPrefix = false;

    dmq::RecursiveMutex m_mutex;
    std::atomic<int> m_recvTimeoutMs{ 100 };
    std::atomic<bool> m_closing{ false };
    std::atomic<uint32_t> m_sendWaiters{ 0 };

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    static constexpr size_t PREFIX_SIZE = 2;
    static constexpr long POLL_SLICE_MS = 5;
    static constexpr size_t BUFFER_SIZE = 4096;
    char m_buffer[BUFFER_SIZE] = {};
    char m_sendBuffer[BUFFER_SIZE] = {};
};

} // namespace dmq::transport

#endif
