#ifndef DMQ_CAN_LOOPBACK_DEMUX_H
#define DMQ_CAN_LOOPBACK_DEMUX_H

/// @file CanLoopbackDemux.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Splits one self-looping physical `ICanBus` (e.g. STM32 FDCAN
/// `FDCAN_MODE_INTERNAL_LOOPBACK`, STM32 bxCAN `CAN_MODE_LOOPBACK`, or
/// ESP32-S3 TWAI `TWAI_MODE_NO_ACK` + `selfReception = true`) into two
/// `ICanBus` endpoints (`EndpointA()` and `EndpointB()`) routed by CAN ID.
///
/// @details
/// Enables full multi-frame ISO-TP (`FF`/`FC`/`CF`) and `LinkNode` loopback
/// self-tests on a single board with zero external wiring or transceivers:
/// every frame still traverses the real CAN peripheral, bit-timing engine,
/// hardware RX FIFO, and ISR.
///
/// Each endpoint's `TakeFault()` hands out the frames dropped from its own ring
/// and, when no other endpoint is reading the controller, the physical bus's
/// own losses.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/SpscRing.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportError.h"
#include "CanFrame.h"

#if defined(DMQ_HAS_SEMAPHORE)
#include "delegate-mq/delegate/Semaphore.h"
#endif

#include <chrono>
#include <cstdint>

namespace dmq::transport {

/// @brief Two-endpoint ID demux over one self-looping physical `ICanBus`.
/// @tparam RingSlots Power-of-2 RX buffer depth per virtual endpoint
///         (DMQ_CAN_RX_SLOTS). A full ring drops the frame, counted
///         (GetRxDroppedCount()) and handed out by that endpoint's TakeFault().
template <size_t RingSlots = dmq::CAN_RX_SLOTS>
class CanLoopbackDemux
{
    static_assert(RingSlots >= 2u && (RingSlots & (RingSlots - 1u)) == 0u,
        "CanLoopbackDemux RingSlots must be a power of 2, at least 2");

public:
    CanLoopbackDemux(ICanBus& physicalBus, uint32_t rxIdA, uint32_t rxIdB, bool isExtended = false)
        : m_phy(physicalBus)
        , m_rxIdA(rxIdA)
        , m_rxIdB(rxIdB)
        , m_isExtended(isExtended)
        , m_epA(*this, 0)
        , m_epB(*this, 1)
    {
    }

    CanLoopbackDemux(const CanLoopbackDemux&) = delete;
    CanLoopbackDemux& operator=(const CanLoopbackDemux&) = delete;

    ICanBus& EndpointA() { return m_epA; }
    ICanBus& EndpointB() { return m_epB; }

    /// @brief Frames dropped because an endpoint's RX ring (RingSlots) was full.
    uint32_t GetRxDroppedCount() const { return m_ringA.GetDroppedCount() + m_ringB.GetDroppedCount(); }

private:
    class Endpoint : public ICanBus
    {
    public:
        Endpoint(CanLoopbackDemux& owner, int idx) : m_owner(owner), m_idx(idx) {}

        int SendFrame(const CanFrame& frame) override
        {
            const dmq::LockGuard<dmq::Mutex> lock(m_owner.m_txMutex);
            return m_owner.m_phy.SendFrame(frame);
        }

        int RecvFrame(CanFrame& frame, uint32_t timeoutMs) override
        {
            return m_owner.RecvFor(m_idx, frame, timeoutMs);
        }

        uint8_t MaxFrameLen() const override
        {
            return m_owner.m_phy.MaxFrameLen();
        }

