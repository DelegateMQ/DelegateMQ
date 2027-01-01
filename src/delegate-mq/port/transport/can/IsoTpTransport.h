#ifndef DMQ_ISOTP_TRANSPORT_H
#define DMQ_ISOTP_TRANSPORT_H

/// @file IsoTpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Hardware-agnostic ISO 15765-2 (ISO-TP) transport for DelegateMQ over
/// Classic CAN (8-byte frames) and CAN-FD (up to 64-byte frames).
///
/// @details
/// Transparently segments and reassembles `DmqHeader + payload` messages over
/// any `ICanBus` driver (Linux SocketCAN, STM32 FDCAN, STM32 bxCAN, ESP32 TWAI,
/// or in-memory test mocks).
///
/// - **Classic CAN (8 B):** Every DMQ message (10 B `DmqHeader` + payload) is
///   segmented into First Frame (`FF`) + Consecutive Frames (`CF`) paced by
///   Flow Control (`FC`: CTS / WAIT / OVFLW, Block Size `BS`, `STmin`).
/// - **CAN-FD (up to 64 B):** Messages up to 62 bytes total (`DmqHeader` + 52 B
///   payload, including 10 B DMQ ACKs) fit in a single CAN-FD Single Frame (`SF`)
///   with zero Flow Control round-trip; larger messages segment automatically
///   into `FF` + `CF` + `FC`.
/// - **Full-duplex & `LinkNode` ready:** Supports concurrent `Send()` and
///   `Receive()` threads, `SetTransportMonitor()`, `Close()`, `SetRecvTimeout()`,
///   and `SetRecvErrorHandler()`. Zero heap allocation, zero libatomic RMWs,
///   works on bare metal, RTOS, Linux, and Windows.
/// - **Receive queue:** a `Send()` waiting for Flow Control reads the bus when
///   no `Receive()` is, and can complete incoming messages. They wait in a queue
///   of `RxQueueDepth` messages (`DMQ_CAN_RX_QUEUE_DEPTH`, >= 2) for `Receive()`.
///   Reading goes on while the queue is full, so Flow Control still arrives:
///   a First Frame is then answered with FC WAIT until `Receive()` frees a slot
///   (FC CTS), or with FC OVFLW after `maxWaitFrames` WAITs. A Single Frame that
///   finds the queue full is dropped and reported (`CAN_ERR_RX_QUEUE_FULL`,
///   `GetRxQueueDropCount()`): ISO-TP has no flow control for it.
/// - **Errors:** receive and protocol errors go to `dmq::ReportError()` and the
///   handler set with `SetRecvErrorHandler()`. Frames the bus driver lost
///   (`ICanBus::TakeFault()`) go to `dmq::ReportError()`. All are reported
///   after the transport's locks are released.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "CanError.h"
#include "CanFrame.h"

#if defined(DMQ_HAS_SEMAPHORE)
#include "delegate-mq/delegate/Semaphore.h"
#include <optional>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

namespace dmq::transport {

/// @brief ISO 15765-2 (ISO-TP) point-to-point CAN / CAN-FD transport.
/// @tparam MaxPayload   Maximum DelegateMQ payload bytes (1..4085; default DMQ_CAN_MAX_PAYLOAD).
/// @tparam RxQueueDepth Completed messages held for Receive() (>= 2; default DMQ_CAN_RX_QUEUE_DEPTH).
template <size_t MaxPayload = dmq::CAN_MAX_PAYLOAD, size_t RxQueueDepth = dmq::CAN_RX_QUEUE_DEPTH>
class IsoTpTransport : public ITransport
{
    static_assert(MaxPayload > 0 && MaxPayload <= (4095u - DmqHeader::HEADER_SIZE),
        "IsoTpTransport MaxPayload must be 1 to 4085 (12-bit ISO-TP limit minus 10-byte DmqHeader)");
    static_assert(RxQueueDepth >= 2,
        "IsoTpTransport RxQueueDepth must be at least 2: Send() and Receive() can each complete a message at once");

public:
    static constexpr size_t MAX_FRAME_SIZE = DmqHeader::HEADER_SIZE + MaxPayload;

    IsoTpTransport() = default;
    ~IsoTpTransport() override { Close(); }

    IsoTpTransport(const IsoTpTransport&) = delete;
    IsoTpTransport& operator=(const IsoTpTransport&) = delete;

    /// @brief Attach an `ICanBus` driver and configure this ISO-TP channel.
    /// @details The caller owns `bus` and must keep it alive until `Close()`.
    /// @return 0 on success, CAN_ERR_CLOSED on invalid configuration (a bus
    /// shorter than 8 bytes, or a `txId`/`rxId` wider than 11 bits, 29 if
    /// `isExtended`).
    int Create(ICanBus& bus, const IsoTpConfig& cfg)
    {
        Close();

        const dmq::LockGuard<dmq::Mutex> sendLock(m_sendMutex);
        const dmq::LockGuard<dmq::Mutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::Mutex> pollLock(m_rxPollMutex);
        const dmq::LockGuard<dmq::Mutex> stateLock(m_stateMutex);
        const dmq::LockGuard<dmq::Mutex> txBusLock(m_txBusMutex);

        const uint32_t idMax = cfg.isExtended ? 0x1FFFFFFFu : 0x7FFu;
        if (cfg.txId > idMax || cfg.rxId > idMax) {
            return CAN_ERR_CLOSED;
        }

        uint8_t busMax = bus.MaxFrameLen();
        if (busMax < CanFrame::CLASSIC_MAX_LEN) {
            return CAN_ERR_CLOSED;
        }
        if (busMax > CanFrame::FD_MAX_LEN) {
            busMax = CanFrame::FD_MAX_LEN;
        }

        m_bus = &bus;
        m_cfg = cfg;
        m_useFd = cfg.useFd && (busMax > CanFrame::CLASSIC_MAX_LEN);
        m_maxFrameLen = m_useFd ? CanFdRoundLen(busMax) : CanFrame::CLASSIC_MAX_LEN;
        if (m_maxFrameLen > busMax) {
            // Clamp down if a custom bus reports a non-DLC max length
            m_maxFrameLen = CanFrame::CLASSIC_MAX_LEN;
            m_useFd = false;
        }

        ResetSessionLocked();

#if defined(DMQ_HAS_SEMAPHORE)
        if (!m_fcSem.has_value()) {
            m_fcSem.emplace();
        }
        // Drain any stale token from a prior Close()
        while (m_fcSem->Wait(std::chrono::milliseconds(0))) {}
#endif

        m_closing.store(false, std::memory_order_release);
        return 0;
    }

    /// @brief Detach from the bus and wake any blocked Send()/Receive() promptly.
    void Close()
    {
        m_closing.store(true, std::memory_order_release);
#if defined(DMQ_HAS_SEMAPHORE)
        {
            const dmq::LockGuard<dmq::Mutex> stateLock(m_stateMutex);
            if (m_fcSem.has_value()) {
                (void)m_fcSem->Signal();
            }
        }
#endif
        const dmq::LockGuard<dmq::Mutex> sendLock(m_sendMutex);
        const dmq::LockGuard<dmq::Mutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::Mutex> pollLock(m_rxPollMutex);
        const dmq::LockGuard<dmq::Mutex> stateLock(m_stateMutex);
        const dmq::LockGuard<dmq::Mutex> txBusLock(m_txBusMutex);

        m_bus = nullptr;
        ResetSessionLocked();
    }

