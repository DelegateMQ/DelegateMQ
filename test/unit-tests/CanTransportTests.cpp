/// @file CanTransportTests.cpp
/// @brief Zero-hardware unit tests for CAN / ISO 15765-2 (`IsoTpTransport`):
///   - Classic CAN (8 B) & CAN-FD (64 B) Single Frame (`SF`) and Multi-Frame (`FF`/`CF`/`FC`)
///   - Block size (`BS`) pacing, `STmin`, `FC WAIT`, `FC OVFLW`, and 4-bit sequence rollover (15 -> 0)
///   - Shared bus filtering (foreign CAN IDs ignored)
///   - Fault recovery: dropped/reordered `CF` (`CAN_ERR_SEQ_MISMATCH`), stalled sender (`CAN_ERR_CF_TIMEOUT`),
///     missing `FC` (`CAN_ERR_FC_TIMEOUT`), oversized `FF` (`CAN_ERR_OVERFLOW`)
///   - Simultaneous full-duplex multi-frame bursts across threads
///   - End-to-end `LinkNode<IsoTpTransport<>>` + `DataBus` + `ServiceLink` (Classic CAN & CAN-FD)

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/transport/can/IsoTpTransport.h"
#include "delegate-mq/port/transport/can/CanLoopbackDemux.h"

#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
#include "delegate-mq/extras/databus/LinkNode.h"
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

using namespace dmq;
using namespace dmq::transport;
using namespace std::chrono_literals;

namespace {

/// @brief In-memory paired CAN bus with optional fault injection (zero hardware).
struct MockCanNetwork
{
    struct Endpoint : public ICanBus
    {
        MockCanNetwork* net = nullptr;
        int             side = 0; // 0 = A, 1 = B

        int SendFrame(const CanFrame& frame) override
        {
            return net->SendFrom(side, frame);
        }

        int RecvFrame(CanFrame& frame, uint32_t timeoutMs) override
        {
            return net->RecvAt(side, frame, timeoutMs);
        }

        uint8_t MaxFrameLen() const override
        {
            return net->maxFrameLen;
        }
    };

    explicit MockCanNetwork(uint8_t maxLen = CanFrame::CLASSIC_MAX_LEN)
        : maxFrameLen(maxLen)
    {
        busA.net = this;
        busA.side = 0;
        busB.net = this;
        busB.side = 1;
    }

    int SendFrom(int fromSide, const CanFrame& frame)
    {
        // Optional hook: the controller refuses the frame (SendFrame() fails)
        if (failSend && failSend(fromSide)) {
            return -1;
        }
        // Optional hook to drop, mutate, or inspect frames before delivery
        CanFrame out = frame;
        if (onFrame) {
            if (!onFrame(fromSide, out)) {
                return 0; // simulated drop on the wire
            }
        }

        const int dst = 1 - fromSide;
        {
            std::lock_guard<std::mutex> lock(mtx[dst]);
            queues[dst].push_back(out);
        }
        cv[dst].notify_all();
        return 0;
    }

    /// Directly inject a raw frame into side's RX queue (0 = A, 1 = B).
    void InjectTo(int dstSide, const CanFrame& frame)
    {
        {
            std::lock_guard<std::mutex> lock(mtx[dstSide]);
            queues[dstSide].push_back(frame);
        }
        cv[dstSide].notify_all();
    }

    int RecvAt(int side, CanFrame& frame, uint32_t timeoutMs)
    {
        std::unique_lock<std::mutex> lock(mtx[side]);
        if (queues[side].empty()) {
            if (timeoutMs == 0u) {
                return ITransport::RECEIVE_NO_DATA;
            }
            const bool got = cv[side].wait_for(
                lock,
                std::chrono::milliseconds(timeoutMs),
                [&] { return !queues[side].empty(); });
            if (!got) {
                return ITransport::RECEIVE_NO_DATA;
            }
        }
        frame = queues[side].front();
        queues[side].pop_front();
        return 0;
    }

    uint8_t maxFrameLen = CanFrame::CLASSIC_MAX_LEN;
    Endpoint busA;
    Endpoint busB;

    std::mutex mtx[2];
    std::condition_variable cv[2];
    std::deque<CanFrame> queues[2];

    /// Optional interceptor: return false to drop frame, or mutate `frame` in place.
    std::function<bool(int fromSide, CanFrame& frame)> onFrame;

