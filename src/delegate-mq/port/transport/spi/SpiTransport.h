#ifndef DMQ_SPI_TRANSPORT_H
#define DMQ_SPI_TRANSPORT_H

/// @file SpiTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief SPI inter-MCU / MCU-to-FPGA `FramedStreamTransport` adapter over a
/// tiny `ISpiLink` interface, supporting both DMA/IRQ-driven asynchronous RX
/// and full-duplex master/slave transfers.
///
/// @details
/// Because `FramedStreamTransport` already provides sync markers (`0xAA 0x55`),
/// `DmqHeader`, CRC-16, and automatic noise/idle-byte resync, SPI links only
/// need to move raw frame chunks across the bus:
///
/// - `BeginWrite()` / `Write()` / `EndWrite()` coalesce header + payload + CRC
///   into a single contiguous TX buffer so `EndWrite()` issues **one** SPI
///   transfer / DMA burst (one CS assertion per DelegateMQ message).
/// - On a **full-duplex master** (`ISpiLink::Transfer(tx, rx, len)`): any bytes
///   clocked back from the slave during TX (and optional master RX polls when
///   `Read()` sees the slave is ready) are pushed into `IsrByteStream`, where
///   `FrameDecoder` skips SPI idle filler bytes (`0xFF` / `0x00`) between frames.
///   A poll that clocks in only filler between frames is dropped, so an idle
///   slave doesn't keep the receiving thread busy; inside a frame every byte is
///   kept (a payload may hold a run of filler values).
/// - On an **IRQ / DMA-driven slave (or async master)**: the SPI DMA completion
///   ISR calls `OnRxFromIsr(buf, len)`, waking `Receive()` via `dmq::Semaphore`.
///   The receive ring has one producer: with `OnRxFromIsr()`, set
///   `captureRxDuringTx`, `pollPeerWhenReady` and `pollPeerAlways` false (the
///   first call faults otherwise).
///
/// Zero heap, zero RTTI, zero exceptions, zero libatomic RMWs; fits `LinkNode`.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/framed-stream/IsrByteStream.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dmq::transport {

/// @brief Minimal hardware SPI link interface (~15-30 lines per MCU/RTOS).
class ISpiLink
{
public:
    virtual ~ISpiLink() = default;

    /// @brief Execute one contiguous SPI transfer (assert CS, clock `len` bytes, release CS).
    /// @param tx  Outbound bytes (size `len`, non-null).
    /// @param rx  Optional receive buffer (size `len`, or nullptr if RX bytes are delivered via `OnRxFromIsr()`).
    /// @param len Number of bytes in this transfer.
    /// @return true on success, false on SPI/DMA timeout or bus error.
    virtual bool Transfer(const uint8_t* tx, uint8_t* rx, size_t len) = 0;

    /// @brief Optional slave-data-ready probe for SPI masters (e.g. read slave IRQ GPIO).
    /// Default returns false (master relies on `OnRxFromIsr()` or full-duplex TX piggybacking).
    virtual bool IsPeerReady() const { return false; }
};

/// @brief Configuration for `SpiTransport`.
struct SpiTransportConfig
{
    /// Byte clocked out by a master when polling for slave RX data (typically 0xFF or 0x00;
    /// neither matches FramedStreamTransport's 0xAA 0x55 sync marker).
    uint8_t idleByte = 0xFFu;

    /// If true, `Read()` clocks `rxPollChunk` dummy bytes whenever the RX ring is empty
    /// and `link.IsPeerReady()` returns true (master-driven IRQ handshake).
    bool pollPeerWhenReady = false;

    /// If true, `Read()` periodically clocks `rxPollChunk` dummy bytes even without a
    /// dedicated IRQ pin (pure polled SPI master).
    bool pollPeerAlways = false;

    /// Number of dummy bytes clocked per master RX poll transfer.
    size_t rxPollChunk = 32u;

    /// Sleep between empty master RX polls (ms) when `pollPeerAlways == true`.
    uint32_t rxPollIntervalMs = 2u;

