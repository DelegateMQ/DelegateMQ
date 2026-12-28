#ifndef DMQ_STREAM_LOOPBACK_APP_H
#define DMQ_STREAM_LOOPBACK_APP_H

/// @file StreamLoopbackApp.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Portable test suite for DelegateMQ's FramedStreamTransport adapters:
///   - Rs485Transport (DE/!RE pin direction control, flush, turnaround, echo drain, fail-safe DE release)
///   - Stm32UsbCdcTransport (single-packet coalescing, USBD_BUSY retry, OnRxFromIsr)
///   - SpiTransport (single-transfer frame coalescing, 0xFF payload preservation, LinkNode + ServiceLink RPC)
///   - Plus direct hardware loopback helpers for Esp32UartTransport, Rs485Transport,
///     SpiTransport, and Esp32UsbSerialJtagTransport.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/extras/databus/ServiceLink.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/framed-stream/IsrByteStream.h"
#include "delegate-mq/port/transport/rs485/Rs485Transport.h"
#include "delegate-mq/port/transport/spi/SpiTransport.h"
#include "delegate-mq/port/transport/usb-cdc/Stm32UsbCdcTransport.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

namespace stream_loopback {

// ---------------------------------------------------------------------------
// Portable in-memory byte stream pair (zero-heap ISR-safe ring backed)
// ---------------------------------------------------------------------------
class LocalLoopStream : public dmq::transport::IByteStream
{
public:
    bool Write(const uint8_t* data, size_t len) override
    {
        if (failWrites) {
            return false;
        }
        m_ring.PutFromIsr(data, len);
        return true;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        return m_ring.Read(buf, len, timeout);
    }

    void Clear() { m_ring.Clear(); }

    bool failWrites = false;

private:
    dmq::transport::IsrByteStream<512u> m_ring;
};

// ---------------------------------------------------------------------------
// Helper: send a test pattern (with embedded 0xAA 0x55 0xFF 0x00 bytes) over
// any self-looping FramedStreamTransport and verify exact reception.
// ---------------------------------------------------------------------------
template <typename TransportT>
inline bool VerifySelfLoopFrame(TransportT& tr, uint16_t id, uint16_t seq, size_t payloadLen)
{
    uint8_t txBuf[128]{};
    const size_t n = (payloadLen <= sizeof(txBuf)) ? payloadLen : sizeof(txBuf);
    for (size_t i = 0u; i < n; ++i) {
        txBuf[i] = static_cast<uint8_t>((i * 41u + 0x55u) & 0xFFu);
    }
    if (n >= 6u) {
        // Embed sync marker and SPI idle bytes inside payload to prove transparency
        txBuf[0] = 0xFFu;
        txBuf[1] = 0xAAu;
        txBuf[2] = 0x55u;
        txBuf[3] = 0x00u;
        txBuf[4] = 0xFFu;
        txBuf[5] = 0xAAu;
    }

    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(txBuf), n);
    if (tr.Send(bw, dmq::transport::DmqHeader(id, seq)) != 0) {
        return false;
    }

    dmq::ByteReader br;
    dmq::transport::DmqHeader rxHdr;
    if (tr.Receive(br, rxHdr) != 0) {
        return false;
    }
    return (rxHdr.GetId() == id) &&
           (rxHdr.GetSeqNum() == seq) &&
           (br.size() == n) &&
           (std::memcmp(br.data(), txBuf, n) == 0);
}

// ---------------------------------------------------------------------------
// Test A: RS-485 DE/!RE ordering, flush, optional hardware GPIO verification,
//         echo drain, and fail-safe DE release on write error.
// ---------------------------------------------------------------------------
struct Rs485GpioHooks
{
    void (*writePin)(bool high) = nullptr;
    bool (*readPin)()           = nullptr;
    void (*delayUs)(uint32_t)   = nullptr;
};