    /// Optional: return true to make SendFrame() from that side fail (controller error).
    std::function<bool(int fromSide)> failSend;
};

static IsoTpConfig MakeCfg(uint32_t txId, uint32_t rxId, bool useFd, uint8_t bs = 8u)
{
    IsoTpConfig cfg{};
    cfg.txId = txId;
    cfg.rxId = rxId;
    cfg.useFd = useFd;
    cfg.blockSize = bs;
    cfg.stMin = 0u;
    cfg.fcTimeoutMs = 500u;
    cfg.cfTimeoutMs = 300u;
    return cfg;
}

static std::vector<uint8_t> MakePattern(size_t len, uint8_t seed = 0x31u)
{
    std::vector<uint8_t> buf(len);
    for (size_t i = 0; i < len; ++i) {
        buf[i] = static_cast<uint8_t>((seed + i * 13u) & 0xFFu);
    }
    return buf;
}

// ---------------------------------------------------------------------------
// Test 1: Classic CAN (8 B) multi-frame segmentation, seq rollover (15 -> 0),
//         and Block Size (BS) flow control
// ---------------------------------------------------------------------------
static void TestClassicCanMultiFrame()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<512> a, b;

    // Disable DMQ ACKs here so we test pure ISO-TP frame counts deterministically
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);

    // Use BS=4 so a 200-byte payload (~29 CFs) exercises multiple FC blocks AND seq rollover past 15 -> 0
    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x100u, 0x101u, false, /*bs=*/4u)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x101u, 0x100u, false, /*bs=*/4u)) == 0);
    a.SetRecvTimeout(500ms);
    b.SetRecvTimeout(500ms);

    const auto payload = MakePattern(200u, 0xA5u);

    std::atomic<int> sendRc{ -99 };
    std::thread sender([&] {
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(payload.data()), payload.size());
        DmqHeader hdr(42u, 7u);
        sendRc = a.Send(bw, hdr);
    });

    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == 0);
    sender.join();

    DMQ_ASSERT_TRUE(sendRc == 0);
    DMQ_ASSERT_TRUE(rh.GetId() == 42u);
    DMQ_ASSERT_TRUE(rh.GetSeqNum() == 7u);
    DMQ_ASSERT_TRUE(br.size() == payload.size());
    DMQ_ASSERT_TRUE(std::memcmp(br.data(), payload.data(), payload.size()) == 0);

    // Total 210 B = 6 B in FF + 204 B across ceil(204/7) = 30 CFs -> 31 TX frames from A
    DMQ_ASSERT_TRUE(a.GetTxFrameCount() == 31u);
    // B sent 1 initial FC + floor((30 - 1) / 4) = 7 mid-block FCs = 8 FC frames
    DMQ_ASSERT_TRUE(b.GetTxFrameCount() == 8u);

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 2: CAN-FD (64 B) Single Frame fast path (no FC needed) + DLC rounding
// ---------------------------------------------------------------------------
static void TestCanFdSingleFrame()
{
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<512> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);

    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x200u, 0x201u, true)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x201u, 0x200u, true)) == 0);

    std::vector<uint8_t> observedLens;
    net.onFrame = [&](int fromSide, CanFrame& f) {
        if (fromSide == 0) {
            observedLens.push_back(f.len);
            DMQ_ASSERT_TRUE(f.isFd);
        }
        return true;
    };

    // 1) Empty payload (10 B DmqHeader -> 2 + 10 = 12 B CAN-FD SF)
    {
        dmq::ByteWriter empty;
        DMQ_ASSERT_TRUE(a.Send(empty, DmqHeader(1u, 10u)) == 0);

        dmq::ByteReader br;
        DmqHeader rh;
        DMQ_ASSERT_TRUE(b.Receive(br, rh) == 0);
        DMQ_ASSERT_TRUE(rh.GetId() == 1u);
        DMQ_ASSERT_TRUE(rh.GetSeqNum() == 10u);
        DMQ_ASSERT_TRUE(br.size() == 0u);
    }

    // 2) 52 B payload (max CAN-FD SF: 2 B PCI + 10 B DmqHeader + 52 B = 64 B)
    {
        const auto payload = MakePattern(52u, 0x11u);
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(payload.data()), payload.size());
        DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(2u, 11u)) == 0);

        dmq::ByteReader br;
        DmqHeader rh;
        DMQ_ASSERT_TRUE(b.Receive(br, rh) == 0);
        DMQ_ASSERT_TRUE(rh.GetId() == 2u);
        DMQ_ASSERT_TRUE(br.size() == 52u);
        DMQ_ASSERT_TRUE(std::memcmp(br.data(), payload.data(), 52u) == 0);
    }

    DMQ_ASSERT_TRUE(observedLens.size() == 2u);
    DMQ_ASSERT_TRUE(observedLens[0] == 12u);
    DMQ_ASSERT_TRUE(observedLens[1] == 64u);
    DMQ_ASSERT_TRUE(b.GetTxFrameCount() == 0u); // Zero FC frames needed for SF!

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 3: CAN-FD (64 B) Multi-Frame with BS=2 and 500-byte payload
// ---------------------------------------------------------------------------
static void TestCanFdMultiFrame()
{
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<1024> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);

    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x300u, 0x301u, true, /*bs=*/2u)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x301u, 0x300u, true, /*bs=*/2u)) == 0);
    b.SetRecvTimeout(500ms);

    const auto payload = MakePattern(500u, 0x5Au);

    std::atomic<int> sendRc{ -99 };
    std::thread sender([&] {
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(payload.data()), payload.size());
        sendRc = a.Send(bw, DmqHeader(99u, 123u));
    });

    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == 0);
    sender.join();

    DMQ_ASSERT_TRUE(sendRc == 0);
    DMQ_ASSERT_TRUE(rh.GetId() == 99u);
    DMQ_ASSERT_TRUE(rh.GetSeqNum() == 123u);
    DMQ_ASSERT_TRUE(br.size() == payload.size());
    DMQ_ASSERT_TRUE(std::memcmp(br.data(), payload.data(), payload.size()) == 0);

    // 510 B total = 62 B in FF + 448 B across ceil(448/63) = 8 CFs -> 9 TX frames
    DMQ_ASSERT_TRUE(a.GetTxFrameCount() == 9u);
    // BS=2 -> 1 initial FC + 3 mid-block FCs (after CF 2, 4, 6) = 4 FC frames
    DMQ_ASSERT_TRUE(b.GetTxFrameCount() == 4u);

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 4: Shared bus filtering (foreign standard & extended CAN IDs ignored)
// ---------------------------------------------------------------------------
static void TestSharedBusFiltering()
{
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<256> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);

    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x120u, 0x121u, true)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x121u, 0x120u, true)) == 0);
    b.SetRecvTimeout(200ms);

    // Inject unrelated frames (wrong ID and wrong extended flag) before real message
    CanFrame foreign1{};
    foreign1.id = 0x7DFu; // OBD-II broadcast
    foreign1.len = 8u;
    foreign1.data[0] = 0x02u;
    net.InjectTo(1, foreign1);

    CanFrame foreign2{};
    foreign2.id = 0x120u;
    foreign2.isExtended = true; // same numeric ID, but extended!
    foreign2.len = 8u;
    net.InjectTo(1, foreign2);

    const auto payload = MakePattern(24u, 0x22u);
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(5u, 1u)) == 0);

    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == 0);
    DMQ_ASSERT_TRUE(rh.GetId() == 5u);
    DMQ_ASSERT_TRUE(br.size() == 24u);
    DMQ_ASSERT_TRUE(std::memcmp(br.data(), payload.data(), 24u) == 0);
    DMQ_ASSERT_TRUE(b.GetRecvErrorCount() == 0u);

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 5: FC WAIT pacing (succeeds within limit, fails when N_WFTmax exceeded)
// ---------------------------------------------------------------------------
static void TestFlowControlWait()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<256> a;
    a.SetSendTransport(nullptr);

    auto cfg = MakeCfg(0x400u, 0x401u, false);
    cfg.maxWaitFrames = 2u;
    cfg.fcTimeoutMs = 300u;
    DMQ_ASSERT_TRUE(a.Create(net.busA, cfg) == 0);

    // Responder thread sends 2 WAITs then CTS for first send, then 3 WAITs for second send
    std::atomic<int> phase{ 1 };
    std::thread responder([&] {
        // Phase 1: expect FF, send WAIT, WAIT, CTS, then drain CFs
        CanFrame f{};
        DMQ_ASSERT_TRUE(net.busB.RecvFrame(f, 500u) == 0);
        DMQ_ASSERT_TRUE((f.data[0] & 0xF0u) == 0x10u);

        CanFrame fc{};
        fc.id = 0x401u;
        fc.len = 8u;
        fc.data[0] = 0x31u; // FC WAIT
        net.busB.SendFrame(fc);
        net.busB.SendFrame(fc);
        fc.data[0] = 0x30u; // FC CTS
        fc.data[1] = 0u;
        fc.data[2] = 0u;
        net.busB.SendFrame(fc);

        // Drain 2 CFs for 20 B total (6 + 7 + 7)
        DMQ_ASSERT_TRUE(net.busB.RecvFrame(f, 500u) == 0);
        DMQ_ASSERT_TRUE(net.busB.RecvFrame(f, 500u) == 0);

        // Phase 2: expect FF, send 3 WAITs (> maxWaitFrames=2) -> sender must abort
        phase = 2;
        DMQ_ASSERT_TRUE(net.busB.RecvFrame(f, 500u) == 0);
        fc.data[0] = 0x31u; // FC WAIT
        net.busB.SendFrame(fc);
        net.busB.SendFrame(fc);
        net.busB.SendFrame(fc);
    });

    const auto payload = MakePattern(10u, 0x33u); // 20 B total
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(payload.data()), payload.size());

    DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(1u, 1u)) == 0);
    DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(1u, 2u)) == CAN_ERR_FC_TIMEOUT);

    responder.join();
    a.Close();
}