    /// If true, bytes clocked into `rx` during `Transfer()` are automatically pushed
    /// into the local RX ring (standard full-duplex SPI). Set false if a DMA ISR
    /// separately delivers RX bytes via `OnRxFromIsr()` (the ring has one producer).
    bool captureRxDuringTx = true;
};

/// @brief SPI inter-MCU transport built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
/// @tparam RxRingSize Power-of-2 RX ring size in bytes.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD,
          uint32_t RxRingSize = static_cast<uint32_t>(dmq::UART_RX_RING_SIZE)>
class SpiTransport : public FramedStreamTransport<MaxPayload>, private IByteStream
{
public:
    /// Total maximum wire size of one encoded FramedStreamTransport frame.
    static constexpr size_t MAX_WIRE_FRAME =
        sizeof(FrameEnvelope::header) + MaxPayload + sizeof(FrameEnvelope::crc);

    SpiTransport() { this->SetReportName("SpiTransport"); }
    ~SpiTransport() { Close(); }

    SpiTransport(const SpiTransport&) = delete;
    SpiTransport& operator=(const SpiTransport&) = delete;

    /// @brief Attach an `ISpiLink` hardware driver and begin operation.
    /// @return 0 on success, -1 if `link == nullptr`.
    int Create(ISpiLink* link, const SpiTransportConfig& cfg = SpiTransportConfig{})
    {
        Close();
        if (link == nullptr) {
            return -1;
        }
        m_link = link;
        m_cfg = cfg;
        if (m_cfg.rxPollChunk == 0u || m_cfg.rxPollChunk > MAX_POLL_CHUNK) {
            m_cfg.rxPollChunk = MAX_POLL_CHUNK;
        }
        m_txLen = 0u;
        m_txOverflow = false;
        m_rx.Clear();
        this->SetStream(this);
        return 0;
    }

    int Create(ISpiLink& link, const SpiTransportConfig& cfg = SpiTransportConfig{})
    {
        return Create(&link, cfg);
    }

    /// @brief Detach from the SPI link and wait for any in-flight Send()/Receive().
    void Close()
    {
        this->SetStream(nullptr);
        m_link = nullptr;
        m_txLen = 0u;
        m_txOverflow = false;
    }

    /// @brief Push raw bytes received by a SPI DMA/IRQ completion callback. Interrupt-safe.
    /// Idle filler bytes (`0xFF` / `0x00`) outside frames are skipped by `FrameDecoder`.
    /// The ring's only producer: faults if the configuration also captures or
    /// polls bytes on a thread (see the file comment).
    void OnRxFromIsr(const uint8_t* data, size_t len)
    {
        DMQ_ASSERT_TRUE(!m_cfg.captureRxDuringTx && !m_cfg.pollPeerWhenReady && !m_cfg.pollPeerAlways);
        if (data != nullptr && len > 0u) {
            m_rx.PutFromIsr(data, len);
        }
    }

    /// @brief Bytes dropped because the internal RX ring overflowed.
    uint32_t GetRxOverflowCount() const { return m_rx.GetOverflowCount(); }

private:
    static constexpr size_t MAX_POLL_CHUNK = 64u;

    void BeginWrite() override
    {
        m_txLen = 0u;
        m_txOverflow = false;
    }

    bool Write(const uint8_t* data, size_t len) override
    {
        if (m_link == nullptr || m_txOverflow) {
            return false;
        }
        if (len > (MAX_WIRE_FRAME - m_txLen)) {
            m_txOverflow = true;
            return false;
        }
        if (len > 0u) {
            std::memcpy(m_txBuf + m_txLen, data, len);
            m_txLen += len;
        }
        return true;
    }

