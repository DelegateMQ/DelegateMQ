#ifndef H755_STRESS_BACKPRESSURE_SHM_TRANSPORT_H
#define H755_STRESS_BACKPRESSURE_SHM_TRANSPORT_H

/// @file BackpressureShmTransport.h
/// @brief ITransport adapter over h755::ShmTransport that self-regulates when
///        the SRAM4 ring is full instead of dropping packets.
///
/// When ShmRingTransport::Send() returns SHM_ERR_RING_FULL, Send() yields to
/// let the peer core drain slots, counts the backpressure event, and retries
/// until space opens (or a safety timeout expires).

#include "Shared.h"
#include "FreeRTOS.h"
#include "task.h"
#include <atomic>
#include <cstdint>

namespace h755 {

class BackpressureShmTransport : public dmq::transport::ITransport
{
public:
    int Create(ShmTransport::ControlBlock& block, ShmTransport::Side side,
               dmq::transport::IShmSignal* signal)
    {
        int rc = m_ring.Create(block, side, signal);
        if (rc == 0) {
            // No transport-level ACKs over SRAM4: avoids doubling ring traffic
            // while end-to-end Ping/Pong verifies every message.
            m_ring.SetSendTransport(nullptr);
            m_ring.SetRecvTimeout(std::chrono::milliseconds(100));
        }
        return rc;
    }

    void Close() { m_ring.Close(); }

    int Send(const dmq::ByteWriter& os, const dmq::transport::DmqHeader& header) override
    {
        constexpr uint32_t MAX_WAIT_MS = 500;
        const TickType_t startTick = xTaskGetTickCount();
        uint32_t spins = 0;

        for (;;) {
            const int rc = m_ring.Send(os, header);
            if (rc != dmq::transport::SHM_ERR_RING_FULL)
                return rc;

            // Ring is full: record backpressure and yield so the peer drains.
            m_backpressureCount.store(m_backpressureCount.load(std::memory_order_relaxed) + 1u,
                                      std::memory_order_relaxed);
            m_backpressureFlag.store(1u, std::memory_order_relaxed);

            if (++spins < 8u) {
                taskYIELD();
            } else {
                vTaskDelay(1);
            }

            const TickType_t elapsedMs = (xTaskGetTickCount() - startTick) * portTICK_PERIOD_MS;
            if (elapsedMs >= MAX_WAIT_MS)
                return dmq::transport::SHM_ERR_RING_FULL;
        }
    }

    int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader& header) override
    {
        return m_ring.Receive(is, header);
    }

    uint32_t GetBackpressureCount() const
    {
        return m_backpressureCount.load(std::memory_order_relaxed);
    }

    /// Consume and clear the "backpressure occurred recently" flag.
    bool TakeBackpressureFlag()
    {
        if (m_backpressureFlag.load(std::memory_order_relaxed) == 0u)
            return false;
        m_backpressureFlag.store(0u, std::memory_order_relaxed);
        return true;
    }

    void ResetStats()
    {
        m_backpressureCount.store(0u, std::memory_order_relaxed);
        m_backpressureFlag.store(0u, std::memory_order_relaxed);
    }

    ShmTransport& Raw() { return m_ring; }

private:
    ShmTransport m_ring;
    std::atomic<uint32_t> m_backpressureCount{ 0 };
    std::atomic<uint32_t> m_backpressureFlag{ 0 };
};

} // namespace h755

#endif // H755_STRESS_BACKPRESSURE_SHM_TRANSPORT_H
