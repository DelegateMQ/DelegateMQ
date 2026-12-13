#ifndef NETX_TCP_TRANSPORT_H
#define NETX_TCP_TRANSPORT_H

/// @file NetXTcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Azure RTOS NetX / NetX Duo (ThreadX) TCP transport for DelegateMQ.
///
/// @details
/// Implements `ITransport` over TCP using the native Azure RTOS NetX / NetX Duo
/// `NX_TCP_SOCKET` API. Designed for embedded targets running ThreadX.
///
/// Wire format is byte-for-byte identical to `LinuxTcpTransport`,
/// `Win32TcpTransport`, `ArmLwipTcpTransport`, and `ZephyrTcpTransport`
/// (`[10-byte DmqHeader][payload]`).
///
/// Prerequisites:
/// - ThreadX (`tx_api.h`) and NetX / NetX Duo (`nx_api.h`)
/// - An initialized `NX_IP` with TCP enabled (`nx_tcp_enable(ip_ptr)`) and an
///   initialized `NX_PACKET_POOL` passed at construction.
///
/// Key properties:
/// - **Packet-stream reassembly**: NetX TCP delivers arbitrary-sized `NX_PACKET`
///   chains that do not align with DelegateMQ frame boundaries. `NetXTcpTransport`
///   drains exact frame headers and payloads across packet boundaries using
///   `nx_packet_data_extract_offset()`, handling both coalesced multi-frame
///   packets and fragmented frames without extra copies or packet leaks.
/// - **Zero heap allocation**: Uses the caller's `NX_PACKET_POOL` and a static
///   receive payload buffer (`DMQ_TCP_BUFFER_SIZE`).
/// - **Automatic SERVER relisten**: In `SERVER` mode, disconnecting a peer
///   automatically unaccepts and relistens on the port so the next client can
///   connect without recreating the transport.
/// - **A new peer replaces a stale one**: the SERVER is 1:1, so while it's
///   connected a second socket listens on the port. A peer that connects then
///   (typically the same device back after a power loss or a dropped link,
///   whose old connection never closed) replaces the current connection,
///   logged and counted (`GetTakeoverCount()`). Without this a peer that
///   vanished without FIN or RST held the only connection until NetX gave up
///   retransmitting: forever on a server that only receives, unless keepalive
///   is on. Costs a second `NX_TCP_SOCKET`.
/// - **Full-duplex & deadlock-free**: Separate `m_recvMutex` and `m_mutex`
///   (lock order `m_recvMutex` -> `m_mutex`).
/// - **Two timeouts**: `SetRecvTimeout()` (`DMQ_TCP_RECV_TIMEOUT_MS`) is how long
///   `Receive()` waits for a frame to start. Once one has, the rest of it may
///   take up to `DMQ_TCP_FRAME_TIMEOUT_MS`. A frame that stalls longer drops the
///   connection, since TCP has no resync point after a partial frame; the log
///   says why.
/// - **Bounded sends**: a packet waits at most `DMQ_TCP_SEND_TIMEOUT_MS` for the
///   TCP send window; `Send()` then fails (NetX sends whole packets, so the
///   stream stays in sync and the connection stays up).
/// - **Keepalive (opt-in)**: `DMQ_TCP_KEEPALIVE_IDLE_S` > 0 requires NetX built
///   with `NX_ENABLE_TCP_KEEPALIVE`, which applies NetX's own timing
///   (`NX_TCP_KEEPALIVE_INITIAL`, `_RETRY`, `_RETRIES`) to every TCP socket.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/TransportError.h"
#include "nx_api.h"

