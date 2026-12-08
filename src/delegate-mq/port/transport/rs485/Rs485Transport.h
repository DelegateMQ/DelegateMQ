#ifndef DMQ_RS485_TRANSPORT_H
#define DMQ_RS485_TRANSPORT_H

/// @file Rs485Transport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Half-duplex RS-485 `IByteStream` decorator and `FramedStreamTransport`
/// wrapper with DE / !RE direction control, TX shift-register flush, turnaround
/// guard delays, and optional local-echo discarding.
///
/// @details
/// Wraps any existing `IByteStream` (STM32 UART, ESP-IDF UART, Zephyr UART, PC
/// serial port, or in-memory test pipe) and manages RS-485 transceiver direction
/// once per framed message via `IByteStream::BeginWrite()` / `EndWrite()`:
///
/// 1. `BeginWrite()`: asserts DE (`setTxEnable(true)`), waits `preTxDelayUs`.
/// 2. `Write()`: forwards header, payload, and CRC-16 to the underlying stream
///    with DE held continuously active (no mid-frame direction glitches).
/// 3. `EndWrite()`: waits for the UART shift register to finish transmitting the
///    final stop bit (`flushTx()`), waits `postTxDelayUs`, de-asserts DE
///    (`setTxEnable(false)` — unconditionally, even if `Write()` failed), and
///    optionally drains local RX echo bytes if `/RE` is wired permanently LOW.
///
/// Zero heap, zero RTTI, zero exceptions, zero `std::function`. Works with
/// `LinkNode<Rs485Transport<>>` (note: on a half-duplex bus, coordinate turns
/// or use master/slave `ServiceLink` request/reply so both ends do not drive
/// the differential pair simultaneously).

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

/// @brief Hardware hooks and timing parameters for half-duplex RS-485.
struct Rs485Config
{
    /// Assert (`true`) or de-assert (`false`) transceiver Driver Enable (DE / !RE).
    /// May be nullptr if the UART peripheral drives DE in hardware (e.g. STM32 DEM, ESP32 RS485 mode).
    void (*setTxEnable)(bool txEnable, void* ctx) = nullptr;

    /// Block until the UART shift register has clocked out the final stop bit
    /// (e.g. wait for STM32 `USART_SR_TC` / `USART_ISR_TC`, or ESP-IDF `uart_wait_tx_done`).
    /// Return true on success, false on timeout/error. Optional (nullptr = skip).
    bool (*flushTx)(void* ctx) = nullptr;

    /// Optional microsecond delay hook for turnaround guard intervals.
    /// If nullptr, delays >= 1000 us sleep via `dmq::ThisThread::sleep_for`;
    /// shorter delays yield/return immediately unless a hardware `delayUs` is provided.
    void (*delayUs)(uint32_t us, void* ctx) = nullptr;

    /// Opaque user context pointer passed to all callbacks above.
    void* ctx = nullptr;

    /// Guard time (us) after asserting DE before writing the first byte.
    uint32_t preTxDelayUs = 0u;

    /// Hold time (us) after `flushTx()` before de-asserting DE.
    uint32_t postTxDelayUs = 0u;

    /// Set true if `/RE` is tied permanently active (LOW) so every transmitted byte
    /// echoes back into the local UART RX stream and must be drained after EndWrite().
    bool discardLocalEcho = false;

    /// Max timeout when draining local echo bytes (only used if `discardLocalEcho == true`).
    uint32_t echoDrainTimeoutMs = 20u;
};

/// @brief `IByteStream` decorator adding RS-485 half-duplex direction control
/// around any underlying full-duplex `IByteStream`.
class Rs485ByteStream : public IByteStream
{
public:
    Rs485ByteStream() = default;

    Rs485ByteStream(IByteStream& inner, const Rs485Config& cfg)
        : m_inner(&inner)
        , m_cfg(cfg)
    {
    }

