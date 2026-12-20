#ifndef DMQ_OPENAMP_RPMSG_TRANSPORT_H
#define DMQ_OPENAMP_RPMSG_TRANSPORT_H

/// @file OpenAmpRpmsgTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief MCU-side OpenAMP / RPMsg ITransport for asymmetric Linux (Cortex-A)
/// <-> MCU (Cortex-M) SoCs (STM32MP1/MP2, NXP i.MX 8M/93, TI AM62x, Zynq,
/// Zephyr CONFIG_OPENAMP).
///
/// @details
/// **Status:** Unit-tested via mock `rpmsg_endpoint` loopback; compile-only
/// against real OpenAMP headers (not yet validated on Linux+MCU hardware).
///
/// **Framing.** RPMsg is message-oriented (discrete datagrams over VirtIO
/// vrings), so each DelegateMQ message (`DmqHeader` + serialized payload) maps
/// 1:1 onto a single RPMsg packet with no extra stream framing or CRC. With
/// default 512-byte RPMsg buffers, the usable payload is
/// `512 - 16 (RPMsg header) - 10 (DmqHeader) = 486` bytes
/// (`DMQ_RPMSG_MAX_PAYLOAD`). Size `DMQ_MAX_MESSAGE_SIZE <= DMQ_RPMSG_MAX_PAYLOAD`
/// if you want oversized remote calls caught before `Send()` as
/// `ERR_MESSAGE_TOO_LARGE`.
///
/// **Receive buffering & footprint.** `EndpointCallback()` / `OnEndpointRx()`
/// writes each incoming datagram directly into a fixed-size `dmq::util::SpscRing`
/// slot (`TryAcquirePush()` / `CommitPush()` — no stack copy on the ISR/callback
/// stack, no heap, no RMW atomics) and wakes `Receive()` via `dmq::Semaphore`
/// (on RTOS ports) or a monotonic wake counter (on bare metal). Static RAM per
/// instance is approximately `SlotCount * (MaxPayload + 12) + 2 * MaxPayload`
/// (~9 KB with defaults `16 x 486 B`; lower `DMQ_RPMSG_RX_SLOTS` /
/// `DMQ_RPMSG_MAX_PAYLOAD` on tight MCUs). If the ring overflows, the drop is
/// counted (`GetRecvOverflowCount()`) and reported from `Receive()` via
/// `dmq::ReportError(ErrorSource::TRANSPORT, RPMSG_ERR_RX_OVERFLOW, ...)` and
/// `SetRecvErrorHandler()`.
///
/// **Reliability.** RPMsg over VirtIO vrings does not drop frames in transit
/// (the only send failure is TX buffer exhaustion, which `Send()` reports
/// immediately as `RPMSG_ERR_SEND_FAILED`). Prefer `Reliability::UNRELIABLE`
/// without `RetryMonitor`. A received message is ACKed back over this
/// transport by default, as on every transport, so a peer that sends
/// `RELIABLE` gets its ACKs; `SetSendTransport(nullptr)` sends none (then
/// the peer must not use `RELIABLE`).
///
/// **Setup order:** call `transport.Create(&ept)` **before** `rpmsg_create_ept()`
/// so the internal RX semaphore is initialized before OpenAMP can invoke
/// `EndpointCallback`.
///
/// @code
/// // MCU side (OpenAMP):
/// dmq::transport::OpenAmpRpmsgTransport<> transport;
/// struct rpmsg_endpoint ept{};
/// ept.priv = &transport;
/// transport.Create(&ept);    // before rpmsg_create_ept(): semaphore ready before any RX callback
/// rpmsg_create_ept(&ept, rdev, "dmq-rpmsg", RPMSG_ADDR_ANY, RPMSG_ADDR_ANY,
///                  &dmq::transport::OpenAmpRpmsgTransport<>::EndpointCallback, nullptr);
/// @endcode
///
/// @note Header-only and opt-in (not included by DelegateMQ.h). Follows all
/// embedded library rules: no heap, no iostreams, no RMW atomics.