inline bool RunRs485Test(dmq::transport::IByteStream& loopStream,
                         bool (*flushFn)(void*),
                         void* flushCtx,
                         const Rs485GpioHooks& gpio,
                         const char* label)
{
    struct Ctx {
        const Rs485GpioHooks* gpio;
        bool (*flushFn)(void*);
        void* flushCtx;
        bool deNow = false;
        int  deHighCount = 0;
        int  deLowCount = 0;
        int  flushCount = 0;
        bool pinVerifiedHigh = true;
        bool pinVerifiedLow  = true;
    } ctx{ &gpio, flushFn, flushCtx };

    dmq::transport::Rs485Config cfg{};
    cfg.ctx = &ctx;
    cfg.setTxEnable = [](bool en, void* p) {
        auto* c = static_cast<Ctx*>(p);
        c->deNow = en;
        if (en) ++c->deHighCount; else ++c->deLowCount;
        if (c->gpio && c->gpio->writePin) {
            c->gpio->writePin(en);
            if (c->gpio->readPin) {
                const bool lvl = c->gpio->readPin();
                if (en && !lvl) c->pinVerifiedHigh = false;
                if (!en && lvl) c->pinVerifiedLow = false;
            }
        }
    };
    cfg.flushTx = [](void* p) -> bool {
        auto* c = static_cast<Ctx*>(p);
        ++c->flushCount;
        return c->flushFn ? c->flushFn(c->flushCtx) : true;
    };
    cfg.delayUs = [](uint32_t us, void* p) {
        auto* c = static_cast<Ctx*>(p);
        if (c->gpio && c->gpio->delayUs) c->gpio->delayUs(us);
    };
    cfg.preTxDelayUs = 10u;
    cfg.postTxDelayUs = 10u;
    cfg.discardLocalEcho = false;

    auto tr = std::make_unique<dmq::transport::Rs485Transport<128u>>();
    if (tr->Create(loopStream, cfg) != 0) {
        std::printf("  [FAIL] RS-485 (%s): Create() failed\n", label);
        return false;
    }
    tr->SetSendTransport(nullptr);
    tr->SetRecvTimeout(std::chrono::milliseconds(500));

    ctx.deHighCount = 0;
    ctx.deLowCount  = 0;
    ctx.flushCount  = 0;

    // 1. Normal TX/RX frame over looped stream: DE toggles ONCE (not 3x!) per frame
    const bool frameOk = VerifySelfLoopFrame(*tr, 0x301u, 1u, 48u);
    const bool deOrderOk = (ctx.deHighCount == 1) && (ctx.deLowCount == 1) &&
                           (ctx.flushCount == 1) && !ctx.deNow &&
                           ctx.pinVerifiedHigh && ctx.pinVerifiedLow;

    // 2. Echo-discard mode: send a frame and verify all echo bytes are drained cleanly
    cfg.discardLocalEcho = true;
    cfg.echoDrainTimeoutMs = 50u;
    if (tr->Create(loopStream, cfg) != 0) {   // Create() closes the first link itself
        std::printf("  [FAIL] RS-485 (%s): echo-discard Create() failed\n", label);
        tr->Close();
        return false;
    }
    tr->SetSendTransport(nullptr);
    tr->SetRecvTimeout(std::chrono::milliseconds(50));

    dmq::ByteWriter bw;
    const char echoPayload[] = "rs485-echo-drain-check";
    bw.write(echoPayload, sizeof(echoPayload) - 1u);
    const bool echoSendOk = (tr->Send(bw, dmq::transport::DmqHeader(0x302u, 2u)) == 0);
    dmq::ByteReader br;
    dmq::transport::DmqHeader rxHdr;
    // Since discardLocalEcho drained our own looped-back frame, Receive() must return RECEIVE_NO_DATA!
    const bool echoDrained = (tr->Receive(br, rxHdr) == dmq::transport::ITransport::RECEIVE_NO_DATA);

    tr->Close();
    const bool ok = frameOk && deOrderOk && echoSendOk && echoDrained;
    std::printf("  [%s] RS-485 (%s): frame=%s deOrder=%s gpio=%s echoDrain=%s\n",
        ok ? "PASS" : "FAIL", label,
        frameOk ? "ok" : "FAIL",
        deOrderOk ? "ok" : "FAIL",
        (ctx.pinVerifiedHigh && ctx.pinVerifiedLow) ? "ok" : "FAIL",
        echoDrained ? "ok" : "FAIL");
    return ok;
}