        /// Frames dropped from this endpoint's ring (`TRANSPORT_ERR_RX_DROPPED`),
        /// then the physical bus's own losses. Called by this endpoint's reader.
        bool TakeFault(CanBusFault& fault) override
        {
            const uint32_t drops = (m_idx == 0) ? m_owner.m_ringA.GetDroppedCount()
                                                : m_owner.m_ringB.GetDroppedCount();
            if (drops != m_dropsTaken) {   // wrap-safe
                fault.code = TRANSPORT_ERR_RX_DROPPED;
                fault.count = drops - m_dropsTaken;
                fault.name = "CanLoopbackDemux";
                m_dropsTaken = drops;
                return true;
            }
            return m_owner.TakePhyFault(fault);
        }

    private:
        CanLoopbackDemux& m_owner;
        int m_idx;
        uint32_t m_dropsTaken = 0;   ///< This endpoint's reader only
    };

    /// The physical bus's losses, taken by whichever endpoint asks while no
    /// endpoint is reading the controller (its one consumer). Never waits.
    bool TakePhyFault(CanBusFault& fault)
    {
        if (!m_rxMutex.try_lock()) {
            return false;   // the reader takes them on its next call
        }
        const RxUnlock rxUnlock{ m_rxMutex };
        return m_phy.TakeFault(fault);
    }