// ---------------------------------------------------------------------------
// Test 6: Oversized incoming FF -> receiver replies FC OVFLW, both sides report
//         CAN_ERR_OVERFLOW and recover cleanly for the next valid message
// ---------------------------------------------------------------------------
static void TestOverflowAndRecovery()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<512> bigSender;
    IsoTpTransport<64>  smallReceiver;
    bigSender.SetSendTransport(nullptr);
    smallReceiver.SetSendTransport(nullptr);

    DMQ_ASSERT_TRUE(bigSender.Create(net.busA, MakeCfg(0x500u, 0x501u, false)) == 0);
    DMQ_ASSERT_TRUE(smallReceiver.Create(net.busB, MakeCfg(0x501u, 0x500u, false)) == 0);
    smallReceiver.SetRecvTimeout(500ms);

    std::atomic<int> reportedErr{ 0 };
    smallReceiver.SetRecvErrorHandler(MakeDelegate([&](CanError e) {
        reportedErr = static_cast<int>(e);
    }));

    // 1) Send 120 B payload to a receiver whose MaxPayload is 64 B -> CAN_ERR_OVERFLOW
    std::atomic<int> sendRc{ 0 };
    std::thread tSend([&] {
        const auto big = MakePattern(120u, 0x77u);
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(big.data()), big.size());
        sendRc = bigSender.Send(bw, DmqHeader(10u, 1u));
    });

    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(smallReceiver.Receive(br, rh) == CAN_ERR_OVERFLOW);
    tSend.join();

    DMQ_ASSERT_TRUE(sendRc == CAN_ERR_OVERFLOW);
    DMQ_ASSERT_TRUE(reportedErr == static_cast<int>(CAN_ERR_OVERFLOW));

    // 2) Next message fits (32 B) -> succeeds cleanly!
    std::thread tSend2([&] {
        const auto ok = MakePattern(32u, 0x88u);
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(ok.data()), ok.size());
        sendRc = bigSender.Send(bw, DmqHeader(10u, 2u));
    });

    DMQ_ASSERT_TRUE(smallReceiver.Receive(br, rh) == 0);
    tSend2.join();
    DMQ_ASSERT_TRUE(sendRc == 0);
    DMQ_ASSERT_TRUE(rh.GetSeqNum() == 2u);
    DMQ_ASSERT_TRUE(br.size() == 32u);

    bigSender.Close();
    smallReceiver.Close();
}