#if defined(DMQ_OPENAMP_MOCK)
    // Unit-test mode: caller provides struct rpmsg_endpoint + rpmsg_trysend()/rpmsg_send()
#elif defined(DMQ_OPENAMP_HEADER)
    #include DMQ_OPENAMP_HEADER
#elif __has_include(<openamp/rpmsg.h>)
    #include <openamp/rpmsg.h>
#elif __has_include("openamp/rpmsg.h")
    #include "openamp/rpmsg.h"
#else
    #error "OpenAmpRpmsgTransport: <openamp/rpmsg.h> not found; add OpenAMP include path or define DMQ_OPENAMP_HEADER"
#endif

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/extras/util/SpscRing.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/RpmsgError.h"
#include "delegate-mq/port/transport/common/TransportAck.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#if defined(DMQ_HAS_SEMAPHORE)
    #include <optional>
#endif

namespace dmq::transport {

/// @brief MCU-side ITransport over an OpenAMP `rpmsg_endpoint`.
/// @tparam SlotCount  RX SpscRing depth (power of 2, >= 2).
/// @tparam MaxPayload Max serialized payload bytes per message (default 486).
template <size_t SlotCount = dmq::RPMSG_RX_SLOTS, size_t MaxPayload = dmq::RPMSG_MAX_PAYLOAD>
class OpenAmpRpmsgTransport : public ITransport
{
    static_assert(MaxPayload > 0 && MaxPayload <= 65535,
        "OpenAmpRpmsgTransport: MaxPayload must be 1 to 65535 (header length is 16 bits)");
    static_assert(SlotCount >= 2 && (SlotCount & (SlotCount - 1)) == 0,
        "OpenAmpRpmsgTransport: SlotCount must be a power of 2, at least 2");

public:
    static constexpr size_t MAX_FRAME_SIZE = DmqHeader::HEADER_SIZE + MaxPayload;

    OpenAmpRpmsgTransport() = default;
    ~OpenAmpRpmsgTransport() override { Close(); }

    OpenAmpRpmsgTransport(const OpenAmpRpmsgTransport&) = delete;
    OpenAmpRpmsgTransport& operator=(const OpenAmpRpmsgTransport&) = delete;

    /// @brief Attach an initialized OpenAMP endpoint. The caller owns the
    /// endpoint lifetime (`rpmsg_create_ept` / `rpmsg_destroy_ept`).
    /// @return 0 on success, RPMSG_ERR_CLOSED if `ept` is nullptr.
    int Create(struct rpmsg_endpoint* ept)
    {
        if (!ept)
            return RPMSG_ERR_CLOSED;

        const dmq::LockGuard<dmq::Mutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::Mutex> sendLock(m_sendMutex);
        // Drain any stale frames from a prior session before attaching the new endpoint
        while (m_rxRing.TryPeekPop() != nullptr) {
            m_rxRing.CommitPop();
        }
        m_lastReportedDropped = m_rxRing.GetDroppedCount();
#if defined(DMQ_HAS_SEMAPHORE)
        if (!m_rxSem.has_value())
            m_rxSem.emplace();
#else
        m_seenRxCount = m_rxWakeCount.load(std::memory_order_acquire);
#endif
        m_ept = ept;
        return 0;
    }

    /// @brief Detach from the OpenAMP endpoint. Safe to call more than once.
    /// Does not call `rpmsg_destroy_ept()`.
    /// @note Waits for a Receive() in progress on another thread, which can be
    /// waiting for data for up to the receive timeout.
    void Close()
    {
        const dmq::LockGuard<dmq::Mutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::Mutex> sendLock(m_sendMutex);
        m_ept = nullptr;
    }