    bool EndWrite() override
    {
        if (m_link == nullptr || m_txOverflow) {
            m_txLen = 0u;
            m_txOverflow = false;
            return false;
        }
        if (m_txLen == 0u) {
            return true;
        }

        const size_t n = m_txLen;
        m_txLen = 0u;

        bool ok = false;
        {
            const dmq::LockGuard<dmq::Mutex> lock(m_spiMutex);
            uint8_t* rxTarget = m_cfg.captureRxDuringTx ? m_txRxScratch : nullptr;
            ok = m_link->Transfer(m_txBuf, rxTarget, n);
            if (ok && rxTarget != nullptr) {
                // Every byte: the receiving thread's decoder may be inside a
                // frame. Serialized with Read()'s polls by m_spiMutex, so the
                // ring still has one producer at a time
                m_rx.PutFromIsr(rxTarget, n);
            }
        }
        return ok;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        if (m_link == nullptr) {
            return -1;
        }

        // Fast path: bytes already queued in RX ring
        int n = m_rx.Read(buf, len, dmq::Duration::zero());
        if (n > 0) {
            return n;
        }

        if (!m_cfg.pollPeerWhenReady && !m_cfg.pollPeerAlways) {
            // Pure IRQ/DMA-driven RX (e.g. SPI slave or EXTI-driven master)
            return m_rx.Read(buf, len, timeout);
        }

        // Master RX polling mode (IRQ-gated or periodic)
        const auto deadline = dmq::Clock::now() + timeout;
        uint8_t dummyTx[MAX_POLL_CHUNK];
        uint8_t pollRx[MAX_POLL_CHUNK];
        std::memset(dummyTx, m_cfg.idleByte, m_cfg.rxPollChunk);

        for (;;) {
            n = m_rx.Read(buf, len, dmq::Duration::zero());
            if (n > 0) {
                return n;
            }

            if (m_cfg.pollPeerAlways || m_link->IsPeerReady()) {
                bool xferOk = false;
                {
                    const dmq::LockGuard<dmq::Mutex> lock(m_spiMutex);
                    if (m_link == nullptr) {
                        return -1;
                    }
                    xferOk = m_link->Transfer(dummyTx, pollRx, m_cfg.rxPollChunk);
                    if (xferOk) {
                        PushPolled(pollRx, m_cfg.rxPollChunk);
                    }
                }
                if (!xferOk) {
                    return -1;
                }
                n = m_rx.Read(buf, len, dmq::Duration::zero());
                if (n > 0) {
                    return n;
                }
            }

            const auto now = dmq::Clock::now();
            if (now >= deadline) {
                return 0;
            }

            const auto rem = std::chrono::duration_cast<dmq::Duration>(deadline - now);
            const auto waitStep = std::chrono::milliseconds(
                m_cfg.rxPollIntervalMs > 0u ? m_cfg.rxPollIntervalMs : 1u);
            const auto sleepDur = (rem < waitStep) ? rem : waitStep;
            // Wait on m_rx: a Send()'s captured bytes wake it at once
            n = m_rx.Read(buf, len, sleepDur);
            if (n > 0) {
                return n;
            }
        }
    }

    // Bytes the ring dropped, reported by FramedStreamTransport outside its locks
    bool TakeError(StreamFault& fault) override { return m_rx.TakeError(fault); }

    /// A master poll's bytes. Between frames a chunk of pure filler is dropped,
    /// so an idle slave's polls don't wake the decoder for nothing; inside a
    /// frame every byte is kept, since a payload may hold a run of filler
    /// values. Read() runs on the receiving thread with everything read
    /// before already decoded, so InFrame() is current, unless a Send() has
    /// captured bytes since (the ring isn't empty): then keep everything too.
    /// Under m_spiMutex.
    void PushPolled(const uint8_t* data, size_t len)
    {
        if (this->InFrame() || !m_rx.IsEmpty()) {
            m_rx.PutFromIsr(data, len);
            return;
        }
        bool allIdle = true;
        for (size_t i = 0u; i < len; ++i) {
            if (data[i] != m_cfg.idleByte) {
                allIdle = false;
                break;
            }
        }
        if (!allIdle) {
            m_rx.PutFromIsr(data, len);
        }
    }

    ISpiLink*          m_link = nullptr;
    SpiTransportConfig m_cfg{};
    dmq::Mutex         m_spiMutex;
    size_t             m_txLen = 0u;
    bool               m_txOverflow = false;
    uint8_t            m_txBuf[MAX_WIRE_FRAME]{};
    uint8_t            m_txRxScratch[MAX_WIRE_FRAME]{};
    IsrByteStream<RxRingSize> m_rx{ "SpiTransport" };
};

} // namespace dmq::transport

#endif // DMQ_SPI_TRANSPORT_H