#if (DMQ_TCP_KEEPALIVE_IDLE_S > 0) && !defined(NX_ENABLE_TCP_KEEPALIVE)
    #error "DMQ_TCP_KEEPALIVE_IDLE_S needs NetX built with NX_ENABLE_TCP_KEEPALIVE (timing: NX_TCP_KEEPALIVE_INITIAL/_RETRY/_RETRIES)"
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace dmq::transport {

/// @brief NetX / NetX Duo TCP transport supporting SERVER (1:1 with auto-relisten) and CLIENT modes.
class NetXTcpTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type
    {
        SERVER,
        CLIENT
    };

    static constexpr size_t BUFFER_SIZE = dmq::TCP_BUFFER_SIZE;

    /// Largest receive window NetX accepts: 16 bits without window scaling
#if defined(NX_ENABLE_TCP_WINDOW_SCALING)
    static constexpr ULONG MAX_WINDOW = 0x3FFFFFFFUL;
#else
    static constexpr ULONG MAX_WINDOW = 65535UL;
#endif
    /// 2 * BUFFER_SIZE within MAX_WINDOW (without the cap a DMQ_TCP_BUFFER_SIZE
    /// above 32767 made every Create() fail when window scaling is off)
    static constexpr ULONG DEFAULT_WINDOW = (BUFFER_SIZE * 2u > MAX_WINDOW)
        ? MAX_WINDOW : static_cast<ULONG>(BUFFER_SIZE * 2u);

    /// @brief Construct a NetX TCP transport.
    /// @param ip_ptr     Initialized NetX IP instance (with `nx_tcp_enable` already called).
    /// @param pool_ptr   Initialized NetX packet pool for TX packet allocation.
    /// @param windowSize TCP receive window size in bytes (default `2 * BUFFER_SIZE`,
    ///                   capped at 65535 unless NetX has NX_ENABLE_TCP_WINDOW_SCALING).
    NetXTcpTransport(NX_IP* ip_ptr, NX_PACKET_POOL* pool_ptr, ULONG windowSize = DEFAULT_WINDOW)
        : m_ip(ip_ptr)
        , m_pool(pool_ptr)
        , m_windowSize(windowSize)
        , m_sendTransport(this)
        , m_recvTransport(this)
    {
        // Lock order: m_recvMutex, then m_mutex (never reversed).
        tx_mutex_create(&m_mutex, const_cast<CHAR*>("NetXTcpMutex"), TX_NO_INHERIT);
        tx_mutex_create(&m_recvMutex, const_cast<CHAR*>("NetXTcpRecvMutex"), TX_NO_INHERIT);
        std::memset(m_sockets, 0, sizeof(m_sockets));
        SetRecvTimeout(dmq::TCP_RECV_TIMEOUT);
    }

    ~NetXTcpTransport()
    {
        Close();
        tx_mutex_delete(&m_recvMutex);
        tx_mutex_delete(&m_mutex);
    }

    NetXTcpTransport(const NetXTcpTransport&) = delete;
    NetXTcpTransport& operator=(const NetXTcpTransport&) = delete;

    /// @brief Create a TCP transport in SERVER or CLIENT mode.
    /// @param type     SERVER (listen on port; accepts in Receive()) or CLIENT (connect to addr_str:port).
    /// @param addr_str IPv4 address string (required for CLIENT; ignored for SERVER).
    /// @param port     TCP port number (host byte order).
    /// @return 0 on success, -1 on failure.
    /// @note A SERVER completes a connection only while Receive() is being
    ///       polled: NetX sends the SYN-ACK from nx_tcp_server_socket_accept(),
    ///       which Receive() calls. Start polling before a peer connects, or
    ///       the peer's connect can time out (a NetX CLIENT gives up after
    ///       SetConnectTimeout(), 2 s by default).
    int Create(Type type, const char* addr_str, uint16_t port)
    {
        Close();

        tx_mutex_get(&m_recvMutex, TX_WAIT_FOREVER);
        tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);

        m_closing.store(false, std::memory_order_release);
        m_type = type;
        m_port = port;

        if (m_ip == nullptr || m_pool == nullptr) {
            tx_mutex_put(&m_mutex);
            tx_mutex_put(&m_recvMutex);
            return -1;
        }

        ULONG targetIp = 0;
        if (type == Type::CLIENT) {
            unsigned int a = 0, b = 0, c = 0, d = 0;
            if (addr_str == nullptr ||
                std::sscanf(addr_str, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 ||
                a > 255u || b > 255u || c > 255u || d > 255u) {
                tx_mutex_put(&m_mutex);
                tx_mutex_put(&m_recvMutex);
                return -1;
            }
            targetIp = (static_cast<ULONG>(a) << 24) |
                       (static_cast<ULONG>(b) << 16) |
                       (static_cast<ULONG>(c) << 8)  |
                       static_cast<ULONG>(d);
        }

        if (m_windowSize > MAX_WINDOW) {
            tx_mutex_put(&m_mutex);
            tx_mutex_put(&m_recvMutex);
            DMQ_LOG_ERR("NetXTcpTransport", "window %lu over %lu (needs NX_ENABLE_TCP_WINDOW_SCALING)",
                        static_cast<unsigned long>(m_windowSize), static_cast<unsigned long>(MAX_WINDOW));
            return -1;
        }

        m_active = &m_sockets[0];
        m_spare = &m_sockets[1];
        UINT ret = nx_tcp_socket_create(m_ip, m_active, const_cast<CHAR*>("DelegateMQ_Tcp"),
                                        NX_IP_NORMAL, NX_FRAGMENT_OKAY, 0x80u, m_windowSize,
                                        NX_NULL, NX_NULL);
        if (ret != NX_SUCCESS) {
            tx_mutex_put(&m_mutex);
            tx_mutex_put(&m_recvMutex);
            return -1;
        }
        m_socketCreated = true;

        bool noSpare = false;
        if (type == Type::SERVER) {
            ret = nx_tcp_server_socket_listen(m_ip, port, m_active, 5u, NX_NULL);
            if (ret != NX_SUCCESS) {
                (void)nx_tcp_socket_delete(m_active);
                std::memset(m_active, 0, sizeof(*m_active));
                m_socketCreated = false;
                tx_mutex_put(&m_mutex);
                tx_mutex_put(&m_recvMutex);
                return -1;
            }
            m_listening = true;
            m_relistenFailed = false;
            m_connected = false;
            // The spare listens while m_active is connected (see the file comment)
            m_spareCreated = nx_tcp_socket_create(m_ip, m_spare, const_cast<CHAR*>("DelegateMQ_TcpSpare"),
                                                  NX_IP_NORMAL, NX_FRAGMENT_OKAY, 0x80u, m_windowSize,
                                                  NX_NULL, NX_NULL) == NX_SUCCESS;
            m_spareListening = false;
            m_spareInProgress = false;
            noSpare = !m_spareCreated;
        } else {
            ret = nx_tcp_client_socket_bind(m_active, NX_ANY_PORT, NX_WAIT_FOREVER);
            if (ret != NX_SUCCESS) {
                (void)nx_tcp_socket_delete(m_active);
                std::memset(m_active, 0, sizeof(*m_active));
                m_socketCreated = false;
                tx_mutex_put(&m_mutex);
                tx_mutex_put(&m_recvMutex);
                return -1;
            }

            const ULONG connectTicks = MsToTicks(m_connectTimeoutMs);
            ret = nx_tcp_client_socket_connect(m_active, targetIp, port, connectTicks);
            if (ret != NX_SUCCESS) {
                (void)nx_tcp_client_socket_unbind(m_active);
                (void)nx_tcp_socket_delete(m_active);
                std::memset(m_active, 0, sizeof(*m_active));
                m_socketCreated = false;
                tx_mutex_put(&m_mutex);
                tx_mutex_put(&m_recvMutex);
                return -1;
            }
            m_connected = true;
        }

        tx_mutex_put(&m_mutex);
        tx_mutex_put(&m_recvMutex);
        if (noSpare) {
            DMQ_LOG_WRN("NetXTcpTransport", "no spare socket: a reconnecting peer waits until the old connection fails");
        }
        return 0;
    }

    /// @brief Disconnect, release any buffered RX packet, and delete the NetX TCP socket.
    void Close()
    {
        m_closing.store(true, std::memory_order_release);

        tx_mutex_get(&m_recvMutex, TX_WAIT_FOREVER);
        tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);

        ReleaseRxPacket();

        if (m_socketCreated) {
            const ULONG discTicks = MsToTicks(DISCONNECT_TIMEOUT_MS);
            if (m_connected) {
                (void)nx_tcp_socket_disconnect(m_active, discTicks);
                m_connected = false;
            }
            if (m_type == Type::SERVER) {
                (void)nx_tcp_server_socket_unaccept(m_active);
                if (m_spareCreated) {
                    (void)nx_tcp_socket_disconnect(m_spare, discTicks);
                    (void)nx_tcp_server_socket_unaccept(m_spare);
                }
                if (m_listening) {
                    (void)nx_tcp_server_socket_unlisten(m_ip, m_port);
                    m_listening = false;
                }
                m_relistenFailed = false;
                if (m_spareCreated) {
                    (void)nx_tcp_socket_delete(m_spare);
                    std::memset(m_spare, 0, sizeof(*m_spare));
                    m_spareCreated = false;
                }
                m_spareListening = false;
                m_spareInProgress = false;
            } else {
                (void)nx_tcp_client_socket_unbind(m_active);
            }
            (void)nx_tcp_socket_delete(m_active);
            std::memset(m_active, 0, sizeof(*m_active));
            m_socketCreated = false;
        }

        m_closing.store(false, std::memory_order_release);

        tx_mutex_put(&m_mutex);
        tx_mutex_put(&m_recvMutex);
    }

    /// @brief Set how long Receive() waits for a frame to start (0 = poll once).
    /// @note Once a frame has started, the rest of it may take up to
    ///       `DMQ_TCP_FRAME_TIMEOUT_MS`, whatever this is set to.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto ms = (timeout.count() < 0) ? 0 : timeout.count();
        m_recvTimeoutTicks.store(MsToTicks(static_cast<uint64_t>(ms)), std::memory_order_relaxed);
    }

    /// @brief Set how long a CLIENT's Create() waits to connect (default 2000 ms).
    /// @note Sends wait up to `DMQ_TCP_SEND_TIMEOUT_MS` for the TCP window,
    ///       whatever this is set to.
    void SetConnectTimeout(std::chrono::milliseconds timeout)
    {
        const auto ms = (timeout.count() <= 0) ? 100 : timeout.count();
        m_connectTimeoutMs = static_cast<uint64_t>(ms);
    }

    /// @brief Returns true if a peer TCP connection is currently established.
    bool IsConnected()
    {
        tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);
        const bool connected = m_socketCreated && m_connected;
        tx_mutex_put(&m_mutex);
        return connected;
    }

    /// @brief Returns 1 when connected, 0 otherwise.
    size_t GetClientCount()
    {
        return IsConnected() ? 1u : 0u;
    }

    /// @brief SERVER: connections replaced by a new peer (see the file comment).
    uint32_t GetTakeoverCount() const { return m_takeovers.load(std::memory_order_relaxed); }

    /// @brief Send a framed DelegateMQ message over the NetX TCP socket.
    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);

        if (os.fail() || !m_socketCreated || !m_connected) {
            tx_mutex_put(&m_mutex);
            return -1;
        }

        if (os.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            tx_mutex_put(&m_mutex);
            return -1;
        }

        DmqHeader wireHeader = header;
        wireHeader.SetLength(static_cast<uint16_t>(os.size()));

        UCHAR headerBuf[DmqHeader::HEADER_SIZE];
        wireHeader.Encode(headerBuf);

        const int result = SendFrameLocked(headerBuf, DmqHeader::HEADER_SIZE,
                                           os.size() > 0 ? os.data() : nullptr, os.size());

        tx_mutex_put(&m_mutex);
        return result;
    }

    /// @brief Receive one DelegateMQ frame over TCP.
    /// @return 0 on frame received, RECEIVE_NO_DATA (1) on timeout, -1 on error, -2 on disconnect/framing loss.
    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);

        tx_mutex_get(&m_recvMutex, TX_WAIT_FOREVER);
        const int result = ReceiveLocked(is, header);
        tx_mutex_put(&m_recvMutex);
        return result;
    }

    void SetTransportMonitor(ITransportMonitor* tm) { m_transportMonitor = tm; }
    void SetSendTransport(ITransport* st) { m_sendTransport = st; }
    void SetRecvTransport(ITransport* rt) { m_recvTransport = rt; }