    /// @brief True if an endpoint is attached.
    bool IsOpen() const
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_sendMutex);
        return m_ept != nullptr;
    }

    /// @brief Maximum time Receive() waits for an incoming packet when the RX
    /// ring is empty. 0 = non-blocking poll. Default DMQ_RPMSG_RECV_TIMEOUT_MS.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto ms = timeout.count();
        const uint32_t clamped = ms <= 0 ? 0u : (ms >= 0xFFFFFFFELL ? 0xFFFFFFFEu : static_cast<uint32_t>(ms));
        m_recvTimeoutMs.store(clamped, std::memory_order_relaxed);
    }

    /// @brief Select non-blocking `rpmsg_trysend()` (false, default) or
    /// blocking `rpmsg_send()` (true) inside `Send()`.
    void SetBlockingSend(bool blocking) noexcept
    {
        m_blockingSend.store(blocking, std::memory_order_relaxed);
    }

    /// @brief Optional TransportMonitor for ACK tracking.
    void SetTransportMonitor(ITransportMonitor* tm)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_recvMutex);
        m_transportMonitor = tm;
    }

    /// @brief Where ACKs for received messages are sent: this transport by
    /// default; nullptr sends none (the peer then mustn't send `RELIABLE`:
    /// its messages would time out).
    void SetSendTransport(ITransport* st)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_recvMutex);
        m_sendTransport = st;
    }

    /// @brief Called on the receiving thread (outside send/receive locks, under
    /// its own handler lock) when Receive() drops a malformed packet or detects
    /// an RX ring overflow. Must not call SetRecvErrorHandler() from inside the
    /// callback.
    void SetRecvErrorHandler(dmq::UnicastDelegate<void(RpmsgError)> handler)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_handlerMutex);
        m_recvErrorHandler = std::move(handler);
    }

    uint32_t GetSendErrorCount() const noexcept { return m_sendErrors.load(std::memory_order_relaxed); }
    uint32_t GetSendTooLargeCount() const noexcept { return m_sendTooLarge.load(std::memory_order_relaxed); }
    uint32_t GetRecvErrorCount() const noexcept { return m_recvErrors.load(std::memory_order_relaxed); }
    uint32_t GetRecvOverflowCount() const noexcept { return m_rxRing.GetDroppedCount(); }

    /// @brief OpenAMP `rpmsg_ept_cb` trampoline. Set `ept.priv = &transport`,
    /// call `transport.Create(&ept)`, then pass
    /// `&OpenAmpRpmsgTransport<...>::EndpointCallback` to `rpmsg_create_ept()`.
    static int EndpointCallback(struct rpmsg_endpoint* /*ept*/, void* data,
                                size_t len, uint32_t /*src*/, void* priv)
    {
        if (priv)
            static_cast<OpenAmpRpmsgTransport*>(priv)->OnEndpointRx(data, len);
        return 0; // RPMSG_SUCCESS
    }

    /// @brief Feed one received RPMsg datagram directly into the SpscRing
    /// (single producer: called from OpenAMP's RX callback). Zero stack slot
    /// allocation; safe from task or ISR context; never blocks or allocates.
    void OnEndpointRx(const void* data, size_t len)
    {
        RxSlot* slot = m_rxRing.TryAcquirePush();
        if (slot != nullptr) {
            if (data != nullptr && len >= DmqHeader::HEADER_SIZE && len <= MAX_FRAME_SIZE) {
                slot->len = static_cast<uint16_t>(len);
                std::memcpy(slot->data, data, len);
            } else {
                // Sentinel len == 0: Receive() surfaces RPMSG_ERR_BAD_PACKET
                // safely in task context without invoking user handlers here.
                slot->len = 0u;
            }
            m_rxRing.CommitPush();
        }
        WakeReceiver();
    }

    /// @brief Encode `DmqHeader` + payload and send as one RPMsg packet.
    /// @return 0 on success, or RPMSG_ERR_BUFFER, RPMSG_ERR_CLOSED,
    /// RPMSG_ERR_TOO_LARGE, or RPMSG_ERR_SEND_FAILED.
    int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        if (os.fail())
            return RPMSG_ERR_BUFFER;

        const dmq::LockGuard<dmq::Mutex> lock(m_sendMutex);
        if (!m_ept)
            return RPMSG_ERR_CLOSED;

        const size_t len = os.size();
        if (len > MaxPayload) {
            m_sendTooLarge.store(m_sendTooLarge.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
            return RPMSG_ERR_TOO_LARGE;
        }

        DmqHeader wire = header;
        wire.SetLength(static_cast<uint16_t>(len));
        wire.Encode(reinterpret_cast<char*>(m_txBuf));
        if (len > 0u)
            std::memcpy(m_txBuf + DmqHeader::HEADER_SIZE, os.data(), len);

        const int totalLen = static_cast<int>(DmqHeader::HEADER_SIZE + len);
        const int rc = m_blockingSend.load(std::memory_order_relaxed)
            ? rpmsg_send(m_ept, m_txBuf, totalLen)
            : rpmsg_trysend(m_ept, m_txBuf, totalLen);

        // OpenAMP returns the bytes sent: anything else (an error, or a short
        // send) failed
        if (rc != totalLen) {
            m_sendErrors.store(m_sendErrors.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
            return RPMSG_ERR_SEND_FAILED;
        }
        return 0;
    }

    /// @brief Pop the next received packet (waiting up to SetRecvTimeout() if
    /// the RX ring is empty).
    /// @return 0 with a message, RECEIVE_NO_DATA on timeout/empty,
    /// RPMSG_ERR_CLOSED, or RPMSG_ERR_BAD_PACKET.
    int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);
        uint16_t payloadLen = 0u;
        ITransportMonitor* monitor = nullptr;
        ITransport* ackTransport = nullptr;
        uint32_t overflowDelta = 0u;
        bool hasPacket = false;
        bool badPacket = false;

        {
            const dmq::LockGuard<dmq::Mutex> recvLock(m_recvMutex);
            if (!m_ept)
                return RPMSG_ERR_CLOSED;

            overflowDelta = TakeOverflowDelta();

            const RxSlot* slot = m_rxRing.TryPeekPop();
            if (slot == nullptr && overflowDelta == 0u) {
#if !defined(DMQ_HAS_SEMAPHORE)
                // Sync before waiting so wakes from already-drained packets do
                // not trigger an immediate spurious return.
                m_seenRxCount = m_rxWakeCount.load(std::memory_order_acquire);
                slot = m_rxRing.TryPeekPop();
                if (slot == nullptr)
#endif
                {
                    WaitForRx();
                    overflowDelta += TakeOverflowDelta();
                    slot = m_rxRing.TryPeekPop();
                }
            }

            if (slot != nullptr) {
                hasPacket = true;
                if (slot->len < DmqHeader::HEADER_SIZE) {
                    badPacket = true;
                } else {
                    header.Decode(reinterpret_cast<const char*>(slot->data));
                    payloadLen = header.GetLength();
                    const bool valid = header.IsValid() &&
                        payloadLen == static_cast<size_t>(slot->len) - DmqHeader::HEADER_SIZE;
                    if (!valid) {
                        badPacket = true;
                    } else if (payloadLen > 0u) {
                        std::memcpy(m_rxBuf, slot->data + DmqHeader::HEADER_SIZE, payloadLen);
                    }
                }
                m_rxRing.CommitPop();

                if (badPacket) {
                    m_recvErrors.store(m_recvErrors.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                } else {
                    monitor = m_transportMonitor;
                    ackTransport = m_sendTransport;
                }
            }
        }

        if (overflowDelta > 0u)
            ReportRecvError(RPMSG_ERR_RX_OVERFLOW, static_cast<int>(overflowDelta));

        if (!hasPacket)
            return RECEIVE_NO_DATA;

        if (badPacket) {
            ReportRecvError(RPMSG_ERR_BAD_PACKET, 0);
            return RPMSG_ERR_BAD_PACKET;
        }

        if (payloadLen > 0u)
            is.assign(reinterpret_cast<const char*>(m_rxBuf), payloadLen);

        AckReceived(header, monitor, ackTransport, "OpenAmpRpmsgTransport");
        return 0;
    }

