#ifndef ESP32S3_BACKPRESSURE_UDP_TRANSPORT_H
#define ESP32S3_BACKPRESSURE_UDP_TRANSPORT_H

/// @file BackpressureUdpTransport.h
/// @brief ITransport wrapper over dmq::transport::UdpTransport that backs off
///        and retries briefly when lwIP/Wi-Fi TX buffers momentarily fill
///        (e.g. ENOBUFS/ENOMEM under full-speed bursts), counting each retry
///        so the host AIMD window can also observe Core 0 backpressure.

#include "delegate-mq/DelegateMQ.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>
#include <cstdint>

namespace esp32stress {

class BackpressureUdpTransport : public dmq::transport::ITransport
{
public:
    explicit BackpressureUdpTransport(dmq::transport::UdpTransport& inner,
                                      uint32_t maxRetries = 25)
        : m_inner(inner)
        , m_maxRetries(maxRetries)
    {
    }

    int Send(const dmq::ByteWriter& os, const dmq::transport::DmqHeader& header) override
    {
        for (uint32_t attempt = 0; attempt <= m_maxRetries; ++attempt)
        {
            int rc = m_inner.Send(os, header);
            if (rc == 0)
                return 0;

            m_retryCount.fetch_add(1, std::memory_order_relaxed);
            m_recentBP.store(true, std::memory_order_relaxed);
            vTaskDelay(1);
        }
        return -1;
    }

    int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader& header) override
    {
        return m_inner.Receive(is, header);
    }

    uint32_t GetRetryCount() const { return m_retryCount.load(std::memory_order_relaxed); }

    bool ConsumeRecentBP() { return m_recentBP.exchange(false, std::memory_order_relaxed); }

    void ResetCounters()
    {
        m_retryCount.store(0, std::memory_order_relaxed);
        m_recentBP.store(false, std::memory_order_relaxed);
    }

private:
    dmq::transport::UdpTransport& m_inner;
    uint32_t                      m_maxRetries;
    std::atomic<uint32_t>         m_retryCount{ 0 };
    std::atomic<bool>             m_recentBP{ false };
};

} // namespace esp32stress

#endif // ESP32S3_BACKPRESSURE_UDP_TRANSPORT_H