// ---------------------------------------------------------------------------
// Test 7: Dropped Consecutive Frame -> CAN_ERR_SEQ_MISMATCH + clean recovery
// ---------------------------------------------------------------------------
static void TestDroppedCfAndRecovery()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<256> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);

    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x600u, 0x601u, false, /*bs=*/0u)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x601u, 0x600u, false, /*bs=*/0u)) == 0);
    b.SetRecvTimeout(500ms);

    // Drop the 2nd CF (seq=2) of the first message only
    std::atomic<bool> droppedOnce{ false };
    net.onFrame = [&](int fromSide, CanFrame& f) {
        if (fromSide == 0 && !droppedOnce.load() && f.data[0] == 0x22u) {
            droppedOnce = true;
            return false;
        }
        return true;
    };

    const auto p1 = MakePattern(40u, 0x44u);
    std::thread t1([&] {
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(p1.data()), p1.size());
        (void)a.Send(bw, DmqHeader(7u, 1u));
    });

    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == CAN_ERR_SEQ_MISMATCH);
    t1.join();

    // Drain any trailing CFs from the aborted message, then send a fresh valid message
    b.SetRecvTimeout(20ms);
    while (b.Receive(br, rh) != ITransport::RECEIVE_NO_DATA) {}
    b.SetRecvTimeout(500ms);

    const auto p2 = MakePattern(30u, 0x99u);
    std::atomic<int> rc2{ -99 };
    std::thread t2([&] {
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(p2.data()), p2.size());
        rc2 = a.Send(bw, DmqHeader(7u, 2u));
    });

    DMQ_ASSERT_TRUE(b.Receive(br, rh) == 0);
    t2.join();
    DMQ_ASSERT_TRUE(rc2 == 0);
    DMQ_ASSERT_TRUE(rh.GetSeqNum() == 2u);
    DMQ_ASSERT_TRUE(br.size() == p2.size());
    DMQ_ASSERT_TRUE(std::memcmp(br.data(), p2.data(), p2.size()) == 0);

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 8: N_Cr stalled sender timeout -> receiver aborts with CAN_ERR_CF_TIMEOUT
// ---------------------------------------------------------------------------
static void TestCfTimeout()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<256> b;
    b.SetSendTransport(nullptr);

    auto cfg = MakeCfg(0x701u, 0x700u, false);
    cfg.cfTimeoutMs = 40u;
    DMQ_ASSERT_TRUE(b.Create(net.busB, cfg) == 0);
    b.SetRecvTimeout(200ms);

    // Inject a valid FF promising 40 bytes, then never send any CFs
    CanFrame ff{};
    ff.id = 0x700u;
    ff.len = 8u;
    ff.data[0] = 0x10u;
    ff.data[1] = 40u;
    net.InjectTo(1, ff);

    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == CAN_ERR_CF_TIMEOUT);

    // Verify B did transmit the FC CTS in response to FF
    CanFrame fc{};
    DMQ_ASSERT_TRUE(net.busA.RecvFrame(fc, 50u) == 0);
    DMQ_ASSERT_TRUE((fc.data[0] & 0xF0u) == 0x30u);
    DMQ_ASSERT_TRUE((fc.data[0] & 0x0Fu) == 0x00u);

    b.Close();
}