private:
    static constexpr uint64_t POLL_SLICE_MS = 10;
    static constexpr uint64_t DISCONNECT_TIMEOUT_MS = 200;
    static constexpr uint64_t SPARE_HANDSHAKE_MS = 2000;   ///< Spare's handshake must finish in this

    enum class ReadStatus
    {
        OK,
        NO_FRAME,
        DISCONNECTED
    };

    static ULONG MsToTicks(uint64_t ms)
    {
        if (ms == 0) {
            return NX_NO_WAIT;
        }
        ULONG ticks = static_cast<ULONG>((ms * static_cast<uint64_t>(TX_TIMER_TICKS_PER_SECOND)) / 1000u);
        return (ticks == 0) ? 1u : ticks;
    }

    void ReleaseRxPacket()
    {
        if (m_rxPacket != nullptr) {
            (void)nx_packet_release(m_rxPacket);
            m_rxPacket = nullptr;
        }
        m_rxOffset = 0;
        m_rxLength = 0;
    }

    /// @brief Allocate a NetX packet, append header (+ optional payload), and transmit.
    /// Caller must hold m_mutex.
    int SendFrameLocked(const void* headerData, size_t headerLen,
                        const void* payloadData, size_t payloadLen)
    {
        const ULONG sendTicks = MsToTicks(static_cast<uint64_t>(dmq::TCP_SEND_TIMEOUT.count()));

        NX_PACKET* packet_ptr = nullptr;
        UINT ret = nx_packet_allocate(m_pool, &packet_ptr, NX_TCP_PACKET, sendTicks);
        if (ret != NX_SUCCESS || packet_ptr == nullptr) {
            return -1;
        }

        if (nx_packet_data_append(packet_ptr,
                                  const_cast<VOID*>(headerData),
                                  static_cast<ULONG>(headerLen),
                                  m_pool, sendTicks) != NX_SUCCESS) {
            (void)nx_packet_release(packet_ptr);
            return -1;
        }

        // Only append payload when non-empty: NetX rejects 0-byte appends (NX_SIZE_ERROR),
        // which would otherwise fail every zero-payload ACK frame.
        if (payloadLen > 0 && payloadData != nullptr) {
            if (nx_packet_data_append(packet_ptr,
                                      const_cast<VOID*>(payloadData),
                                      static_cast<ULONG>(payloadLen),
                                      m_pool, sendTicks) != NX_SUCCESS) {
                (void)nx_packet_release(packet_ptr);
                return -1;
            }
        }

        ret = nx_tcp_socket_send(m_active, packet_ptr, sendTicks);
        if (ret != NX_SUCCESS) {
            if (packet_ptr != nullptr) {
                (void)nx_packet_release(packet_ptr);
            }
            return -1;
        }

        return 0;
    }

    /// @brief Receive() body; caller holds m_recvMutex.
    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header)
    {
        if (m_closing.load(std::memory_order_acquire) || !m_socketCreated) {
            return -1;
        }

        const ULONG totalWaitTicks = m_recvTimeoutTicks.load(std::memory_order_relaxed);
        const ULONG sliceTicks = MsToTicks(POLL_SLICE_MS);

        // In SERVER mode, accept an incoming client before reading
        if (m_type == Type::SERVER && !m_connected) {
            if (m_relistenFailed) {
                // No socket listens (reported once, by HandleDisconnect()):
                // accept would fail at once and the caller's receive loop would
                // spin. Wait out the timeout as if no peer came, until
                // Close() and Create() set the server up again. Sleep in slices
                // so Close(), which waits for m_recvMutex, isn't held up.
                ULONG remaining = (totalWaitTicks > 0) ? totalWaitTicks : 1;
                while (remaining > 0) {
                    if (m_closing.load(std::memory_order_acquire)) {
                        return -1;
                    }
                    const ULONG step = (remaining > sliceTicks) ? sliceTicks : remaining;
                    tx_thread_sleep(step);
                    remaining -= step;
                }
                return RECEIVE_NO_DATA;
            }
            ULONG remaining = totalWaitTicks;
            for (;;) {
                if (m_closing.load(std::memory_order_acquire)) {
                    return -1;
                }
                const ULONG step = (remaining == 0) ? NX_NO_WAIT
                                                    : ((remaining > sliceTicks) ? sliceTicks : remaining);
                UINT ret = nx_tcp_server_socket_accept(m_active, step);
                if (ret == NX_SUCCESS) {
                    tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);
                    m_connected = true;
                    ArmSpareLocked();
                    tx_mutex_put(&m_mutex);
                    break;
                }
                if (remaining <= step) {
                    return RECEIVE_NO_DATA;
                }
                remaining -= step;
            }
        }

        // SERVER: a peer that connected to the spare replaces this connection
        if (m_type == Type::SERVER && m_connected) {
            CheckSpareTakeover();
        }

        if (!m_connected) {
            // Dropped CLIENT connection: sleep briefly to avoid spinning a polling loop
            const ULONG sleepTicks = (totalWaitTicks > 0) ? totalWaitTicks : sliceTicks;
            ULONG remaining = sleepTicks;
            while (remaining > 0 && !m_closing.load(std::memory_order_acquire)) {
                const ULONG step = (remaining > sliceTicks) ? sliceTicks : remaining;
                tx_thread_sleep(step);
                remaining -= step;
            }
            return -1;
        }

        // Once a frame's first byte arrives, the whole frame shares one
        // DMQ_TCP_FRAME_TIMEOUT_MS budget (header and payload)
        ULONG frameWait = MsToTicks(static_cast<uint64_t>(dmq::TCP_FRAME_TIMEOUT.count()));

        // 1. Read exact 10-byte DmqHeader
        UCHAR headerBuf[DmqHeader::HEADER_SIZE];
        ReadStatus rs = ReadExact(headerBuf, DmqHeader::HEADER_SIZE, true, totalWaitTicks, frameWait);
        if (rs == ReadStatus::NO_FRAME) {
            return RECEIVE_NO_DATA;
        }
        if (rs == ReadStatus::DISCONNECTED) {
            return HandleDisconnect();
        }

        header.Decode(headerBuf);
        if (!header.IsValid()) {
            DMQ_LOG_WRN("NetXTcpTransport", "invalid frame header, dropping connection");
            dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, 0, 0, 0, "NetXTcpTransport");
            return HandleDisconnect();
        }

        // 2. Read exact payload
        const uint16_t payloadSize = header.GetLength();
        if (payloadSize > 0) {
            if (payloadSize > BUFFER_SIZE) {
                DMQ_LOG_WRN("NetXTcpTransport", "frame payload %u exceeds DMQ_TCP_BUFFER_SIZE %u, dropping connection",
                            static_cast<unsigned>(payloadSize), static_cast<unsigned>(BUFFER_SIZE));
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, static_cast<int>(payloadSize), 0, 0, "NetXTcpTransport");
                return HandleDisconnect();
            }
            rs = ReadExact(m_recvBuffer, payloadSize, false, 0, frameWait);
            if (rs != ReadStatus::OK) {
                return HandleDisconnect();
            }
            is.assign(reinterpret_cast<const char*>(m_recvBuffer), payloadSize);
        }

        // 3. ACK step (common/TransportAck.h)
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            uint8_t ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            int rc = -1;    // not connected: no ACK goes out
            tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);
            if (m_socketCreated && m_connected) {
                rc = SendFrameLocked(ackBuf, DmqHeader::HEADER_SIZE, nullptr, 0);
            }
            tx_mutex_put(&m_mutex);
            if (rc != 0)
                ReportAckFailed(header.GetSeqNum(), rc, "NetXTcpTransport");
        }

        return 0;
    }

    /// @brief Read exactly `len` bytes from buffered/incoming NetX packets.
    /// @param dst           Where the bytes go; room for `len` bytes.
    /// @param len           The number of bytes to read.
    /// @param isFrameStart  True for a frame's header: until its first byte
    ///                      arrives, wait up to `startWaitTicks` and return
    ///                      NO_FRAME if nothing comes.
    /// @param startWaitTicks How long (ticks) to wait for a frame's first byte,
    ///                      when `isFrameStart`.
    /// @param frameWait     The frame's remaining stall budget (ticks), shared
    ///                      by the header and payload reads once started.
    ReadStatus ReadExact(UCHAR* dst, size_t len, bool isFrameStart, ULONG startWaitTicks, ULONG& frameWait)
    {
        const ULONG sliceTicks = MsToTicks(POLL_SLICE_MS);
        bool started = !isFrameStart;
        ULONG startWait = startWaitTicks;
        size_t copied = 0;

        while (copied < len) {
            if (m_closing.load(std::memory_order_acquire)) {
                return ReadStatus::DISCONNECTED;
            }

            if (m_rxPacket == nullptr) {
                ULONG& remainingWait = started ? frameWait : startWait;
                const ULONG step = (remainingWait == 0)
                    ? NX_NO_WAIT
                    : ((remainingWait > sliceTicks) ? sliceTicks : remainingWait);

                NX_PACKET* pkt = nullptr;
                UINT ret = nx_tcp_socket_receive(m_active, &pkt, step);
                if (ret == NX_NO_PACKET) {
                    if (remainingWait <= step) {
                        if (!started) {
                            return ReadStatus::NO_FRAME;
                        }
                        DMQ_LOG_WRN("NetXTcpTransport", "frame stalled (%u of %u bytes in %u ms), dropping connection",
                                    static_cast<unsigned>(copied), static_cast<unsigned>(len),
                                    static_cast<unsigned>(dmq::TCP_FRAME_TIMEOUT.count()));
                        dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_FRAME_STALLED, static_cast<int>(copied), 0, 0, "NetXTcpTransport");
                        return ReadStatus::DISCONNECTED;
                    }
                    remainingWait -= step;
                    continue;
                }
                if (ret != NX_SUCCESS || pkt == nullptr) {
                    return ReadStatus::DISCONNECTED;
                }

                ULONG pktLen = 0;
                if (nx_packet_length_get(pkt, &pktLen) != NX_SUCCESS || pktLen == 0) {
                    (void)nx_packet_release(pkt);
                    continue;
                }

                m_rxPacket = pkt;
                m_rxOffset = 0;
                m_rxLength = pktLen;
            }

            const ULONG avail = m_rxLength - m_rxOffset;
            const ULONG need = static_cast<ULONG>(len - copied);
            const ULONG chunk = (need < avail) ? need : avail;

            ULONG extracted = 0;
            UINT ret = nx_packet_data_extract_offset(m_rxPacket, m_rxOffset,
                                                     dst + copied, chunk, &extracted);
            if (ret != NX_SUCCESS || extracted == 0) {
                ReleaseRxPacket();
                return ReadStatus::DISCONNECTED;
            }

            m_rxOffset += extracted;
            copied += static_cast<size_t>(extracted);
            started = true;

            if (m_rxOffset >= m_rxLength) {
                ReleaseRxPacket();
            }
        }

        return ReadStatus::OK;
    }

    /// @brief SERVER, just connected: let the spare listen for a peer that
    /// would replace this connection. Caller holds m_mutex.
    void ArmSpareLocked()
    {
        if (!m_spareCreated || m_spareListening || !m_listening) {
            return;
        }
        const UINT ret = nx_tcp_server_socket_relisten(m_ip, m_port, m_spare);
        m_spareListening = (ret == NX_SUCCESS || ret == NX_CONNECTION_PENDING);
        m_spareInProgress = false;
    }

    /// @brief SERVER, connected: has a peer connected to the spare? The link
    /// is 1:1, so a new peer means the current one is gone (or going), and the
    /// new connection replaces it. Caller holds m_recvMutex.
    void CheckSpareTakeover()
    {
        if (!m_spareListening) {
            return;
        }
        bool established = false;
        if (!m_spareInProgress) {
            // NetX answers a waiting SYN from accept(); NX_IN_PROGRESS = the
            // handshake finishes in the background
            const UINT ret = nx_tcp_server_socket_accept(m_spare, NX_NO_WAIT);
            if (ret == NX_SUCCESS) {
                established = true;
            } else if (ret == NX_IN_PROGRESS) {
                m_spareInProgress = true;
                m_spareProgressStart = tx_time_get();
            }
        } else if (nx_tcp_socket_state_wait(m_spare, NX_TCP_ESTABLISHED, NX_NO_WAIT) == NX_SUCCESS) {
            established = true;
        } else if (static_cast<ULONG>(tx_time_get() - m_spareProgressStart) > MsToTicks(SPARE_HANDSHAKE_MS)) {
            // The handshake never finished: listen afresh
            tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);
            (void)nx_tcp_server_socket_unaccept(m_spare);
            m_spareListening = false;
            ArmSpareLocked();
            tx_mutex_put(&m_mutex);
        }
        if (!established) {
            return;
        }

        ReleaseRxPacket();     // the rest of the old stream is no use
        tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);
        NX_TCP_SOCKET* old = m_active;
        m_active = m_spare;
        m_spare = old;
        m_spareListening = false;
        m_spareInProgress = false;
        (void)nx_tcp_socket_disconnect(old, MsToTicks(DISCONNECT_TIMEOUT_MS));
        (void)nx_tcp_server_socket_unaccept(old);
        ArmSpareLocked();
        tx_mutex_put(&m_mutex);

        // One writer (the receive thread): plain load/store, no atomic RMW
        m_takeovers.store(m_takeovers.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        DMQ_LOG_WRN("NetXTcpTransport", "new peer connected, replacing the previous connection");
        dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_CONN_REPLACED, static_cast<int>(m_takeovers.load(std::memory_order_relaxed)), 0, 0, "NetXTcpTransport");
    }

    /// @brief Tear down a broken peer connection; SERVER automatically relistens.
    int HandleDisconnect()
    {
        ReleaseRxPacket();

        bool report = false;
        bool server = false;
        UINT relistenStatus = NX_SUCCESS;
        tx_mutex_get(&m_mutex, TX_WAIT_FOREVER);
        if (m_socketCreated) {
            report = m_connected && !m_closing.load(std::memory_order_acquire);
            const ULONG discTicks = MsToTicks(DISCONNECT_TIMEOUT_MS);
            (void)nx_tcp_socket_disconnect(m_active, discTicks);
            m_connected = false;

            if (m_type == Type::SERVER) {
                server = true;
                (void)nx_tcp_server_socket_unaccept(m_active);
                if (m_spareListening) {
                    // The spare already listens (and may hold a new peer):
                    // it becomes the socket Receive() accepts on
                    NX_TCP_SOCKET* old = m_active;
                    m_active = m_spare;
                    m_spare = old;
                    m_spareListening = false;
                    m_spareInProgress = false;
                } else if (m_listening) {
                    // NX_CONNECTION_PENDING: a peer is already waiting, fine
                    relistenStatus = nx_tcp_server_socket_relisten(m_ip, m_port, m_active);
                    if (relistenStatus == NX_CONNECTION_PENDING)
                        relistenStatus = NX_SUCCESS;
                    // The port stays registered (m_listening, so Close() still
                    // unlistens it), but no socket is attached to accept on
                    m_relistenFailed = (relistenStatus != NX_SUCCESS);
                }
            }
        }
        tx_mutex_put(&m_mutex);

        // Logged with m_mutex released (a log sink may lock or dispatch)
        if (report) {
            DMQ_LOG_WRN("NetXTcpTransport", "peer disconnected%s",
                        (server && relistenStatus == NX_SUCCESS) ? ", listening again" : "");
        }
        if (relistenStatus != NX_SUCCESS) {
            // The server accepts no new peer until Create() runs again
            DMQ_LOG_ERR("NetXTcpTransport", "relisten failed (status 0x%x): not accepting connections until Create()",
                        static_cast<unsigned>(relistenStatus));
            dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_ACCEPT_FAILED,
                             static_cast<int>(relistenStatus), 0, 0, "NetXTcpTransport");
        }
        if (relistenStatus != NX_SUCCESS)
            return -1;
        return server ? RECEIVE_NO_DATA : -2;
    }

    NX_IP* m_ip = nullptr;
    NX_PACKET_POOL* m_pool = nullptr;
    ULONG m_windowSize = DEFAULT_WINDOW;
    NX_TCP_SOCKET m_sockets[2]{};
    NX_TCP_SOCKET* m_active = &m_sockets[0];   ///< The connection, or the listener awaiting one
    NX_TCP_SOCKET* m_spare = &m_sockets[1];    ///< SERVER: listens while m_active is connected
    bool m_spareCreated = false;
    bool m_spareListening = false;
    bool m_spareInProgress = false;            ///< Spare accept() returned NX_IN_PROGRESS
    ULONG m_spareProgressStart = 0;
    std::atomic<uint32_t> m_takeovers{ 0 };

    TX_MUTEX m_mutex{};
    TX_MUTEX m_recvMutex{};

    NX_PACKET* m_rxPacket = nullptr;
    ULONG m_rxOffset = 0;
    ULONG m_rxLength = 0;

    UCHAR m_recvBuffer[BUFFER_SIZE] = { 0 };

    UINT m_port = 0;
    Type m_type = Type::SERVER;
    bool m_socketCreated = false;
    bool m_listening = false;
    bool m_relistenFailed = false;   ///< Relisten after a disconnect failed: no socket to accept on
    bool m_connected = false;

    std::atomic<ULONG> m_recvTimeoutTicks{ 1 };
    std::atomic<bool> m_closing{ false };
    uint64_t m_connectTimeoutMs = 2000;

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;
};

using TcpTransport = NetXTcpTransport;

} // namespace dmq::transport

#endif // NETX_TCP_TRANSPORT_H