    bool PopFor(int idx, CanFrame& out)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_ringMutex);
        auto& ring = (idx == 0) ? m_ringA : m_ringB;
        const CanFrame* slot = ring.TryPeekPop();
        if (slot == nullptr) {
            return false;
        }
        out = *slot;
        ring.CommitPop();
        return true;
    }

    bool HasDataFor(int idx)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_ringMutex);
        const auto& ring = (idx == 0) ? m_ringA : m_ringB;
        return ring.TryPeekPop() != nullptr;
    }

    void SignalEndpoint(int idx)
    {
#if defined(DMQ_HAS_SEMAPHORE)
        if (idx == 0) {
            (void)m_semA.Signal();
        } else if (idx == 1) {
            (void)m_semB.Signal();
        }
#else
        (void)idx;
#endif
    }

    /// @return 0 if routed to ringA, 1 if routed to ringB, -1 if ignored.
    int RouteFrame(const CanFrame& f)
    {
        if (f.isExtended != m_isExtended) {
            return -1;
        }
        int dst = -1;
        {
            // A full ring drops the frame and counts it: the endpoint fell
            // RingSlots frames behind. Its TakeFault() hands the count out; no
            // report or log here, under the reader's locks.
            const dmq::LockGuard<dmq::Mutex> lock(m_ringMutex);
            if (f.id == m_rxIdA) {
                (void)m_ringA.Push(f);
                dst = 0;
            } else if (f.id == m_rxIdB) {
                (void)m_ringB.Push(f);
                dst = 1;
            }
        }
        if (dst >= 0) {
            SignalEndpoint(dst);
        }
        return dst;
    }

    int RecvFor(int idx, CanFrame& out, uint32_t timeoutMs)
    {
        if (PopFor(idx, out)) {
            return 0;
        }

        const auto deadline = (timeoutMs > 0u)
            ? (dmq::Clock::now() + std::chrono::milliseconds(timeoutMs))
            : dmq::TimePoint{};

        for (;;) {
            CanFrame raw{};
            int rc = ITransport::RECEIVE_NO_DATA;
            bool routedToOther = false;
            {
                // One endpoint at a time reads the controller, for both. If the
                // other one holds the lock, it routes our frames into our ring
                // and signals us: wait for that, not for the lock. Waiting for
                // the lock starves us when the reader blocks in RecvFrame() with
                // it held and loops straight back to it (equal priorities, no
                // yield between unlock and lock): found with both LinkNodes in
                // RecvMode::INTERNAL_BLOCKING on an H755.
                if (!m_rxMutex.try_lock()) {
                    if (timeoutMs == 0u || dmq::Clock::now() >= deadline) {
                        return PopFor(idx, out) ? 0 : ITransport::RECEIVE_NO_DATA;
                    }
                    WaitForRoute(idx);
                    if (PopFor(idx, out)) {
                        return 0;
                    }
                    continue;
                }
                const RxUnlock rxUnlock{ m_rxMutex };
                // Re-check ring after acquiring m_rxMutex in case peer just pumped our frame
                if (PopFor(idx, out)) {
                    return 0;
                }
                // Drain any immediately available frames without blocking first
                int drc = 0;
                while ((drc = m_phy.RecvFrame(raw, 0u)) == 0) {
                    const int dst = RouteFrame(raw);
                    if (dst == idx && PopFor(idx, out)) {
                        return 0;
                    }
                    if (dst == (1 - idx)) {
                        routedToOther = true;
                    }
                }
                if (drc < 0) {
                    return drc;   // a bus error, not "no data"
                }

                // If the other endpoint has unread frames queued, release m_rxMutex
                // right away instead of blocking inside m_phy.RecvFrame() so the
                // peer can consume its frames and send the next FC/CF promptly.
                if (HasDataFor(1 - idx)) {
                    routedToOther = true;
                }

                if (!routedToOther) {
                    uint32_t slice = 0u;
                    if (timeoutMs > 0u) {
                        const auto now = dmq::Clock::now();
                        if (now >= deadline) {
                            return ITransport::RECEIVE_NO_DATA;
                        }
                        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                        slice = (rem <= 0) ? 1u : ((rem < 2) ? static_cast<uint32_t>(rem) : 2u);
                    } else {
                        return ITransport::RECEIVE_NO_DATA;
                    }
                    rc = m_phy.RecvFrame(raw, slice);
                    if (rc == 0) {
                        const int dst = RouteFrame(raw);
                        if (dst == (1 - idx)) {
                            routedToOther = true;
                        }
                    }
                }
            }

            if (PopFor(idx, out)) {
                return 0;
            }
            if (rc < 0) {
                return rc;
            }
            if (routedToOther) {
                if (timeoutMs == 0u || dmq::Clock::now() >= deadline) {
                    return ITransport::RECEIVE_NO_DATA;
                }
                // Block briefly on our own semaphore (NOT just yield()) so a higher-priority
                // task on a preemptive RTOS (e.g. FreeRTOS) actually lets a lower-priority
                // peer task run, while waking immediately if the peer routes a reply back.
                WaitForRoute(idx);
                if (PopFor(idx, out)) {
                    return 0;
                }
                if (dmq::Clock::now() >= deadline) {
                    return ITransport::RECEIVE_NO_DATA;
                }
                continue;
            }
            if (timeoutMs == 0u || dmq::Clock::now() >= deadline) {
                return ITransport::RECEIVE_NO_DATA;
            }
        }
    }

    /// Unlocks m_rxMutex when RecvFor() leaves the block it took it in
    struct RxUnlock {
        dmq::Mutex& m;
        ~RxUnlock() { m.unlock(); }
    };

    /// Wait up to 1 ms for the other endpoint to route a frame to `idx`
    void WaitForRoute(int idx)
    {
#if defined(DMQ_HAS_SEMAPHORE)
        auto& mySem = (idx == 0) ? m_semA : m_semB;
        (void)mySem.Wait(std::chrono::milliseconds(1));
#else
        (void)idx;
        dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
#endif
    }

    ICanBus& m_phy;
    uint32_t m_rxIdA;
    uint32_t m_rxIdB;
    bool     m_isExtended;
    Endpoint m_epA;
    Endpoint m_epB;

    dmq::Mutex m_txMutex;
    dmq::Mutex m_rxMutex;
    dmq::Mutex m_ringMutex;
    dmq::util::SpscRing<CanFrame, RingSlots> m_ringA;
    dmq::util::SpscRing<CanFrame, RingSlots> m_ringB;
#if defined(DMQ_HAS_SEMAPHORE)
    dmq::Semaphore m_semA;
    dmq::Semaphore m_semB;
#endif
};

} // namespace dmq::transport

#endif // DMQ_CAN_LOOPBACK_DEMUX_H