private:
    struct RxSlot
    {
        uint16_t len;
        uint8_t  data[MAX_FRAME_SIZE];
    };

    // Must be called under m_recvMutex
    uint32_t TakeOverflowDelta()
    {
        const uint32_t droppedNow = m_rxRing.GetDroppedCount();
        const uint32_t delta = droppedNow - m_lastReportedDropped;
        m_lastReportedDropped = droppedNow;
        return delta;
    }

    void ReportRecvError(RpmsgError err, int aux)
    {
        // Global error hook runs outside all locks
        dmq::ReportError(dmq::ErrorSource::TRANSPORT, static_cast<int>(err), aux, 0, 0, "OpenAmpRpmsgTransport");
        // Dedicated handler mutex (matching FramedStreamTransport): no copy/heap
        const dmq::LockGuard<dmq::Mutex> lock(m_handlerMutex);
        if (m_recvErrorHandler)
            m_recvErrorHandler(err);
    }

    void WakeReceiver()
    {
        m_rxWakeCount.store(m_rxWakeCount.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
#if defined(DMQ_HAS_SEMAPHORE)
        if (m_rxSem.has_value())
            (void)m_rxSem->Signal();
#endif
    }

    void WaitForRx()
    {
        const uint32_t timeoutMs = m_recvTimeoutMs.load(std::memory_order_relaxed);
        if (timeoutMs == 0u)
            return;
#if defined(DMQ_HAS_SEMAPHORE)
        if (!m_rxSem.has_value())
            return;
        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(timeoutMs);
        auto remaining = std::chrono::milliseconds(timeoutMs);
        for (;;) {
            if (!m_rxSem->Wait(remaining))
                return;
            if (m_rxRing.Size() > 0u)
                return;
            const auto now = dmq::Clock::now();
            if (now >= deadline)
                return;
            remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
        }
#else
        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(timeoutMs);
        while (dmq::Clock::now() < deadline) {
            const uint32_t cur = m_rxWakeCount.load(std::memory_order_acquire);
            if (cur != m_seenRxCount) {
                m_seenRxCount = cur;
                return;
            }
        }
#endif
    }

    struct rpmsg_endpoint* m_ept = nullptr;
    ITransport* m_sendTransport = this;           // ACKs go back over this transport
    ITransportMonitor* m_transportMonitor = nullptr;
    dmq::UnicastDelegate<void(RpmsgError)> m_recvErrorHandler;

    dmq::util::SpscRing<RxSlot, SlotCount> m_rxRing;
    std::atomic<uint32_t> m_rxWakeCount{ 0u };
#if defined(DMQ_HAS_SEMAPHORE)
    std::optional<dmq::Semaphore> m_rxSem;
#else
    uint32_t m_seenRxCount = 0u;
#endif
    uint32_t m_lastReportedDropped = 0u;

    std::atomic<uint32_t> m_recvTimeoutMs{ static_cast<uint32_t>(dmq::RPMSG_RECV_TIMEOUT.count()) };
    std::atomic<bool>     m_blockingSend{ false };
    std::atomic<uint32_t> m_sendErrors{ 0u };
    std::atomic<uint32_t> m_sendTooLarge{ 0u };
    std::atomic<uint32_t> m_recvErrors{ 0u };

    // Lock order: m_recvMutex, then m_sendMutex (Receive() may send ACKs)
    mutable dmq::Mutex m_sendMutex;
    dmq::Mutex m_recvMutex;
    dmq::Mutex m_handlerMutex;                    // SetRecvErrorHandler() / ReportRecvError()

    uint8_t m_txBuf[MAX_FRAME_SIZE]{};
    uint8_t m_rxBuf[MaxPayload]{};
};

} // namespace dmq::transport

#endif // DMQ_OPENAMP_RPMSG_TRANSPORT_H