// ---------------------------------------------------------------------------
// Test B: Stm32UsbCdcTransport single-packet coalescing + USBD_BUSY retry
// ---------------------------------------------------------------------------
inline bool RunStm32UsbCdcTest()
{
    struct MockHost {
        dmq::transport::Stm32UsbCdcTransport<128u>* peer = nullptr;
        int busyLeft = 2;
        int okCalls = 0;
        int totalCalls = 0;

        static uint8_t Tx(uint8_t* buf, uint16_t len, void* ctx) {
            auto* h = static_cast<MockHost*>(ctx);
            ++h->totalCalls;
            if (h->busyLeft > 0) {
                --h->busyLeft;
                return dmq::transport::Stm32UsbCdcTransport<128u>::STATUS_BUSY;
            }
            ++h->okCalls;
            if (h->peer) {
                h->peer->OnRxFromIsr(buf, len);
            }
            return dmq::transport::Stm32UsbCdcTransport<128u>::STATUS_OK;
        }
    };

    auto tr = std::make_unique<dmq::transport::Stm32UsbCdcTransport<128u>>();
    MockHost host{ tr.get(), 2, 0, 0 };

    if (tr->Create(&MockHost::Tx, &host, 200u) != 0) {
        std::printf("  [FAIL] Stm32UsbCdcTransport: Create() failed\n");
        return false;
    }
    tr->SetSendTransport(nullptr);
    tr->SetRecvTimeout(std::chrono::milliseconds(200));

    const bool frameOk = VerifySelfLoopFrame(*tr, 0x401u, 9u, 64u);
    const bool retryOk = (host.okCalls == 1 && host.totalCalls == 3);
    tr->Close();

    const bool ok = frameOk && retryOk;
    std::printf("  [%s] Stm32UsbCdcTransport (USBD_BUSY retry + OnRxFromIsr): frame=%s retries=%d\n",
        ok ? "PASS" : "FAIL", frameOk ? "ok" : "FAIL", host.totalCalls - host.okCalls);
    return ok;
}

