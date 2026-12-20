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
/// Wraps an `IByteStream` (`Esp32UartByteStream`, `ZephyrUartByteStream`, an
/// application's own stream, or an in-memory test pipe) and manages RS-485
/// transceiver direction once per framed message via
/// `IByteStream::BeginWrite()` / `EndWrite()`. `Stm32UartTransport` and
/// `SerialTransport` are transports, not streams: on those, drive DE in
/// hardware (STM32 DEM, a USB adapter's auto-direction) instead.
///
/// 1. `BeginWrite()`: asserts DE (`setTxEnable(true)`), waits `preTxDelayUs`.
/// 2. `Write()`: forwards header, payload, and CRC-16 to the underlying stream
///    with DE held continuously active (no mid-frame direction glitches).
/// 3. `EndWrite()`: waits for the UART shift register to finish transmitting the
///    final stop bit (`flushTx()`), waits `postTxDelayUs`, de-asserts DE
///    (`setTxEnable(false)` — unconditionally, even if `Write()` failed).
///
/// **Local echo.** With `/RE` wired permanently LOW every transmitted byte comes
/// back on the local RX line. With `discardLocalEcho`, each byte written is
/// counted, and the receiving side drops that many bytes from what it reads
/// next, whenever they arrive: the sending thread never reads the stream, so
/// it can't take a byte meant for the receiving thread. Echo bytes still
/// missing `echoDrainTimeoutMs` after the frame went out are given up on and
/// reported (`TRANSPORT/TRANSPORT_ERR_ECHO_MISSING`, aux = bytes missing): the
/// transceiver isn't echoing, so `discardLocalEcho` is set wrongly. (Not after
/// a failed write, which Send() reports: how much went out isn't known.) The echo
/// is dropped by count, from the first byte read after the frame started: a
/// peer byte still unread then would be taken for echo. On a half-duplex bus a
/// node sends only once it has received the peer's last frame (request/reply,
/// or another turn-taking rule), so nothing is left unread.
///
/// Zero heap, zero RTTI, zero exceptions, zero `std::function`. Works with
/// `LinkNode<Rs485Transport<>>` (note: on a half-duplex bus, coordinate turns
/// or use master/slave `ServiceLink` request/reply so both ends do not drive
/// the differential pair simultaneously).

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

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
    /// If nullptr, a delay sleeps via `dmq::ThisThread::sleep_for`, rounded up
    /// to whole milliseconds (at least the OS tick): a guard is a minimum.
    void (*delayUs)(uint32_t us, void* ctx) = nullptr;

    /// Opaque user context pointer passed to all callbacks above.
    void* ctx = nullptr;

    /// Guard time (us) after asserting DE before writing the first byte.
    uint32_t preTxDelayUs = 0u;

    /// Hold time (us) after `flushTx()` before de-asserting DE.
    uint32_t postTxDelayUs = 0u;

    /// Set true if `/RE` is tied permanently active (LOW) so every transmitted byte
    /// echoes back into the local UART RX stream: the receiving side drops it.
    bool discardLocalEcho = false;

    /// How long after a frame went out its echo may still arrive, before the
    /// missing bytes are reported (only used if `discardLocalEcho == true`).
    uint32_t echoDrainTimeoutMs = 20u;
};

/// @brief `IByteStream` decorator adding RS-485 half-duplex direction control
/// around any underlying full-duplex `IByteStream`.
class Rs485ByteStream : public IByteStream
{
public:
    Rs485ByteStream() = default;

    Rs485ByteStream(IByteStream& inner, const Rs485Config& cfg)
    {
        Configure(&inner, cfg);
    }

    /// Attach a stream and hooks, or detach (nullptr). Leaves the old
    /// transceiver in receive mode, then the new one. Only while no Send() or
    /// Receive() runs (Rs485Transport detaches its stream first).
    void Configure(IByteStream* inner, const Rs485Config& cfg)
    {
        if (m_cfg.setTxEnable != nullptr) {
            m_cfg.setTxEnable(false, m_cfg.ctx);
        }
        m_inner = inner;
        m_cfg = cfg;
        m_txActive.store(false, std::memory_order_release);
        m_echoQueued.store(0u, std::memory_order_relaxed);
        m_echoTaken = 0u;
        m_echoMissing = 0u;
        if (m_cfg.setTxEnable != nullptr) {
            m_cfg.setTxEnable(false, m_cfg.ctx);
        }
    }