// ---------------------------------------------------------------------------
// Test 8b: The receiver's Flow Control send fails -> CAN_ERR_SEND_FAILED once,
//          and the abandoned reassembly is not reported again as a CF timeout
// ---------------------------------------------------------------------------
static void TestFlowControlSendFailed()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<256> b;
    b.SetSendTransport(nullptr);

    auto cfg = MakeCfg(0x711u, 0x710u, false);
    cfg.cfTimeoutMs = 40u;
    DMQ_ASSERT_TRUE(b.Create(net.busB, cfg) == 0);
    b.SetRecvTimeout(200ms);

    std::atomic<int> errors{ 0 };
    std::atomic<int> cfTimeouts{ 0 };
    b.SetRecvErrorHandler(MakeDelegate([&](CanError e) {
        errors++;
        if (e == CAN_ERR_CF_TIMEOUT) cfTimeouts++;
    }));

    net.failSend = [](int fromSide) { return fromSide == 1; };   // B's FC can't be sent

    // A valid FF promising 40 bytes: B must answer with FC CTS, which fails
    CanFrame ff{};
    ff.id = 0x710u;
    ff.len = 8u;
    ff.data[0] = 0x10u;
    ff.data[1] = 40u;
    net.InjectTo(1, ff);

    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == CAN_ERR_SEND_FAILED);

    // Wait well past cfTimeoutMs (40 ms): the failed transfer must be over,
    // not reported a second time as CAN_ERR_CF_TIMEOUT
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(cfTimeouts == 0);
    DMQ_ASSERT_TRUE(errors == 1);

    b.Close();
}

// ---------------------------------------------------------------------------
// Test 9: Simultaneous full-duplex multi-frame bursts in both directions
// ---------------------------------------------------------------------------
static void TestFullDuplexConcurrent()
{
    for (int mode = 0; mode < 2; ++mode) {
        const bool useFd = (mode == 1);
        MockCanNetwork net(useFd ? CanFrame::FD_MAX_LEN : CanFrame::CLASSIC_MAX_LEN);
        IsoTpTransport<512> a, b;
        a.SetSendTransport(nullptr);
        b.SetSendTransport(nullptr);

        DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x110u, 0x111u, useFd, 4u)) == 0);
        DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x111u, 0x110u, useFd, 4u)) == 0);
        a.SetRecvTimeout(50ms);
        b.SetRecvTimeout(50ms);

        constexpr int kCount = 15;
        std::atomic<int> aRecv{ 0 }, bRecv{ 0 };
        std::atomic<bool> stop{ false };
        // A lost message must fail the test, not hang it: the receive loops
        // give up 5 s after the senders finish
        std::atomic<int64_t> giveUpAt{ INT64_MAX };
        auto nowMs = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        };

        std::thread aRx([&] {
            while ((!stop.load() || aRecv.load() < kCount) && nowMs() < giveUpAt.load()) {
                dmq::ByteReader br;
                DmqHeader rh;
                if (a.Receive(br, rh) == 0) {
                    const auto expected = MakePattern(120u, static_cast<uint8_t>(rh.GetSeqNum()));
                    DMQ_ASSERT_TRUE(br.size() == expected.size());
                    DMQ_ASSERT_TRUE(std::memcmp(br.data(), expected.data(), expected.size()) == 0);
                    ++aRecv;
                }
            }
        });

        std::thread bRx([&] {
            while ((!stop.load() || bRecv.load() < kCount) && nowMs() < giveUpAt.load()) {
                dmq::ByteReader br;
                DmqHeader rh;
                if (b.Receive(br, rh) == 0) {
                    const auto expected = MakePattern(140u, static_cast<uint8_t>(rh.GetSeqNum()));
                    DMQ_ASSERT_TRUE(br.size() == expected.size());
                    DMQ_ASSERT_TRUE(std::memcmp(br.data(), expected.data(), expected.size()) == 0);
                    ++bRecv;
                }
            }
        });

        std::thread aTx([&] {
            for (int i = 1; i <= kCount; ++i) {
                const auto p = MakePattern(140u, static_cast<uint8_t>(i));
                dmq::ByteWriter bw;
                bw.write(reinterpret_cast<const char*>(p.data()), p.size());
                DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(10u, static_cast<uint16_t>(i))) == 0);
            }
        });

        std::thread bTx([&] {
            for (int i = 1; i <= kCount; ++i) {
                const auto p = MakePattern(120u, static_cast<uint8_t>(i));
                dmq::ByteWriter bw;
                bw.write(reinterpret_cast<const char*>(p.data()), p.size());
                DMQ_ASSERT_TRUE(b.Send(bw, DmqHeader(20u, static_cast<uint16_t>(i))) == 0);
            }
        });

        aTx.join();
        bTx.join();
        giveUpAt = nowMs() + 5000;
        stop = true;
        aRx.join();
        bRx.join();

        DMQ_ASSERT_TRUE(aRecv.load() == kCount);
        DMQ_ASSERT_TRUE(bRecv.load() == kCount);

        a.Close();
        b.Close();
    }
}