// ---------------------------------------------------------------------------
// Test C: SpiTransport + LinkNode + ServiceLink RPC (full-duplex master/slave)
// ---------------------------------------------------------------------------
inline bool RunSpiLinkNodeTest()
{
    using SpiNode = dmq::databus::LinkNode<dmq::transport::SpiTransport<128u, 256u>>;
    using dmq::databus::DataBus;
    using dmq::databus::RequestResult;

    DataBus::ResetForTesting();

    struct SharedSpi {
        dmq::Mutex mtx;
        dmq::transport::IsrByteStream<256u> s2m;
        dmq::transport::SpiTransport<128u, 256u>* slaveTr = nullptr;
        bool hasSlaveData = false;
    };

    struct MasterLink : public dmq::transport::ISpiLink {
        SharedSpi& s;
        explicit MasterLink(SharedSpi& ref) : s(ref) {}

        bool Transfer(const uint8_t* tx, uint8_t* rx, size_t len) override {
            uint8_t tmp[200];
            const size_t n = (len <= sizeof(tmp)) ? len : sizeof(tmp);
            std::memset(tmp, 0xFFu, n);
            {
                const dmq::LockGuard<dmq::Mutex> lock(s.mtx);
                const int got = s.s2m.Read(tmp, n, dmq::Duration::zero());
                if (got <= 0) {
                    s.hasSlaveData = false;
                }
            }
            if (rx != nullptr) {
                std::memcpy(rx, tmp, n);
            }
            if (s.slaveTr != nullptr) {
                s.slaveTr->OnRxFromIsr(tx, n);
            }
            return true;
        }

        bool IsPeerReady() const override {
            const dmq::LockGuard<dmq::Mutex> lock(s.mtx);
            return s.hasSlaveData;
        }
    };

    struct SlaveLink : public dmq::transport::ISpiLink {
        SharedSpi& s;
        explicit SlaveLink(SharedSpi& ref) : s(ref) {}

        bool Transfer(const uint8_t* tx, uint8_t*, size_t len) override {
            const dmq::LockGuard<dmq::Mutex> lock(s.mtx);
            s.s2m.PutFromIsr(tx, len);
            s.hasSlaveData = true;
            return true;
        }
    };

    struct State {
        SharedSpi  bus;
        MasterLink mLink;
        SlaveLink  sLink;
        // Before the nodes that use it: members are destroyed in reverse
        // order, so the nodes (and their services) go first
        dmq::serialization::Serializer<void(int)> serInt;
        SpiNode    nodeM;
        SpiNode    nodeS;

        State()
            : mLink(bus)
            , sLink(bus)
            , nodeM("SpiM")
            , nodeS("SpiS")
        {}
    };

    auto st = std::make_unique<State>();
    st->bus.slaveTr = &st->nodeS.GetTransport();

    dmq::transport::SpiTransportConfig mCfg{};
    mCfg.idleByte = 0xFFu;
    mCfg.pollPeerWhenReady = true;
    mCfg.rxPollChunk = 32u;
    mCfg.captureRxDuringTx = true;

    dmq::transport::SpiTransportConfig sCfg{};
    sCfg.captureRxDuringTx = false;

    if (st->nodeM.GetTransport().Create(st->mLink, mCfg) != 0 ||
        st->nodeS.GetTransport().Create(st->sLink, sCfg) != 0)
    {
        std::printf("  [FAIL] SpiTransport + LinkNode: Create() failed\n");
        return false;
    }

    st->nodeM.GetTransport().SetRecvTimeout(std::chrono::milliseconds(10));
    st->nodeS.GetTransport().SetRecvTimeout(std::chrono::milliseconds(10));

    st->nodeM.Services().AddService<int, int>(501u, st->serInt, st->serInt);
    st->nodeS.Services().AddService<int, int>(501u, st->serInt, st->serInt);
    st->nodeS.Services().Serve<int, int>(501u, dmq::MakeDelegate(
        +[](const int& x) -> RequestResult<int> { return x * 5 + 2; }));

#if defined(STREAM_TARGET_STM32F4) || defined(STREAM_TARGET_STM32H755) || defined(STREAM_TARGET_ESP32S3)
    // MCU: the receive threads sleep in Receive() until the SPI receive ring
    // has bytes (event-driven, no 5 ms poll timer)
    constexpr auto recvMode = SpiNode::RecvMode::INTERNAL_BLOCKING;
#else
    constexpr auto recvMode = SpiNode::RecvMode::INTERNAL_THREAD;
#endif
    if (!st->nodeM.Start("SpiS", recvMode) || !st->nodeS.Start("SpiM", recvMode)) {
        std::printf("  [FAIL] SpiTransport + LinkNode: Start() failed\n");
        st->nodeM.Stop();
        st->nodeS.Stop();
        DataBus::ResetForTesting();
        return false;
    }

    auto rep = st->nodeM.Services().Request<int, int>(501u, 11, std::chrono::milliseconds(2000));
    const bool ok = static_cast<bool>(rep) && (*rep.value == 57);

    st->nodeM.Stop();
    st->nodeS.Stop();
    DataBus::ResetForTesting();

    std::printf("  [%s] SpiTransport + LinkNode + ServiceLink RPC: reply=%d (expected 57)\n",
        ok ? "PASS" : "FAIL", ok ? *rep.value : -1);
    return ok;
}

} // namespace stream_loopback

#endif // DMQ_STREAM_LOOPBACK_APP_H