    void BeginWrite() override
    {
        m_txFailed.store(false, std::memory_order_relaxed);
        m_txActive.store(true, std::memory_order_release);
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
        if (m_cfg.discardLocalEcho) {
            // Counted before the bytes go out, so the receiving side knows to
            // drop the echo whenever it arrives. A failed write may have sent
            // fewer: the rest is given up on after echoDrainTimeoutMs.
            // One writer (the sending thread), so no atomic read-modify-write
            m_echoQueued.store(m_echoQueued.load(std::memory_order_relaxed) + static_cast<uint32_t>(len),
                               std::memory_order_release);
        }
        const bool ok = m_inner->Write(data, len);
        if (!ok) {
            m_txFailed.store(true, std::memory_order_relaxed);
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
        m_txDoneMs.store(NowMs(), std::memory_order_relaxed);
        m_txActive.store(false, std::memory_order_release);
        return ok;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        if (m_inner == nullptr) {
            return -1;
        }
        if (!m_cfg.discardLocalEcho) {
            return m_inner->Read(buf, len, timeout);
        }
        // FramedStreamTransport caps timeout, so now + timeout can't overflow
        const auto deadline = dmq::Clock::now() + timeout;
        for (;;) {
            const auto now = dmq::Clock::now();
            const dmq::Duration wait = (deadline > now) ? std::chrono::duration_cast<dmq::Duration>(deadline - now)
                                                       : dmq::Duration::zero();
            int n = m_inner->Read(buf, len, wait);
            if (n < 0) {
                return n;
            }
            if (n == 0) {
                ExpireEcho();
                return 0;
            }
            // Our own bytes come back first: drop as many as are still due
            const uint32_t pending = m_echoQueued.load(std::memory_order_acquire) - m_echoTaken;
            const size_t drop = (pending < static_cast<uint32_t>(n)) ? static_cast<size_t>(pending)
                                                                     : static_cast<size_t>(n);
            if (drop > 0u) {
                m_echoTaken += static_cast<uint32_t>(drop);
                n -= static_cast<int>(drop);
                if (n > 0) {
                    std::memmove(buf, buf + drop, static_cast<size_t>(n));
                }
            }
            if (n > 0 || dmq::Clock::now() >= deadline) {
                return n;
            }
        }
    }

    /// The inner stream's receive problems, then echo bytes that never came back.
    bool TakeError(StreamFault& fault) override
    {
        if (m_inner != nullptr && m_inner->TakeError(fault)) {
            return true;
        }
        if (m_echoMissing == 0u) {
            return false;
        }
        fault.code = TRANSPORT_ERR_ECHO_MISSING;
        fault.count = m_echoMissing;
        fault.name = "Rs485Transport";
        fault.what = m_echoMissingLogged ? nullptr : "local echo missing: discardLocalEcho set without an echoing transceiver?";
        m_echoMissingLogged = true;
        m_echoMissing = 0u;
        return true;
    }

    bool IsTxActive() const { return m_txActive.load(std::memory_order_acquire); }

private:
    static uint32_t NowMs()
    {
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            dmq::Clock::now().time_since_epoch()).count());
    }

    // The receiving thread, when the line is quiet: echo still due once the
    // frame has been out for echoDrainTimeoutMs won't come
    void ExpireEcho()
    {
        const uint32_t pending = m_echoQueued.load(std::memory_order_acquire) - m_echoTaken;
        if (pending == 0u || m_txActive.load(std::memory_order_acquire)) {
            return;
        }
        if (NowMs() - m_txDoneMs.load(std::memory_order_relaxed) < m_cfg.echoDrainTimeoutMs) {
            return;
        }
        m_echoTaken += pending;
        // After a failed write (reported by Send()) the count was a guess
        if (!m_txFailed.load(std::memory_order_relaxed)) {
            m_echoMissing += pending;
        }
    }

    void DelayUs(uint32_t us) const
    {
        if (us == 0u) {
            return;
        }
        if (m_cfg.delayUs != nullptr) {
            m_cfg.delayUs(us, m_cfg.ctx);
            return;
        }
        // Rounded up: 1500 us waits 2 ms, 10 us waits 1 ms (a guard is a minimum)
        dmq::ThisThread::sleep_for(std::chrono::milliseconds((us + 999u) / 1000u));
    }

    IByteStream* m_inner = nullptr;
    Rs485Config  m_cfg{};
    std::atomic<bool>     m_txActive{ false };
    std::atomic<uint32_t> m_echoQueued{ 0u };   ///< Echo bytes due (written by the sending thread, free-running)
    std::atomic<uint32_t> m_txDoneMs{ 0u };     ///< When the last frame went out (EndWrite())
    std::atomic<bool>     m_txFailed{ false };  ///< A write of the last frame failed
    uint32_t     m_echoTaken = 0u;     ///< Echo bytes dropped or given up on (receiving thread only)
    uint32_t     m_echoMissing = 0u;   ///< Given up on since the last TakeError() (receiving thread only)
    bool         m_echoMissingLogged = false;
};

/// @brief Half-duplex RS-485 `ITransport` built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD>
class Rs485Transport : public FramedStreamTransport<MaxPayload>
{
public:
    Rs485Transport() { this->SetReportName("Rs485Transport"); }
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

    /// @brief Detach from the stream and de-assert DE (receive mode).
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