// ---------------------------------------------------------------------------
// Test 9b: Receive queue. A Send() waiting for Flow Control reads the bus
//          when no Receive() is, and completes incoming messages into a queue
//          of DMQ_CAN_RX_QUEUE_DEPTH. It used to hold one: a second message
//          overwrote the first, unreported (found by Test 9 under load).
//          Now Send() stops reading at a full queue (its FC then times out,
//          reported), and every queued message still reaches Receive().
// ---------------------------------------------------------------------------
static void TestRxQueueNoSilentDrop()
{
    // CAN-FD: B's small messages are Single Frames; A's 110-byte one is multi-frame
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<256> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x120u, 0x121u, true)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x121u, 0x120u, true)) == 0);
    a.SetRecvTimeout(50ms);
    b.SetRecvTimeout(50ms);

    // Three single-frame messages from B wait on A's bus before A sends
    constexpr size_t kQueued = 3;
    for (uint16_t i = 1; i <= kQueued; ++i) {
        dmq::ByteWriter bw;   // empty payload: one 10-byte Single Frame
        DMQ_ASSERT_TRUE(b.Send(bw, DmqHeader(30u, i)) == 0);
    }

    // B answers A's First Frame with Flow Control (B's Receive() runs)
    std::atomic<bool> stop{ false };
    std::thread bRx([&] {
        while (!stop.load()) {
            dmq::ByteReader br;
            DmqHeader rh;
            (void)b.Receive(br, rh);
        }
    });

    // A sends with no Receive() of its own: its FC wait reads the bus
    const auto p = MakePattern(100u);
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(p.data()), p.size());
    const int rc = a.Send(bw, DmqHeader(31u, 1u));
    stop = true;
    bRx.join();

    // Nothing was overwritten or dropped, whatever Send() returned
    DMQ_ASSERT_TRUE(a.GetRxQueueDropCount() == 0u);
    (void)rc;

    // Every message B sent reaches A's Receive(), in order
    uint16_t expectSeq = 1;
    const auto end = std::chrono::steady_clock::now() + 3s;
    while (expectSeq <= kQueued && std::chrono::steady_clock::now() < end) {
        dmq::ByteReader br;
        DmqHeader rh;
        if (a.Receive(br, rh) == 0 && rh.GetId() == 30u) {
            DMQ_ASSERT_TRUE(rh.GetSeqNum() == expectSeq);
            ++expectSeq;
        }
    }
    DMQ_ASSERT_TRUE(expectSeq == kQueued + 1);
    DMQ_ASSERT_TRUE(a.GetRxQueueDropCount() == 0u);

    a.Close();
    b.Close();
}

#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
// Verify compile-time LinkNode compatibility
static_assert(dmq::databus::detail::HasLinkNodeTransportApi<IsoTpTransport<>>::value,
              "IsoTpTransport must satisfy HasLinkNodeTransportApi");

struct CanTelemetry : public serialize::I
{
    uint32_t seq = 0;
    float    rpm = 0.0f;
    float    tempC = 0.0f;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, seq);
        ms.write(os, rpm);
        return ms.write(os, tempC);
    }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, seq);
        ms.read(is, rpm);
        return ms.read(is, tempC);
    }
};