    /// @brief True if attached to a CAN bus and not closing.
    bool IsOpen() const
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        return (m_bus != nullptr) && !m_closing.load(std::memory_order_acquire);
    }

    /// @brief Set maximum time Receive() waits for a complete DMQ message.
    /// 0 = non-blocking poll. Default DMQ_CAN_RECV_TIMEOUT_MS.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto ms = timeout.count();
        const uint32_t clamped = (ms <= 0) ? 0u
            : ((ms > 0x7FFFFFFFLL) ? 0x7FFFFFFFu : static_cast<uint32_t>(ms));
        m_recvTimeoutMs.store(clamped, std::memory_order_relaxed);
    }

    void SetTransportMonitor(ITransportMonitor* monitor)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        m_transportMonitor = monitor;
    }

    /// @brief Where received messages are ACKed. Defaults to `this` (for
    /// LinkNode `Reliability::RELIABLE`); pass `nullptr` to disable DMQ ACKs
    /// and rely solely on CAN hardware ACK + ISO-TP sequence checking.
    void SetSendTransport(ITransport* sendTransport)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        m_sendTransport = sendTransport;
    }

    /// @brief Optional callback for receive/protocol errors (bad frame, seq mismatch,
    /// N_Cr timeout, overflow, aborted reassembly, bus error). Called outside the
    /// send and receive locks, so it may Send() or Close(). An error found while
    /// the handler itself runs (its Send() pumping the bus) is still reported to
    /// `dmq::ReportError()` but doesn't call the handler again. The handler must
    /// not call SetRecvErrorHandler() (asserts).
    void SetRecvErrorHandler(dmq::UnicastDelegate<void(CanError)> handler)
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_handlerMutex);
        DMQ_ASSERT_TRUE(!m_inHandler);
        m_recvErrorHandler = std::move(handler);
    }

    uint32_t GetTxFrameCount()   const { return m_txFrames.load(std::memory_order_relaxed); }
    uint32_t GetRxFrameCount()   const { return m_rxFrames.load(std::memory_order_relaxed); }
    uint32_t GetSendErrorCount() const { return m_sendErrors.load(std::memory_order_relaxed); }
    uint32_t GetRecvErrorCount() const { return m_recvErrors.load(std::memory_order_relaxed); }
    /// Messages dropped because DMQ_CAN_RX_QUEUE_DEPTH completed messages were already waiting
    uint32_t GetRxQueueDropCount() const { return m_rxQueueDrops.load(std::memory_order_relaxed); }
    /// Frames on our receive ID ignored as ISO 15765-2 asks: a Consecutive Frame
    /// with no reassembly in progress (the rest of a message already failed),
    /// or one sent while we held the sender with FC WAIT
    uint32_t GetRxIgnoredCount() const { return m_rxIgnored.load(std::memory_order_relaxed); }

    /// @brief Segment and transmit one DMQ message (DmqHeader + payload) using ISO-TP.
    int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        if (os.fail()) {
            return CAN_ERR_BUFFER;
        }

        const size_t payloadLen = os.size();
        if (payloadLen > MaxPayload) {
            return CAN_ERR_TOO_LARGE;
        }

        // Receive errors found while Send() pumps the bus for Flow Control are
        // reported after m_sendMutex is released (the handler may Send() or Close()).
        std::array<CanError, MAX_SEND_PUMP_ERRORS> pumpErrs{};
        size_t pumpErrCount = 0;
        int rc = 0;
        {
            const dmq::LockGuard<dmq::Mutex> sendLock(m_sendMutex);
            m_sendPumpErrCount = 0;
            rc = SendLocked(os, header, payloadLen);
            pumpErrCount = m_sendPumpErrCount;
            for (size_t i = 0; i < pumpErrCount; ++i)
                pumpErrs[i] = m_sendPumpErrs[i];
        }
        for (size_t i = 0; i < pumpErrCount; ++i)
            ReportRecvError(pumpErrs[i]);
        ReportDeferred();
        return rc;
    }

private:
    /// Send() body, under m_sendMutex.
    int SendLocked(const dmq::ByteWriter& os, const DmqHeader& header, size_t payloadLen)
    {
        ICanBus* bus = nullptr;
        IsoTpConfig cfg{};
        bool useFd = false;
        uint8_t maxFrameLen = CanFrame::CLASSIC_MAX_LEN;
        {
            const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
            if (m_bus == nullptr || m_closing.load(std::memory_order_acquire)) {
                return CAN_ERR_CLOSED;
            }
            bus = m_bus;
            cfg = m_cfg;
            useFd = m_useFd;
            maxFrameLen = m_maxFrameLen;
        }

        // Encode DmqHeader + payload into m_txMsgBuf
        const size_t totalLen = DmqHeader::HEADER_SIZE + payloadLen;
        DmqHeader wireHeader = header;
        wireHeader.SetLength(static_cast<uint16_t>(payloadLen));
        wireHeader.Encode(m_txMsgBuf);
        if (payloadLen > 0u) {
            std::memcpy(m_txMsgBuf + DmqHeader::HEADER_SIZE, os.data(), payloadLen);
        }

        // --- Single Frame (SF) fast path ---
        // Classic CAN: totalLen <= 7 (1-byte PCI).
        // CAN-FD: totalLen <= 7 (1-byte PCI) or 8..(maxFrameLen - 2) (2-byte 0x00,len PCI).
        const size_t maxSfLen = useFd ? static_cast<size_t>(maxFrameLen - 2u) : 7u;
        if (totalLen <= maxSfLen) {
            CanFrame f{};
            InitTxFrame(f, cfg, useFd);
            if (totalLen <= 7u) {
                f.data[0] = static_cast<uint8_t>(PCI_SF | (totalLen & 0x0Fu));
                std::memcpy(f.data + 1u, m_txMsgBuf, totalLen);
                FinalizeFrameLen(f, 1u + totalLen, cfg, useFd);
            } else {
                // ISO 15765-2:2016 CAN-FD Single Frame (escape byte 0x00 + 8-bit SF_DL)
                f.data[0] = PCI_SF;
                f.data[1] = static_cast<uint8_t>(totalLen);
                std::memcpy(f.data + 2u, m_txMsgBuf, totalLen);
                FinalizeFrameLen(f, 2u + totalLen, cfg, true);
            }
            if (TransmitFrame(bus, f) != 0) {
                IncSendError();
                return CAN_ERR_SEND_FAILED;
            }
            return 0;
        }

        // --- Multi-Frame (FF + FC + CF...) ---
        // Arm Flow Control mailbox BEFORE transmitting FF so a fast peer's FC
        // cannot race ahead of our wait.
        PrepareForFlowControl();

        CanFrame ff{};
        InitTxFrame(ff, cfg, useFd);
        const size_t ffDataCap = static_cast<size_t>(maxFrameLen - 2u);
        ff.data[0] = static_cast<uint8_t>(PCI_FF | ((totalLen >> 8u) & 0x0Fu));
        ff.data[1] = static_cast<uint8_t>(totalLen & 0xFFu);
        std::memcpy(ff.data + 2u, m_txMsgBuf, ffDataCap);
        ff.len = maxFrameLen;

        if (TransmitFrame(bus, ff) != 0) {
            CancelFlowControlWait();
            IncSendError();
            return CAN_ERR_SEND_FAILED;
        }

        size_t offset = ffDataCap;
        uint8_t seqNum = 1u;
        uint8_t blockSize = 0u;
        uint8_t stMin = 0u;

        int fcRc = WaitForFlowControl(bus, cfg, blockSize, stMin);
        if (fcRc != 0) {
            CancelFlowControlWait();
            IncSendError();
            return fcRc;
        }

        uint8_t sentInBlock = 0u;
        const size_t cfDataCap = static_cast<size_t>(maxFrameLen - 1u);

        while (offset < totalLen) {
            if (m_closing.load(std::memory_order_acquire)) {
                CancelFlowControlWait();
                return CAN_ERR_CLOSED;
            }

            if (blockSize > 0u && sentInBlock >= blockSize) {
                // Already armed via PrepareForFlowControl() before sending the
                // block-completing CF below, so a fast peer's FC is never missed.
                fcRc = WaitForFlowControl(bus, cfg, blockSize, stMin);
                if (fcRc != 0) {
                    CancelFlowControlWait();
                    IncSendError();
                    return fcRc;
                }
                sentInBlock = 0u;
            }

            if (stMin != 0u) {
                SleepStMin(stMin);
            }

            const size_t rem = totalLen - offset;
            const size_t chunk = (rem < cfDataCap) ? rem : cfDataCap;

            // If this CF completes a block AND more data follows, arm FC before sending
            const bool needNextFc = (blockSize > 0u) &&
                                    (static_cast<uint8_t>(sentInBlock + 1u) >= blockSize) &&
                                    ((offset + chunk) < totalLen);
            if (needNextFc) {
                PrepareForFlowControl();
            }

            CanFrame cf{};
            InitTxFrame(cf, cfg, useFd);
            cf.data[0] = static_cast<uint8_t>(PCI_CF | (seqNum & 0x0Fu));
            std::memcpy(cf.data + 1u, m_txMsgBuf + offset, chunk);
            FinalizeFrameLen(cf, 1u + chunk, cfg, useFd);

            if (TransmitFrame(bus, cf) != 0) {
                CancelFlowControlWait();
                IncSendError();
                return CAN_ERR_SEND_FAILED;
            }

            offset += chunk;
            seqNum = static_cast<uint8_t>((seqNum + 1u) & 0x0Fu);
            ++sentInBlock;
        }

        CancelFlowControlWait();
        return 0;
    }