    void Configure(IByteStream* inner, const Rs485Config& cfg)
    {
        m_inner = inner;
        m_cfg = cfg;
        m_txBytesInFrame = 0u;
        m_txActive = false;
        // Ensure transceiver starts in receive mode
        if (m_cfg.setTxEnable != nullptr) {
            m_cfg.setTxEnable(false, m_cfg.ctx);
        }
    }

    void BeginWrite() override
    {
        m_txBytesInFrame = 0u;
        m_txActive = true;
        if (m_cfg.setTxEnable != nullptr) {
            m_cfg.setTxEnable(true, m_cfg.ctx);
        }
        DelayUs(m_cfg.preTxDelayUs);
    }

    bool Write(const uint8_t* data, size_t len) override
    {
        if (m_inner == nullptr) {
            return false;
        }
        const bool ok = m_inner->Write(data, len);
        if (ok) {
            m_txBytesInFrame += len;
        }
        return ok;
    }

    bool EndWrite() override
    {
        bool ok = true;
        if (m_cfg.flushTx != nullptr) {
            ok = m_cfg.flushTx(m_cfg.ctx);
        }
        DelayUs(m_cfg.postTxDelayUs);
        if (m_cfg.setTxEnable != nullptr) {
            m_cfg.setTxEnable(false, m_cfg.ctx);
        }
        m_txActive = false;

        if (m_cfg.discardLocalEcho && m_inner != nullptr && m_txBytesInFrame > 0u) {
            DrainEcho(m_txBytesInFrame);
        }
        m_txBytesInFrame = 0u;
        return ok;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        if (m_inner == nullptr) {
            return -1;
        }
        return m_inner->Read(buf, len, timeout);
    }

    bool IsTxActive() const { return m_txActive; }

private:
    void DelayUs(uint32_t us) const
    {
        if (us == 0u) {
            return;
        }
        if (m_cfg.delayUs != nullptr) {
            m_cfg.delayUs(us, m_cfg.ctx);
            return;
        }
        if (us >= 1000u) {
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(us / 1000u));
        }
    }

    void DrainEcho(size_t expectedBytes)
    {
        uint8_t discard[64];
        size_t remaining = expectedBytes;
        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(m_cfg.echoDrainTimeoutMs);
        while (remaining > 0u) {
            const auto now = dmq::Clock::now();
            if (now >= deadline) {
                break;
            }
            const size_t chunk = (remaining < sizeof(discard)) ? remaining : sizeof(discard);
            const auto remTime = std::chrono::duration_cast<dmq::Duration>(deadline - now);
            const int n = m_inner->Read(discard, chunk, remTime);
            if (n <= 0) {
                break;
            }
            const size_t got = static_cast<size_t>(n);
            remaining = (got >= remaining) ? 0u : (remaining - got);
        }
    }

    IByteStream* m_inner = nullptr;
    Rs485Config  m_cfg{};
    size_t       m_txBytesInFrame = 0u;
    bool         m_txActive = false;
};

/// @brief Half-duplex RS-485 `ITransport` built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD>
class Rs485Transport : public FramedStreamTransport<MaxPayload>
{
public:
    Rs485Transport() = default;
    ~Rs485Transport() { Close(); }

    Rs485Transport(const Rs485Transport&) = delete;
    Rs485Transport& operator=(const Rs485Transport&) = delete;

    /// @brief Attach an underlying UART `IByteStream` and RS-485 direction hooks.
    /// @return 0 on success, -1 if `uartStream == nullptr`.
    int Create(IByteStream* uartStream, const Rs485Config& cfg)
    {
        Close();
        if (uartStream == nullptr) {
            return -1;
        }
        m_rs485.Configure(uartStream, cfg);
        this->SetStream(&m_rs485);
        return 0;
    }

    int Create(IByteStream& uartStream, const Rs485Config& cfg)
    {
        return Create(&uartStream, cfg);
    }

    /// @brief Detach from the stream and ensure DE is de-asserted.
    void Close()
    {
        this->SetStream(nullptr);
        m_rs485.Configure(nullptr, Rs485Config{});
    }

private:
    Rs485ByteStream m_rs485;
};

} // namespace dmq::transport

#endif // DMQ_RS485_TRANSPORT_H