// ---------------------------------------------------------------------------
// Test 10: End-to-end LinkNode<IsoTpTransport<>> + DataBus + ServiceLink
//          (both Classic CAN 8 B and CAN-FD 64 B, plus Stop/Restart)
// ---------------------------------------------------------------------------
static void TestLinkNodeOverCan()
{
    using CanLink = dmq::databus::LinkNode<IsoTpTransport<>>;
    using dmq::databus::DataBus;
    using dmq::databus::Reliability;
    using RecvMode = CanLink::RecvMode;
    using dmq::databus::RequestResult;

    dmq::serialization::Serializer<void(CanTelemetry)> serTel;
    dmq::serialization::Serializer<void(int)> serInt;

    for (int mode = 0; mode < 2; ++mode) {
        const bool useFd = (mode == 1);
        DataBus::ResetForTesting();

        MockCanNetwork net(useFd ? CanFrame::FD_MAX_LEN : CanFrame::CLASSIC_MAX_LEN);
        // On the heap: a stack object's std::mutex is never destroyed for TSan, so a
        // later test's mutexes at the same stack addresses inherit its lock order
        // (a false lock-order-inversion report)
        auto linkA = std::make_unique<CanLink>("CanA");
        auto linkB = std::make_unique<CanLink>("CanB");

        DMQ_ASSERT_TRUE(linkA->GetTransport().Create(net.busA, MakeCfg(0x210u, 0x211u, useFd)) == 0);
        DMQ_ASSERT_TRUE(linkB->GetTransport().Create(net.busB, MakeCfg(0x211u, 0x210u, useFd)) == 0);
        linkA->GetTransport().SetRecvTimeout(10ms);
        linkB->GetTransport().SetRecvTimeout(10ms);

        // Topic A -> B (RELIABLE)
        linkA->Send<CanTelemetry>("can/tel", 101u, serTel, Reliability::RELIABLE);
        linkB->Receive<CanTelemetry>("can/tel_rx", 101u, serTel);

        // ServiceLink RPC A -> B
        linkA->Services().AddService<int, int>(201u, serInt, serInt);
        linkB->Services().AddService<int, int>(201u, serInt, serInt);
        linkB->Services().Serve<int, int>(201u, dmq::MakeDelegate(
            [](const int& req) -> RequestResult<int> { return req * 10; }));

        std::atomic<uint32_t> lastSeq{ 0 };
        std::atomic<int> rxCount{ 0 };
        auto sub = DataBus::Subscribe<CanTelemetry>("can/tel_rx", [&](const CanTelemetry& m) {
            lastSeq = m.seq;
            ++rxCount;
        });

        DMQ_ASSERT_TRUE(linkA->Start("PeerB", RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(linkB->Start("PeerA", RecvMode::INTERNAL_THREAD));

        // Publish 5 telemetry messages
        for (uint32_t i = 1; i <= 5; ++i) {
            CanTelemetry t;
            t.seq = i;
            t.rpm = 1200.0f + static_cast<float>(i);
            t.tempC = 36.5f;
            DataBus::Publish<CanTelemetry>("can/tel", t);
        }

        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (rxCount.load() < 5 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        DMQ_ASSERT_TRUE(rxCount.load() == 5);
        DMQ_ASSERT_TRUE(lastSeq.load() == 5u);

        // Blocking ServiceLink RPC over CAN
        auto reply = linkA->Services().Request<int, int>(201u, 7, 1000ms);
        DMQ_ASSERT_TRUE(static_cast<bool>(reply));
        DMQ_ASSERT_TRUE(*reply.value == 70);

        // Stop -> reopen transport -> Restart -> verify traffic resumes
        linkA->Stop();
        linkB->Stop();
        DMQ_ASSERT_TRUE(linkA->GetTransport().Create(net.busA, MakeCfg(0x210u, 0x211u, useFd)) == 0);
        DMQ_ASSERT_TRUE(linkB->GetTransport().Create(net.busB, MakeCfg(0x211u, 0x210u, useFd)) == 0);
        linkA->GetTransport().SetRecvTimeout(10ms);
        linkB->GetTransport().SetRecvTimeout(10ms);
        DMQ_ASSERT_TRUE(linkA->Start("PeerB", RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(linkB->Start("PeerA", RecvMode::INTERNAL_THREAD));

        auto reply2 = linkA->Services().Request<int, int>(201u, 9, 1000ms);
        DMQ_ASSERT_TRUE(static_cast<bool>(reply2));
        DMQ_ASSERT_TRUE(*reply2.value == 90);

        linkA->Stop();
        linkB->Stop();
        DataBus::ResetForTesting();
    }
}
#endif

// ---------------------------------------------------------------------------
// Test 11: Single-controller hardware-loopback simulation via CanLoopbackDemux
//          (models ESP32 TWAI NO_ACK self-reception / STM32 FDCAN/bxCAN loopback)
// ---------------------------------------------------------------------------
static void TestSingleControllerLoopbackDemux()
{
    // A single self-echoing ICanBus: every SendFrame() lands right back in RecvFrame()
    struct SelfEchoCanBus : public ICanBus
    {
        explicit SelfEchoCanBus(uint8_t maxLen) : m_maxLen(maxLen) {}

        int SendFrame(const CanFrame& frame) override
        {
            {
                std::lock_guard<std::mutex> lock(m_mtx);
                m_q.push_back(frame);
            }
            m_cv.notify_all();
            return 0;
        }

        int RecvFrame(CanFrame& frame, uint32_t timeoutMs) override
        {
            std::unique_lock<std::mutex> lock(m_mtx);
            if (m_q.empty()) {
                if (timeoutMs == 0u) return ITransport::RECEIVE_NO_DATA;
                if (!m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return !m_q.empty(); }))
                    return ITransport::RECEIVE_NO_DATA;
            }
            frame = m_q.front();
            m_q.pop_front();
            return 0;
        }

        uint8_t MaxFrameLen() const override { return m_maxLen; }

        uint8_t m_maxLen;
        std::mutex m_mtx;
        std::condition_variable m_cv;
        std::deque<CanFrame> m_q;
    };

    for (int mode = 0; mode < 2; ++mode) {
        const bool useFd = (mode == 1);
        SelfEchoCanBus hwBus(useFd ? CanFrame::FD_MAX_LEN : CanFrame::CLASSIC_MAX_LEN);
        CanLoopbackDemux<32> demux(hwBus, /*rxIdA=*/0x101u, /*rxIdB=*/0x100u);

        IsoTpTransport<256> a, b;
        a.SetSendTransport(nullptr);
        b.SetSendTransport(nullptr);
        DMQ_ASSERT_TRUE(a.Create(demux.EndpointA(), MakeCfg(0x100u, 0x101u, useFd, 4u)) == 0);
        DMQ_ASSERT_TRUE(b.Create(demux.EndpointB(), MakeCfg(0x101u, 0x100u, useFd, 4u)) == 0);
        a.SetRecvTimeout(500ms);
        b.SetRecvTimeout(500ms);

        const auto payload = MakePattern(150u, 0x66u);
        std::atomic<int> sendRc{ -99 };
        std::thread tx([&] {
            dmq::ByteWriter bw;
            bw.write(reinterpret_cast<const char*>(payload.data()), payload.size());
            sendRc = a.Send(bw, DmqHeader(77u, 12u));
        });

        dmq::ByteReader br;
        DmqHeader rh;
        DMQ_ASSERT_TRUE(b.Receive(br, rh) == 0);
        tx.join();

        DMQ_ASSERT_TRUE(sendRc == 0);
        DMQ_ASSERT_TRUE(rh.GetId() == 77u);
        DMQ_ASSERT_TRUE(rh.GetSeqNum() == 12u);
        DMQ_ASSERT_TRUE(br.size() == payload.size());
        DMQ_ASSERT_TRUE(std::memcmp(br.data(), payload.data(), payload.size()) == 0);

        a.Close();
        b.Close();
    }
}

} // namespace

void CanTransportTests()
{
    std::cout << "CanTransportTests Begin" << std::endl;

    TestClassicCanMultiFrame();             std::cout << "  [1] ClassicCanMultiFrame OK" << std::endl;
    TestCanFdSingleFrame();                 std::cout << "  [2] CanFdSingleFrame OK" << std::endl;
    TestCanFdMultiFrame();                  std::cout << "  [3] CanFdMultiFrame OK" << std::endl;
    TestSharedBusFiltering();               std::cout << "  [4] SharedBusFiltering OK" << std::endl;
    TestFlowControlWait();                  std::cout << "  [5] FlowControlWait OK" << std::endl;
    TestOverflowAndRecovery();              std::cout << "  [6] OverflowAndRecovery OK" << std::endl;
    TestDroppedCfAndRecovery();             std::cout << "  [7] DroppedCfAndRecovery OK" << std::endl;
    TestCfTimeout();                        std::cout << "  [8] CfTimeout OK" << std::endl;
    TestFlowControlSendFailed();            std::cout << "  [8b] FlowControlSendFailed OK" << std::endl;
    TestFullDuplexConcurrent();             std::cout << "  [9] FullDuplexConcurrent OK" << std::endl;
    TestRxQueueNoSilentDrop();              std::cout << "  [9b] RxQueueNoSilentDrop OK" << std::endl;
#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
    TestLinkNodeOverCan();                  std::cout << "  [10] LinkNodeOverCan OK" << std::endl;
#endif
    TestSingleControllerLoopbackDemux();    std::cout << "  [11] SingleControllerLoopbackDemux OK" << std::endl;

    std::cout << "CanTransportTests PASSED!" << std::endl;
}