public:
    /// @brief Receive and reassemble one complete DMQ message over ISO-TP.
    int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        const int rc = ReceiveImpl(is, header);
        ReportDeferred();
        return rc;
    }

private:
    int ReceiveImpl(dmq::ByteReader& is, DmqHeader& header)
    {
        is.assign(nullptr, 0);

        size_t deliveredLen = 0u;
        ITransportMonitor* monitor = nullptr;
        ITransport* ackTransport = nullptr;
        bool hasError = false;
        bool busErrFirst = false;
        CanError errCode = CAN_ERR_BAD_FRAME;

        {
            const dmq::LockGuard<dmq::Mutex> recvLock(m_recvMutex);

            ICanBus* bus = nullptr;
            {
                const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
                if (m_bus == nullptr || m_closing.load(std::memory_order_acquire)) {
                    return CAN_ERR_CLOSED;
                }
                bus = m_bus;
            }

            // Fast path: deliver a message that completed while Send() was polling for FC
            if (TakeCompletedMessage(deliveredLen)) {
                // A slot is free: a sender held with FC WAIT may go on
                ServiceDeferredFc(bus);
            } else {
                const uint32_t timeoutMs = m_recvTimeoutMs.load(std::memory_order_relaxed);
                const auto deadline = (timeoutMs > 0u)
                    ? (dmq::Clock::now() + std::chrono::milliseconds(timeoutMs))
                    : dmq::TimePoint{};

                m_recvActive.store(true, std::memory_order_release);
                {
                    const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
                    m_recvSeen = true;
                }

                auto leaveRecv = [&]() {
                    {
                        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
                        m_lastRecvExit = dmq::Clock::now();
                    }
                    m_recvActive.store(false, std::memory_order_release);
                };

                for (;;) {
                    if (m_closing.load(std::memory_order_acquire)) {
                        leaveRecv();
                        return CAN_ERR_CLOSED;
                    }

                    // Check N_Cr inter-frame timeout if mid-reassembly
                    if (CheckCfTimeout()) {
                        hasError = true;
                        errCode = CAN_ERR_CF_TIMEOUT;
                        break;
                    }
                    ServiceDeferredFc(bus);

                    uint32_t sliceMs = 0u;
                    if (timeoutMs > 0u) {
                        const auto now = dmq::Clock::now();
                        if (now >= deadline) {
                            leaveRecv();
                            return RECEIVE_NO_DATA;
                        }
                        const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                        const uint32_t rem = (remMs <= 0) ? 1u : static_cast<uint32_t>(remMs);
                        sliceMs = (rem < POLL_SLICE_MS) ? rem : POLL_SLICE_MS;
                    }

                    CanFrame frame{};
                    int rrc = RECEIVE_NO_DATA;
                    bool pumped = true;
                    CanError pumpErr = static_cast<CanError>(0);
                    {
                        // Read and process under one lock: a Send() waiting for
                        // Flow Control may also read the bus, and frames must be
                        // processed in the order they were read (a CF handled
                        // before the one read just ahead of it is a sequence error)
                        const dmq::LockGuard<dmq::Mutex> pollLock(m_rxPollMutex);
                        if (m_closing.load(std::memory_order_acquire)) {
                            leaveRecv();
                            return CAN_ERR_CLOSED;
                        }
                        rrc = bus->RecvFrame(frame, sliceMs);
                        busErrFirst = NoteBusResultLocked(rrc);
                        CollectBusFaultsLocked(bus);
                        if (rrc == 0) {
                            pumped = PumpRxFrame(bus, frame, pumpErr);
                        }
                    }

                    if (rrc == RECEIVE_NO_DATA) {
                        if (timeoutMs == 0u) {
                            leaveRecv();
                            return RECEIVE_NO_DATA;
                        }
                        continue;
                    }
                    if (rrc < 0) {
                        leaveRecv();
                        if (m_closing.load(std::memory_order_acquire)) {
                            return CAN_ERR_CLOSED;
                        }
                        // A failing bus fails at once every call: wait out the
                        // slice so a polling caller doesn't spin
                        SleepAfterBusError(sliceMs);
                        hasError = true;
                        errCode = CAN_ERR_BUS;
                        break;
                    }

                    if (!pumped) {
                        hasError = true;
                        errCode = pumpErr;
                        break;
                    }

                    if (TakeCompletedMessage(deliveredLen)) {
                        ServiceDeferredFc(bus);
                        break;
                    }

                    if (timeoutMs == 0u) {
                        // In non-blocking mode, keep draining queued frames until
                        // a full message completes or the bus queue is empty.
                        continue;
                    }
                }

                if (errCode != CAN_ERR_BUS) {
                    leaveRecv();
                }
            }

            if (!hasError) {
                if (deliveredLen < DmqHeader::HEADER_SIZE) {
                    hasError = true;
                    errCode = CAN_ERR_BAD_FRAME;
                } else {
                    header.Decode(m_deliveredBuf);
                    const uint16_t payloadSize = header.GetLength();
                    if (!header.IsValid() ||
                        payloadSize != (deliveredLen - DmqHeader::HEADER_SIZE)) {
                        hasError = true;
                        errCode = CAN_ERR_BAD_FRAME;
                    } else {
                        if (payloadSize > 0u) {
                            is.assign(reinterpret_cast<const char*>(m_deliveredBuf + DmqHeader::HEADER_SIZE),
                                      payloadSize);
                        }
                        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
                        monitor = m_transportMonitor;
                        ackTransport = m_sendTransport;
                    }
                }
            }
        }

        if (hasError) {
            IncRecvError();
            // A bus error is counted every time, reported once per run of them
            if (errCode != CAN_ERR_BUS || busErrFirst) {
                ReportRecvError(errCode);
            }
            return errCode;
        }

        // Run ACK step outside m_recvMutex so SendAck() -> Send() cannot deadlock.
        // While it runs this thread isn't reading the bus: the ACK's own Send()
        // must read its Flow Control itself rather than wait for a Receive().
        // Cleared by a guard: an error hook that throws (desktop builds with
        // exceptions) must not leave it set
        struct InAck {
            std::atomic<bool>& flag;
            const bool on;
            InAck(std::atomic<bool>& f, bool set) : flag(f), on(set) { if (on) flag.store(true, std::memory_order_release); }
            ~InAck() { if (on) flag.store(false, std::memory_order_release); }
            InAck(const InAck&) = delete;
            InAck& operator=(const InAck&) = delete;
        } inAck{ m_recvInAck, ackTransport != nullptr };
        AckReceived(header, monitor, ackTransport, "IsoTpTransport");
        return 0;
    }

private:
    static constexpr uint8_t PCI_MASK = 0xF0u;
    static constexpr uint8_t PCI_SF   = 0x00u;
    static constexpr uint8_t PCI_FF   = 0x10u;
    static constexpr uint8_t PCI_CF   = 0x20u;
    static constexpr uint8_t PCI_FC   = 0x30u;

    static constexpr uint8_t FC_CTS   = 0x00u;
    static constexpr uint8_t FC_WAIT  = 0x01u;
    static constexpr uint8_t FC_OVFLW = 0x02u;

    /// Unlocks m_rxPollMutex taken with try_lock() when the block ends
    struct PollUnlock {
        dmq::Mutex& m;
        explicit PollUnlock(dmq::Mutex& held) : m(held) {}
        ~PollUnlock() { m.unlock(); }
        PollUnlock(const PollUnlock&) = delete;
        PollUnlock& operator=(const PollUnlock&) = delete;
    };

    static constexpr uint32_t POLL_SLICE_MS = 5u;
    static constexpr size_t MAX_SEND_PUMP_ERRORS = 4u;   ///< Receive errors one Send() reports (local scratch)
    static constexpr size_t MAX_PENDING_ERRORS = 4u;     ///< Errors ServiceDeferredFc() keeps for ReportDeferred() (local scratch)
    static constexpr size_t MAX_BUS_FAULTS = 4u;         ///< Kinds of bus frame loss kept for ReportDeferred() (merged by kind)

    static void InitTxFrame(CanFrame& f, const IsoTpConfig& cfg, bool useFd)
    {
        f.id = cfg.txId;
        f.isExtended = cfg.isExtended;
        f.isFd = useFd;
        f.len = 0u;
        std::memset(f.data, cfg.padByte, sizeof(f.data));
    }

    static void FinalizeFrameLen(CanFrame& f, size_t usedLen, const IsoTpConfig& cfg, bool useFd)
    {
        if (useFd) {
            if (usedLen <= CanFrame::CLASSIC_MAX_LEN) {
                f.len = cfg.padFrames ? CanFrame::CLASSIC_MAX_LEN : static_cast<uint8_t>(usedLen);
            } else {
                // CAN-FD lengths > 8 MUST be rounded to a valid DLC size (12, 16, 20, 24, 32, 48, 64)
                f.len = CanFdRoundLen(usedLen);
            }
        } else {
            f.len = cfg.padFrames ? CanFrame::CLASSIC_MAX_LEN : static_cast<uint8_t>(usedLen);
        }
    }

    int TransmitFrame(ICanBus* bus, const CanFrame& f)
    {
        const dmq::LockGuard<dmq::Mutex> txLock(m_txBusMutex);
        if (m_closing.load(std::memory_order_acquire) || bus == nullptr) {
            return CAN_ERR_CLOSED;
        }
        const int rc = bus->SendFrame(f);
        if (rc == 0) {
            m_txFrames.store(m_txFrames.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        }
        return rc;
    }

    /// @return false if the bus rejected the Flow Control frame.
    bool SendFlowControl(ICanBus* bus, const IsoTpConfig& cfg, bool useFd, uint8_t fs)
    {
        CanFrame fc{};
        InitTxFrame(fc, cfg, useFd);
        fc.data[0] = static_cast<uint8_t>(PCI_FC | (fs & 0x0Fu));
        fc.data[1] = cfg.blockSize;
        fc.data[2] = cfg.stMin;
        FinalizeFrameLen(fc, 3u, cfg, useFd);
        return TransmitFrame(bus, fc) == 0;
    }

    void PrepareForFlowControl()
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        m_fcReady = false;
        m_fcWaiting = true;
#if defined(DMQ_HAS_SEMAPHORE)
        if (m_fcSem.has_value()) {
            while (m_fcSem->Wait(std::chrono::milliseconds(0))) {}
        }
#endif
    }

    void CancelFlowControlWait()
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        m_fcWaiting = false;
        m_fcReady = false;
    }

    /// A receive error found while Send() pumps the bus (under m_sendMutex):
    /// kept for Send() to report once the lock is released. Past
    /// MAX_SEND_PUMP_ERRORS the last slot holds the newest (all are counted).
    void DeferSendPumpError(CanError err)
    {
        if (m_sendPumpErrCount < MAX_SEND_PUMP_ERRORS)
            m_sendPumpErrs[m_sendPumpErrCount++] = err;
        else
            m_sendPumpErrs[MAX_SEND_PUMP_ERRORS - 1u] = err;
    }

    int WaitForFlowControl(ICanBus* bus, const IsoTpConfig& cfg, uint8_t& outBs, uint8_t& outStMin)
    {
        // Wider than maxWaitFrames (uint8_t): 255 must still end the wait
        uint32_t waitCount = 0u;

        for (;;) {
            const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(cfg.fcTimeoutMs);

            for (;;) {
                if (m_closing.load(std::memory_order_acquire)) {
                    return CAN_ERR_CLOSED;
                }

                // Check if FC already arrived (posted by Receive() or previous poll)
                {
                    const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
                    if (m_fcReady) {
                        const uint8_t fs = m_fcFs;
                        const uint8_t bs = m_fcBs;
                        const uint8_t st = m_fcStMin;
                        m_fcReady = false;

                        if (fs == FC_CTS) {
                            outBs = bs;
                            outStMin = st;
                            return 0;
                        }
                        if (fs == FC_OVFLW) {
                            return CAN_ERR_OVERFLOW;
                        }
                        if (fs == FC_WAIT) {
                            if (++waitCount > cfg.maxWaitFrames) {
                                return CAN_ERR_FC_TIMEOUT;
                            }
                            // Reset N_Bs timer and wait for next FC
                            break;
                        }
                        return CAN_ERR_BAD_FRAME;
                    }
                }

                const auto now = dmq::Clock::now();
                if (now >= deadline) {
                    return CAN_ERR_FC_TIMEOUT;
                }

                const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                const uint32_t rem = (remMs <= 0) ? 1u : static_cast<uint32_t>(remMs);
                const uint32_t sliceMs = (rem < POLL_SLICE_MS) ? rem : POLL_SLICE_MS;

                // A sender we hold with FC WAIT may go on once Receive() frees a slot
                ServiceDeferredFc(bus);

                // Reading goes on with the receive queue full: a First Frame is
                // then held with FC WAIT (PumpRxFrame()), so our own Flow Control
                // still gets through. Stopping instead stalled this Send() for the
                // whole FC timeout when it was Receive()'s own ACK.
                bool deferToRecv = m_recvActive.load(std::memory_order_acquire);
                if (!deferToRecv && !m_recvInAck.load(std::memory_order_acquire)) {
                    const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
                    if (m_recvSeen) {
                        const auto idleMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - m_lastRecvExit).count();
                        // Give an active Receive() loop time to re-enter between calls so
                        // Send() does not hijack RX polling from it.
                        if (idleMs < 5 || (m_cqCount > 0u && idleMs < 50)) {
                            deferToRecv = true;
                        }
                    }
                }

                if (deferToRecv) {
                    // A Receive() thread is actively polling the bus and will signal us
#if defined(DMQ_HAS_SEMAPHORE)
                    if (m_fcSem.has_value()) {
                        (void)m_fcSem->Wait(std::chrono::milliseconds(sliceMs));
                    } else {
                        dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
                    }
#else
                    dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
#endif
                } else {
                    // No Receive() thread is polling: this Send() reads the bus,
                    // and does Receive()'s N_Cr check for a reassembly it feeds
                    if (CheckCfTimeout()) {
                        IncRecvError();
                        DeferSendPumpError(CAN_ERR_CF_TIMEOUT);
                    }
                    CanFrame frame{};
                    int rrc = RECEIVE_NO_DATA;
                    bool pumped = true;
                    bool busErrFirst = false;
                    CanError pumpErr = static_cast<CanError>(0);
                    {
                        // Read and process under one lock (see Receive()). Never
                        // wait for it: a Receive() that came in since the check
                        // above holds it, reads our Flow Control and signals us.
                        // Waiting starved this Send() (see ServiceDeferredFc()).
                        if (!m_rxPollMutex.try_lock()) {
#if defined(DMQ_HAS_SEMAPHORE)
                            if (m_fcSem.has_value()) {
                                (void)m_fcSem->Wait(std::chrono::milliseconds(sliceMs));   // a timeout just loops
                            } else {
                                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
                            }
#else
                            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
#endif
                            continue;
                        }
                        const PollUnlock pollLock{ m_rxPollMutex };
                        if (m_closing.load(std::memory_order_acquire)) {
                            return CAN_ERR_CLOSED;
                        }
                        rrc = bus->RecvFrame(frame, sliceMs);
                        busErrFirst = NoteBusResultLocked(rrc);
                        CollectBusFaultsLocked(bus);
                        if (rrc == 0) {
                            pumped = PumpRxFrame(bus, frame, pumpErr);
                        }
                    }
                    if (rrc == 0) {
                        if (!pumped) {
                            IncRecvError();
                            DeferSendPumpError(pumpErr);
                        }
                    } else if (rrc < 0) {
                        if (m_closing.load(std::memory_order_acquire)) {
                            return CAN_ERR_CLOSED;
                        }
                        // Counted every time, reported once per run; the Flow
                        // Control wait goes on to its timeout
                        IncRecvError();
                        if (busErrFirst) {
                            DeferSendPumpError(CAN_ERR_BUS);
                        }
                        SleepAfterBusError(sliceMs);
                    }
                }
            }
        }
    }

    static void SleepStMin(uint8_t stMin)
    {
        if (stMin <= 0x7Fu) {
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(stMin));
        } else if (stMin >= 0xF1u && stMin <= 0xF9u) {
            const uint32_t us = static_cast<uint32_t>(stMin - 0xF0u) * 100u;
            dmq::ThisThread::sleep_for(std::chrono::microseconds(us));
        } else {
            // ISO 15765-2: reserved STmin values default to max (127 ms)
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(127));
        }
    }

    /// @brief Feed one received CAN frame into ISO-TP state machine.
    /// @return true if processed (including ignored foreign IDs or FC), false on protocol error.
    bool PumpRxFrame(ICanBus* bus, const CanFrame& frame, CanError& outErr)
    {
        bool sendFc = false;
        uint8_t fcStatus = FC_CTS;
        IsoTpConfig cfg{};
        bool useFd = false;

        {
            const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
            cfg = m_cfg;
            useFd = m_useFd;

            // Filter by configured RX CAN ID (safe on shared buses)
            if (frame.id != m_cfg.rxId || frame.isExtended != m_cfg.isExtended) {
                return true;
            }
            if (frame.len == 0u || frame.len > CanFrame::FD_MAX_LEN) {
                outErr = CAN_ERR_BAD_FRAME;
                return false;
            }

            m_rxFrames.store(m_rxFrames.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);

            const uint8_t pci = static_cast<uint8_t>(frame.data[0] & PCI_MASK);

            if (pci == PCI_FC) {
                if (frame.len < 3u) {
                    outErr = CAN_ERR_BAD_FRAME;
                    return false;
                }
                if (m_fcWaiting) {
                    m_fcFs = static_cast<uint8_t>(frame.data[0] & 0x0Fu);
                    m_fcBs = frame.data[1];
                    m_fcStMin = frame.data[2];
                    m_fcReady = true;
#if defined(DMQ_HAS_SEMAPHORE)
                    if (m_fcSem.has_value()) {
                        (void)m_fcSem->Signal();
                    }
#endif
                }
                return true;
            }

            if (pci == PCI_SF) {
                // Any new SF aborts an incomplete prior multi-frame reassembly
                NoteRxAbortLocked();
                ResetRxStateLocked();

                size_t sfLen = static_cast<size_t>(frame.data[0] & 0x0Fu);
                size_t dataOffset = 1u;
                if (sfLen == 0u) {
                    // ISO 15765-2:2016 CAN-FD extended SF (byte 1 holds 8-bit SF_DL)
                    if (frame.len < 2u) {
                        outErr = CAN_ERR_BAD_FRAME;
                        return false;
                    }
                    sfLen = frame.data[1];
                    dataOffset = 2u;
                    if (sfLen < 8u || (dataOffset + sfLen) > frame.len) {
                        outErr = CAN_ERR_BAD_FRAME;
                        return false;
                    }
                } else {
                    if ((dataOffset + sfLen) > frame.len) {
                        outErr = CAN_ERR_BAD_FRAME;
                        return false;
                    }
                }

                if (sfLen > MAX_FRAME_SIZE) {
                    outErr = CAN_ERR_OVERFLOW;
                    return false;
                }

                if (!PushCompletedLocked(frame.data + dataOffset, sfLen)) {
                    outErr = CAN_ERR_RX_QUEUE_FULL;
                    return false;
                }
                return true;
            }

            if (pci == PCI_FF) {
                // A new FF likewise aborts one in progress
                NoteRxAbortLocked();
                ResetRxStateLocked();

                if (frame.len < 3u) {
                    outErr = CAN_ERR_BAD_FRAME;
                    return false;
                }

                const size_t totalLen =
                    (static_cast<size_t>(frame.data[0] & 0x0Fu) << 8u) |
                    static_cast<size_t>(frame.data[1]);

                if (totalLen == 0u) {
                    // 32-bit extended FF (> 4095 B) exceeds 12-bit ISO-TP MaxPayload
                    sendFc = true;
                    fcStatus = FC_OVFLW;
                    outErr = CAN_ERR_OVERFLOW;
                } else if (totalLen > MAX_FRAME_SIZE) {
                    sendFc = true;
                    fcStatus = FC_OVFLW;
                    outErr = CAN_ERR_OVERFLOW;
                } else {
                    const size_t firstDataLen = static_cast<size_t>(frame.len - 2u);
                    if (firstDataLen == 0u || firstDataLen >= totalLen) {
                        outErr = CAN_ERR_BAD_FRAME;
                        return false;
                    }
                    const bool queueFull = (m_cqCount >= RxQueueDepth);
                    if (queueFull && m_cfg.maxWaitFrames == 0u) {
                        // No WAIT allowed: refuse the message (the sender gets
                        // CAN_ERR_OVERFLOW), counted as a queue drop
                        m_rxQueueDrops.store(m_rxQueueDrops.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                        sendFc = true;
                        fcStatus = FC_OVFLW;
                        outErr = CAN_ERR_RX_QUEUE_FULL;
                    } else {
                        std::memcpy(m_rxReasmBuf, frame.data + 2u, firstDataLen);
                        m_rxActive = true;
                        m_rxExpectedLen = totalLen;
                        m_rxReceived = firstDataLen;
                        m_rxNextSeq = 1u;
                        m_rxBlockCount = 0u;
                        m_rxLastCfTime = dmq::Clock::now();
                        sendFc = true;
                        fcStatus = FC_CTS;
                        if (queueFull) {
                            // No slot for the message yet: hold the sender with FC
                            // WAIT; ServiceDeferredFc() sends CTS once Receive()
                            // frees one, or WAIT again before the sender's N_Bs
                            m_rxNeedCts.store(true, std::memory_order_release);
                            m_rxWaitsSent = 1u;
                            m_rxLastWait = m_rxLastCfTime;
                            fcStatus = FC_WAIT;
                        }
                    }
                }
            } else if (pci == PCI_CF) {
                if (!m_rxActive || m_rxNeedCts.load(std::memory_order_relaxed)) {
                    // ISO 15765-2: a CF with no reassembly in progress (the rest
                    // of a message that already failed) is ignored, as is one sent
                    // while we hold the sender with FC WAIT
                    m_rxIgnored.store(m_rxIgnored.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                    return true;
                }

                const uint8_t seq = static_cast<uint8_t>(frame.data[0] & 0x0Fu);
                if (seq != m_rxNextSeq) {
                    ResetRxStateLocked();
                    outErr = CAN_ERR_SEQ_MISMATCH;
                    return false;
                }

                const size_t avail = static_cast<size_t>(frame.len - 1u);
                const size_t rem = m_rxExpectedLen - m_rxReceived;
                const size_t take = (rem < avail) ? rem : avail;
                if (take == 0u) {
                    ResetRxStateLocked();
                    outErr = CAN_ERR_BAD_FRAME;
                    return false;
                }

                std::memcpy(m_rxReasmBuf + m_rxReceived, frame.data + 1u, take);
                m_rxReceived += take;
                m_rxNextSeq = static_cast<uint8_t>((m_rxNextSeq + 1u) & 0x0Fu);
                m_rxLastCfTime = dmq::Clock::now();

                if (m_rxReceived >= m_rxExpectedLen) {
                    const bool queued = PushCompletedLocked(m_rxReasmBuf, m_rxExpectedLen);
                    ResetRxStateLocked();
                    if (!queued) {
                        outErr = CAN_ERR_RX_QUEUE_FULL;
                        return false;
                    }
                } else if (m_cfg.blockSize > 0u) {
                    ++m_rxBlockCount;
                    if (m_rxBlockCount >= m_cfg.blockSize) {
                        m_rxBlockCount = 0u;
                        sendFc = true;
                        fcStatus = FC_CTS;
                    }
                }
            } else {
                outErr = CAN_ERR_BAD_FRAME;
                return false;
            }
        }

        if (sendFc) {
            // A failed OVFLW is covered by the error already set: the sender
            // times out either way
            const bool fcSent = SendFlowControl(bus, cfg, useFd, fcStatus);
            if (fcStatus == FC_OVFLW) {
                return false;
            }
            if (!fcSent) {
                // The sender waits for this FC and will time out (N_Bs), so the
                // reassembly can't complete: end it now, or CheckCfTimeout()
                // would report the same failed transfer again as a CF timeout.
                {
                    const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
                    ResetRxStateLocked();
                }
                outErr = CAN_ERR_SEND_FAILED;
                return false;
            }
        }
        return true;
    }

    bool CheckCfTimeout()
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        if (!m_rxActive || m_rxNeedCts.load(std::memory_order_relaxed)) {
            // Held with FC WAIT: ServiceDeferredFc() times that out
            return false;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            dmq::Clock::now() - m_rxLastCfTime).count();
        if (elapsed >= static_cast<int64_t>(m_cfg.cfTimeoutMs)) {
            ResetRxStateLocked();
            return true;
        }
        return false;
    }

    /// @brief Queue a completed message for Receive(). Caller holds m_stateMutex.
    /// @return false (message dropped and counted) if the queue is full.
    bool PushCompletedLocked(const uint8_t* data, size_t len)
    {
        if (m_cqCount >= RxQueueDepth) {
            m_rxQueueDrops.store(m_rxQueueDrops.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
            return false;
        }
        const size_t slot = (m_cqHead + m_cqCount) % RxQueueDepth;
        std::memcpy(m_completedBuf[slot], data, len);
        m_completedLen[slot] = len;
        ++m_cqCount;
        return true;
    }

    bool TakeCompletedMessage(size_t& outLen)
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        if (m_cqCount == 0u) {
            return false;
        }
        std::memcpy(m_deliveredBuf, m_completedBuf[m_cqHead], m_completedLen[m_cqHead]);
        outLen = m_completedLen[m_cqHead];
        m_cqHead = (m_cqHead + 1u) % RxQueueDepth;
        --m_cqCount;
        return true;
    }

    /// A new SF/FF while a multi-frame message is half received: the partial
    /// message is lost (ISO 15765-2 N_UNEXP_PDU). Counted here, reported as
    /// CAN_ERR_RX_ABORTED by ReportDeferred() once the locks are released.
    void NoteRxAbortLocked()
    {
        if (m_rxActive)
            ++m_rxAbortsUnreported;
    }

    /// Report what was kept for after the locks: aborts NoteRxAbortLocked()
    /// counted, errors ServiceDeferredFc() found, and frames the bus driver lost
    /// (CollectBusFaultsLocked()). Outside every lock.
    void ReportDeferred()
    {
        uint32_t aborts = 0u;
        std::array<CanError, MAX_PENDING_ERRORS> errs{};
        size_t errCount = 0u;
        std::array<CanBusFault, MAX_BUS_FAULTS> faults{};
        std::array<uint32_t, MAX_BUS_FAULTS> logNum{};   // 0 = don't log
        size_t faultCount = 0u;
        {
            const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
            aborts = m_rxAbortsUnreported;
            m_rxAbortsUnreported = 0u;
            if (aborts > 0u)
                m_recvErrors.store(m_recvErrors.load(std::memory_order_relaxed) + aborts, std::memory_order_relaxed);
            errCount = m_pendingErrCount;
            for (size_t i = 0; i < errCount; ++i)
                errs[i] = m_pendingErrs[i];
            m_pendingErrCount = 0u;
            faultCount = m_busFaultCount;
            for (size_t i = 0; i < faultCount; ++i) {
                faults[i] = m_busFaults[i];
                // Can repeat while the bus is overloaded: log the first and every 100th
                ++m_busFaultLogs;
                if (m_busFaultLogs == 1u || m_busFaultLogs % 100u == 0u)
                    logNum[i] = m_busFaultLogs;
            }
            m_busFaultCount = 0u;
        }
        if (aborts > 0u)
            ReportRecvError(CAN_ERR_RX_ABORTED, static_cast<int>(aborts));
        for (size_t i = 0; i < errCount; ++i)
            ReportRecvError(errs[i]);
        for (size_t i = 0; i < faultCount; ++i) {
            const CanBusFault& f = faults[i];
            const char* name = (f.name != nullptr) ? f.name : "IsoTpTransport";
            if (logNum[i] != 0u)
                DMQ_LOG_WRN("IsoTpTransport", "%s lost %u received frame(s) (error %d, report %u)",
                            name, static_cast<unsigned>(f.count), f.code, static_cast<unsigned>(logNum[i]));
            dmq::ReportError(dmq::ErrorSource::TRANSPORT, f.code, static_cast<int>(f.count), 0, 0, name);
        }
    }

    /// Collect the bus driver's counted frame losses for ReportDeferred(). Caller
    /// holds m_rxPollMutex, right after RecvFrame() (the driver's one consumer).
    /// Merged by kind, so the list never fills.
    void CollectBusFaultsLocked(ICanBus* bus)
    {
        CanBusFault f{};
        // Bounded: a driver that keeps returning true can't hold the lock forever
        for (size_t n = 0; n < MAX_BUS_FAULTS && bus->TakeFault(f); ++n) {
            const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
            size_t i = 0;
            while (i < m_busFaultCount &&
                   (m_busFaults[i].code != f.code || m_busFaults[i].name != f.name))
                ++i;
            if (i < m_busFaultCount) {
                m_busFaults[i].count += f.count;
            } else if (m_busFaultCount < MAX_BUS_FAULTS) {
                m_busFaults[m_busFaultCount++] = f;
            } else {
                m_busFaults[MAX_BUS_FAULTS - 1u].count += f.count;   // still counted
            }
        }
    }

    /// Track RecvFrame() failures (caller holds m_rxPollMutex).
    /// @return true for the first failure of a run, the one to report.
    bool NoteBusResultLocked(int rrc)
    {
        if (rrc < 0) {
            const bool first = !m_busErrLatched;
            m_busErrLatched = true;
            return first;
        }
        m_busErrLatched = false;
        return false;
    }

    /// After a failed RecvFrame(): wait out the poll slice (at least 1 ms), so a
    /// bus that fails at once every call doesn't turn the caller's loop into a spin.
    void SleepAfterBusError(uint32_t sliceMs) const
    {
        const uint32_t ms = (sliceMs == 0u) ? POLL_SLICE_MS : sliceMs;
        dmq::ThisThread::sleep_for(std::chrono::milliseconds(ms));
    }

    /// An error found outside Send()/Receive()'s own error path: counted here,
    /// reported by ReportDeferred(). Caller holds m_stateMutex. Past
    /// MAX_PENDING_ERRORS the last slot holds the newest (all are counted).
    void DeferErrorLocked(CanError err)
    {
        m_recvErrors.store(m_recvErrors.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        if (m_pendingErrCount < MAX_PENDING_ERRORS)
            m_pendingErrs[m_pendingErrCount++] = err;
        else
            m_pendingErrs[MAX_PENDING_ERRORS - 1u] = err;
    }

    /// A First Frame held with FC WAIT (the receive queue was full): send CTS
    /// once Receive() has freed a slot, or WAIT again before the sender's N_Bs
    /// (half of our own fcTimeoutMs) runs out. After maxWaitFrames WAITs, give
    /// up with FC OVFLW: the sender gets CAN_ERR_OVERFLOW, we count a queue drop
    /// and report CAN_ERR_RX_QUEUE_FULL. Called with no poll or state lock held; takes
    /// m_rxPollMutex, as PumpRxFrame() runs under it, so a Flow Control from
    /// here and one from PumpRxFrame() (a First Frame's WAIT, a new message's
    /// FC) can't interleave or go out in the wrong order.
    ///
    /// Never waits for m_rxPollMutex: every holder is a loop that calls this
    /// itself on each pass (Receive(), or a Send() reading the bus in
    /// WaitForFlowControl()), so a busy lock means the CTS or WAIT goes out
    /// from there within one poll slice. A blocking lock starved a Send():
    /// Receive() holds the poll lock across each RecvFrame() slice and takes it
    /// again at once, and neither std::mutex nor a Windows SRW lock is fair, so
    /// the Send() waited for seconds with its own Flow Control already in, and
    /// the peer timed the message out (N_Cr) meanwhile (#115).
    void ServiceDeferredFc(ICanBus* bus)
    {
        // Nearly always nothing is held: skip the lock
        if (!m_rxNeedCts.load(std::memory_order_acquire)) {
            return;
        }
        if (!m_rxPollMutex.try_lock()) {
            return;   // the holder services it on its next pass
        }
        const PollUnlock pollLock{ m_rxPollMutex };
        uint8_t fs = FC_CTS;
        IsoTpConfig cfg{};
        bool useFd = false;
        {
            const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
            if (!m_rxActive || !m_rxNeedCts.load(std::memory_order_relaxed)) {
                return;
            }
            cfg = m_cfg;
            useFd = m_useFd;
            const auto now = dmq::Clock::now();
            if (m_cqCount < RxQueueDepth) {
                m_rxNeedCts.store(false, std::memory_order_release);
                m_rxLastCfTime = now;   // N_Cr runs from the CTS
                fs = FC_CTS;
            } else {
                const auto sinceWait = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - m_rxLastWait).count();
                // Within the sender's N_Bs (half our own), at least 1 ms apart
                const uint32_t waitPeriodMs = (m_cfg.fcTimeoutMs >= 2u) ? (m_cfg.fcTimeoutMs / 2u) : 1u;
                if (sinceWait < static_cast<int64_t>(waitPeriodMs)) {
                    return;
                }
                if (m_rxWaitsSent >= m_cfg.maxWaitFrames) {
                    ResetRxStateLocked();
                    m_rxQueueDrops.store(m_rxQueueDrops.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                    DeferErrorLocked(CAN_ERR_RX_QUEUE_FULL);
                    fs = FC_OVFLW;
                } else {
                    ++m_rxWaitsSent;
                    m_rxLastWait = now;
                    fs = FC_WAIT;
                }
            }
        }
        if (!SendFlowControl(bus, cfg, useFd, fs) && fs != FC_OVFLW) {
            // The sender waits for this FC and will time out: end the reassembly
            const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
            ResetRxStateLocked();
            DeferErrorLocked(CAN_ERR_SEND_FAILED);
        }
    }

    void ResetRxStateLocked()
    {
        m_rxActive = false;
        m_rxNeedCts.store(false, std::memory_order_release);
        m_rxWaitsSent = 0u;
        m_rxExpectedLen = 0u;
        m_rxReceived = 0u;
        m_rxNextSeq = 1u;
        m_rxBlockCount = 0u;
    }

    /// Create() and Close(): forget everything about the previous session,
    /// including what it hadn't reported yet. Caller holds every lock.
    void ResetSessionLocked()
    {
        ResetRxStateLocked();
        m_cqHead = 0u;
        m_cqCount = 0u;
        m_recvSeen = false;
        m_fcReady = false;
        m_fcWaiting = false;
        m_rxAbortsUnreported = 0u;
        m_pendingErrCount = 0u;
        m_busFaultCount = 0u;
        m_busErrLatched = false;
    }

    void IncSendError()
    {
        // Called under m_sendMutex (single writer): no atomic RMW needed
        m_sendErrors.store(m_sendErrors.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    }

    void IncRecvError()
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_stateMutex);
        m_recvErrors.store(m_recvErrors.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    }

    /// Outside every lock but the handler's. A handler that Send()s can find
    /// another error while it runs (Send() pumps the bus): that one reaches
    /// dmq::ReportError() but not the handler again (m_handlerMutex is recursive).
    void ReportRecvError(CanError err, int aux = 0)
    {
        dmq::ReportError(dmq::ErrorSource::TRANSPORT, static_cast<int>(err), aux, 0, 0, "IsoTpTransport");
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_handlerMutex);
        if (m_recvErrorHandler && !m_inHandler) {
            struct InHandler {
                bool& flag;
                explicit InHandler(bool& f) : flag(f) { flag = true; }
                ~InHandler() { flag = false; }
            } inHandler{ m_inHandler };
            m_recvErrorHandler(err);
        }
    }

    ICanBus*    m_bus = nullptr;
    IsoTpConfig m_cfg{};
    bool        m_useFd = false;
    uint8_t     m_maxFrameLen = CanFrame::CLASSIC_MAX_LEN;

    // RX reassembly state (guarded by m_stateMutex)
    bool           m_rxActive = false;
    /// First Frame held with FC WAIT (the queue was full). Written under
    /// m_stateMutex; atomic so ServiceDeferredFc() can skip its locks when clear.
    std::atomic<bool> m_rxNeedCts{ false };
    uint8_t        m_rxWaitsSent = 0u;    ///< FC WAITs sent for the held First Frame
    dmq::TimePoint m_rxLastWait{};
    size_t         m_rxExpectedLen = 0u;
    size_t         m_rxReceived = 0u;
    uint8_t        m_rxNextSeq = 1u;
    uint8_t        m_rxBlockCount = 0u;
    dmq::TimePoint m_rxLastCfTime{};

    // Completed messages awaiting Receive(): ring of RxQueueDepth (guarded by m_stateMutex)
    size_t         m_completedLen[RxQueueDepth]{};
    size_t         m_cqHead = 0u;
    size_t         m_cqCount = 0u;
    bool           m_recvSeen = false;
    dmq::TimePoint m_lastRecvExit{};

    // Flow Control mailbox for active Send() (guarded by m_stateMutex)
    bool    m_fcWaiting = false;
    bool    m_fcReady = false;
    uint8_t m_fcFs = FC_CTS;
    uint8_t m_fcBs = 0u;
    uint8_t m_fcStMin = 0u;
#if defined(DMQ_HAS_SEMAPHORE)
    std::optional<dmq::Semaphore> m_fcSem;
#endif

    // Transport hooks
    ITransport*        m_sendTransport = this;
    ITransportMonitor* m_transportMonitor = nullptr;
    dmq::UnicastDelegate<void(CanError)> m_recvErrorHandler;

    std::atomic<uint32_t> m_recvTimeoutMs{ static_cast<uint32_t>(dmq::CAN_RECV_TIMEOUT.count()) };
    std::atomic<bool>     m_closing{ false };
    std::atomic<bool>     m_recvActive{ false };
    std::atomic<bool>     m_recvInAck{ false };   ///< Receive() is sending its ACK: it isn't reading the bus
    std::atomic<uint32_t> m_txFrames{ 0u };
    std::atomic<uint32_t> m_rxFrames{ 0u };
    std::atomic<uint32_t> m_sendErrors{ 0u };
    std::atomic<uint32_t> m_recvErrors{ 0u };
    std::atomic<uint32_t> m_rxQueueDrops{ 0u };   ///< Written under m_stateMutex only
    std::atomic<uint32_t> m_rxIgnored{ 0u };      ///< Written under m_stateMutex only
    uint32_t m_rxAbortsUnreported = 0u;           ///< NoteRxAbortLocked() (guarded by m_stateMutex)
    std::array<CanError, MAX_PENDING_ERRORS> m_pendingErrs{};    ///< DeferErrorLocked() (guarded by m_stateMutex)
    size_t m_pendingErrCount = 0u;                               ///< (guarded by m_stateMutex)
    std::array<CanBusFault, MAX_BUS_FAULTS> m_busFaults{};       ///< CollectBusFaultsLocked() (guarded by m_stateMutex)
    size_t m_busFaultCount = 0u;                                 ///< (guarded by m_stateMutex)
    uint32_t m_busFaultLogs = 0u;                                ///< Bus losses reported, for the log's rate limit (guarded by m_stateMutex)
    bool m_busErrLatched = false;   ///< Last RecvFrame() failed: report the next failure only after a success (guarded by m_rxPollMutex)

    // Lock order DAG: m_sendMutex / m_recvMutex -> m_rxPollMutex -> m_stateMutex -> m_txBusMutex
    dmq::Mutex         m_sendMutex;
    dmq::Mutex         m_recvMutex;
    dmq::Mutex         m_rxPollMutex;
    mutable dmq::Mutex m_stateMutex;
    dmq::Mutex         m_txBusMutex;
    dmq::RecursiveMutex m_handlerMutex;   ///< Held while the error handler runs; recursive so it may Send()
    bool               m_inHandler = false;   ///< The error handler is running (guarded by m_handlerMutex)

    uint8_t m_txMsgBuf[MAX_FRAME_SIZE]{};     ///< Outbound DmqHeader + payload (guarded by m_sendMutex)
    std::array<CanError, MAX_SEND_PUMP_ERRORS> m_sendPumpErrs{};  ///< Deferred by Send() (guarded by m_sendMutex)
    size_t m_sendPumpErrCount = 0u;                               ///< (guarded by m_sendMutex)
    uint8_t m_rxReasmBuf[MAX_FRAME_SIZE]{};   ///< Active RX reassembly (guarded by m_stateMutex)
    uint8_t m_completedBuf[RxQueueDepth][MAX_FRAME_SIZE]{}; ///< Completed RX messages awaiting Receive() (guarded by m_stateMutex)
    uint8_t m_deliveredBuf[MAX_FRAME_SIZE]{}; ///< Last message handed to Receive()'s ByteReader (guarded by m_recvMutex)
};

} // namespace dmq::transport

#endif // DMQ_ISOTP_TRANSPORT_H
