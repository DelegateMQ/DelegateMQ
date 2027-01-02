/// @file CanTransportTests.cpp
/// @brief Zero-hardware unit tests for CAN / ISO 15765-2 (`IsoTpTransport`):
///   - Classic CAN (8 B) & CAN-FD (64 B) Single Frame (`SF`) and Multi-Frame (`FF`/`CF`/`FC`)
///   - Block size (`BS`) pacing, `STmin`, `FC WAIT`, `FC OVFLW`, and 4-bit sequence rollover (15 -> 0)
///   - Shared bus filtering (foreign CAN IDs ignored)
///   - Fault recovery: dropped/reordered `CF` (`CAN_ERR_SEQ_MISMATCH`), stalled sender (`CAN_ERR_CF_TIMEOUT`),
///     missing `FC` (`CAN_ERR_FC_TIMEOUT`), oversized `FF` (`CAN_ERR_OVERFLOW`)
///   - Simultaneous full-duplex multi-frame bursts across threads
///   - Receive queue full: First Frame held with FC WAIT, ACK not stalled, Single Frame drop reported
///   - Error paths: handler that Send()s, bus errors (CAN_ERR_BUS), stray CF ignored, driver
///     frame losses (ICanBus::TakeFault()) reported after the locks, out-of-range CAN IDs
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

        bool TakeFault(CanBusFault& fault) override
        {
            const uint32_t n = net->lostFrames[side].exchange(0u);
            if (n == 0u) {
                return false;
            }
            fault.code = TRANSPORT_ERR_RX_DROPPED;
            fault.count = n;
            fault.name = "MockCanBus";
            return true;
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
        ++recvCalls[side];
        // Optional hook: the controller fails (bus off, driver error)
        if (failRecv && failRecv(side)) {
            return -1;
        }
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

    /// Optional: return true to make RecvFrame() at that side fail (bus error).
    std::function<bool(int side)> failRecv;

    /// Frames the "driver" lost at each side, handed out by TakeFault().
    std::atomic<uint32_t> lostFrames[2]{ {0u}, {0u} };

    /// RecvFrame() calls per side (to check a failing bus isn't spun on).
    std::atomic<uint32_t> recvCalls[2]{ {0u}, {0u} };
};

/// Records dmq::ReportError() events (global hook) for one test
class GlobalErrors
{
public:
    GlobalErrors() : m_prev(dmq::GetErrorHandler()) { Clear(); dmq::SetErrorHandler(&OnError); }
    ~GlobalErrors() { dmq::SetErrorHandler(m_prev); }   // the app's own hook
    GlobalErrors(const GlobalErrors&) = delete;
    GlobalErrors& operator=(const GlobalErrors&) = delete;

    static void Clear()
    {
        std::lock_guard<std::mutex> lock(Mtx());
        Events().clear();
    }
    /// Events with this code (and name, when given)
    static size_t Count(int code, const char* name = nullptr)
    {
        std::lock_guard<std::mutex> lock(Mtx());
        size_t n = 0;
        for (const auto& e : Events())
            if (e.code == code && (name == nullptr || (e.name != nullptr && std::strcmp(e.name, name) == 0)))
                ++n;
        return n;
    }
    /// Sum of aux over events with this code and name
    static long SumAux(int code, const char* name)
    {
        std::lock_guard<std::mutex> lock(Mtx());
        long sum = 0;
        for (const auto& e : Events())
            if (e.code == code && e.name != nullptr && std::strcmp(e.name, name) == 0)
                sum += e.aux;
        return sum;
    }

private:
    static void OnError(const dmq::ErrorEvent& e)
    {
        std::lock_guard<std::mutex> lock(Mtx());
        Events().push_back(e);
    }
    static std::mutex& Mtx() { static std::mutex m; return m; }
    static std::vector<dmq::ErrorEvent>& Events() { static std::vector<dmq::ErrorEvent> v; return v; }
    dmq::ErrorHandler m_prev;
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
// Test 9f: the same with receivers that pause, so each side's queue fills and
// it holds the other's sender with FC WAIT while its own Send() runs
// ---------------------------------------------------------------------------
static void RunFullDuplex(bool receiverPauses)
{
    for (int mode = 0; mode < 2; ++mode) {
        const bool useFd = (mode == 1);
        MockCanNetwork net(useFd ? CanFrame::FD_MAX_LEN : CanFrame::CLASSIC_MAX_LEN);
        IsoTpTransport<512> a, b;
        a.SetSendTransport(nullptr);
        b.SetSendTransport(nullptr);

        // Long protocol timeouts: this test is about concurrent traffic, not
        // timeouts. With MakeCfg()'s 300 ms N_Cr, a sender thread stalled that
        // long on a loaded machine ended a message with CAN_ERR_CF_TIMEOUT, and
        // the count came up short (#77).
        IsoTpConfig cfgA = MakeCfg(0x110u, 0x111u, useFd, 4u);
        IsoTpConfig cfgB = MakeCfg(0x111u, 0x110u, useFd, 4u);
        cfgA.fcTimeoutMs = cfgB.fcTimeoutMs = 5000u;
        cfgA.cfTimeoutMs = cfgB.cfTimeoutMs = 5000u;
        DMQ_ASSERT_TRUE(a.Create(net.busA, cfgA) == 0);
        DMQ_ASSERT_TRUE(b.Create(net.busB, cfgB) == 0);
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
        // With pauses, a Send() waits at most about one pause for its CTS.
        // Half the 5 s timeouts: a Send() starved of the poll lock (#115)
        // took seconds even when it didn't time out
        auto sendOnTime = [&](int64_t startMs) {
            return !receiverPauses || nowMs() - startMs < 2500;
        };

        std::thread aRx([&] {
            while ((!stop.load() || aRecv.load() < kCount) && nowMs() < giveUpAt.load()) {
                dmq::ByteReader br;
                DmqHeader rh;
                if (a.Receive(br, rh) == 0) {
                    const auto expected = MakePattern(120u, static_cast<uint8_t>(rh.GetSeqNum()));
                    DMQ_ASSERT_TRUE(br.size() == expected.size());
                    DMQ_ASSERT_TRUE(std::memcmp(br.data(), expected.data(), expected.size()) == 0);
                    // A pause after every third message fills this side's
                    // receive queue, so it holds the peer's next First Frame
                    // with FC WAIT
                    if (++aRecv % 3 == 0 && receiverPauses)
                        std::this_thread::sleep_for(std::chrono::milliseconds(80));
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
                    // A pause after every third message fills this side's
                    // receive queue, so it holds the peer's next First Frame
                    // with FC WAIT
                    if (++bRecv % 3 == 0 && receiverPauses)
                        std::this_thread::sleep_for(std::chrono::milliseconds(80));
                }
            }
        });

        std::thread aTx([&] {
            for (int i = 1; i <= kCount; ++i) {
                const auto p = MakePattern(140u, static_cast<uint8_t>(i));
                dmq::ByteWriter bw;
                bw.write(reinterpret_cast<const char*>(p.data()), p.size());
                const int64_t startMs = nowMs();
                DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(10u, static_cast<uint16_t>(i))) == 0);
                DMQ_ASSERT_TRUE(sendOnTime(startMs));
            }
        });

        std::thread bTx([&] {
            for (int i = 1; i <= kCount; ++i) {
                const auto p = MakePattern(120u, static_cast<uint8_t>(i));
                dmq::ByteWriter bw;
                bw.write(reinterpret_cast<const char*>(p.data()), p.size());
                const int64_t startMs = nowMs();
                DMQ_ASSERT_TRUE(b.Send(bw, DmqHeader(20u, static_cast<uint16_t>(i))) == 0);
                DMQ_ASSERT_TRUE(sendOnTime(startMs));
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

static void TestFullDuplexConcurrent() { RunFullDuplex(false); }
static void TestFullDuplexReceiverPauses() { RunFullDuplex(true); }

// ---------------------------------------------------------------------------
// Test 9b: Receive queue. A Send() waiting for Flow Control reads the bus
//          when no Receive() is, and completes incoming messages into a queue
//          of DMQ_CAN_RX_QUEUE_DEPTH. It used to hold one: a second message
//          overwrote the first, unreported (found by Test 9 under load).
//          Reading goes on at a full queue, so Send()'s own Flow Control still
//          arrives: a Single Frame that finds the queue full is dropped,
//          counted and reported, never overwritten and never silent.
// ---------------------------------------------------------------------------
static void TestRxQueueNoSilentDrop()
{
    // CAN-FD: B's small messages are Single Frames; A's 110-byte one is multi-frame
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<256, 2> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x120u, 0x121u, true)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x121u, 0x120u, true)) == 0);
    a.SetRecvTimeout(50ms);
    b.SetRecvTimeout(50ms);
    GlobalErrors errs;

    // Three single-frame messages from B wait on A's bus before A sends: one
    // more than A's queue holds
    constexpr uint16_t kSent = 3;
    for (uint16_t i = 1; i <= kSent; ++i) {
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

    // A sends with no Receive() of its own: its FC wait reads the bus, fills
    // the queue, and still reads B's Flow Control behind the third message
    const auto p = MakePattern(100u);
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(p.data()), p.size());
    const int rc = a.Send(bw, DmqHeader(31u, 1u));
    stop = true;
    bRx.join();

    DMQ_ASSERT_TRUE(rc == 0);
    DMQ_ASSERT_TRUE(a.GetRxQueueDropCount() == 1u);
    DMQ_ASSERT_TRUE(errs.Count(CAN_ERR_RX_QUEUE_FULL, "IsoTpTransport") == 1u);

    // The two queued messages reach A's Receive(), in order, and nothing else
    uint16_t expectSeq = 1;
    const auto end = std::chrono::steady_clock::now() + 300ms;
    while (std::chrono::steady_clock::now() < end) {
        dmq::ByteReader br;
        DmqHeader rh;
        if (a.Receive(br, rh) == 0 && rh.GetId() == 30u) {
            DMQ_ASSERT_TRUE(rh.GetSeqNum() == expectSeq);
            ++expectSeq;
        }
    }
    DMQ_ASSERT_TRUE(expectSeq == 3u);

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 9c: A First Frame that finds the receive queue full is held with FC
//          WAIT, and gets CTS once Receive() frees a slot: nothing is dropped
// ---------------------------------------------------------------------------
static void TestFirstFrameHeldWithWait()
{
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<256, 2> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x130u, 0x131u, true)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x131u, 0x130u, true)) == 0);
    a.SetRecvTimeout(50ms);
    b.SetRecvTimeout(50ms);

    std::atomic<int> waitsFromA{ 0 };
    net.onFrame = [&](int fromSide, CanFrame& f) {
        if (fromSide == 0 && (f.data[0] & 0xF0u) == 0x30u && (f.data[0] & 0x0Fu) == 0x01u)
            ++waitsFromA;
        return true;
    };

    // Fill A's queue: two Single Frames from B wait on A's bus
    for (uint16_t i = 1; i <= 2; ++i) {
        dmq::ByteWriter bw;
        DMQ_ASSERT_TRUE(b.Send(bw, DmqHeader(40u, i)) == 0);
    }

    std::atomic<bool> stop{ false };
    std::thread bRx([&] {
        while (!stop.load()) {
            dmq::ByteReader br;
            DmqHeader rh;
            (void)b.Receive(br, rh);
        }
    });

    // B sends a multi-frame message: its First Frame waits behind the two
    const auto pm = MakePattern(120u, 0x5Au);
    std::atomic<int> mRc{ -99 };
    std::thread bTx([&] {
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(pm.data()), pm.size());
        mRc = b.Send(bw, DmqHeader(42u, 1u));
    });
    for (int i = 0; i < 500; ++i) {
        {
            std::lock_guard<std::mutex> lock(net.mtx[0]);
            if (net.queues[0].size() >= 3u)
                break;
        }
        std::this_thread::sleep_for(1ms);
    }

    // A's Send() reads both Single Frames (queue full), holds B's First Frame
    // with WAIT, and finishes with B's Flow Control
    const auto pn = MakePattern(100u);
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(pn.data()), pn.size());
    DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(41u, 1u)) == 0);
    DMQ_ASSERT_TRUE(waitsFromA.load() >= 1);

    // Receive() frees a slot: A sends CTS, and B's message completes
    int got = 0;
    bool gotM = false;
    const auto end = std::chrono::steady_clock::now() + 3s;
    while (got < 3 && std::chrono::steady_clock::now() < end) {
        dmq::ByteReader br;
        DmqHeader rh;
        if (a.Receive(br, rh) != 0)
            continue;
        ++got;
        if (rh.GetId() == 42u) {
            DMQ_ASSERT_TRUE(br.size() == pm.size());
            DMQ_ASSERT_TRUE(std::memcmp(br.data(), pm.data(), pm.size()) == 0);
            gotM = true;
        }
    }
    bTx.join();
    stop = true;
    bRx.join();

    DMQ_ASSERT_TRUE(got == 3 && gotM);
    DMQ_ASSERT_TRUE(mRc == 0);
    DMQ_ASSERT_TRUE(a.GetRxQueueDropCount() == 0u);

    net.onFrame = nullptr;
    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 9e: With maxWaitFrames 0 a full receiver can't hold a First Frame with
//          WAIT: it refuses it at once with FC OVFLW. The sender gets
//          CAN_ERR_OVERFLOW; the receiver counts a queue drop and reports
//          CAN_ERR_RX_QUEUE_FULL once.
// ---------------------------------------------------------------------------
static void TestFirstFrameRefusedWhenNoWaits()
{
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<256, 2> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);
    IsoTpConfig cfgA = MakeCfg(0x138u, 0x139u, true);
    cfgA.maxWaitFrames = 0u;
    DMQ_ASSERT_TRUE(a.Create(net.busA, cfgA) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x139u, 0x138u, true)) == 0);
    a.SetRecvTimeout(50ms);
    b.SetRecvTimeout(50ms);
    GlobalErrors errs;

    // Fill A's queue: two Single Frames from B wait on A's bus
    for (uint16_t i = 1; i <= 2; ++i) {
        dmq::ByteWriter bw;
        DMQ_ASSERT_TRUE(b.Send(bw, DmqHeader(43u, i)) == 0);
    }

    std::atomic<bool> stop{ false };
    std::thread bRx([&] {
        while (!stop.load()) {
            dmq::ByteReader br;
            DmqHeader rh;
            (void)b.Receive(br, rh);
        }
    });

    // B's multi-frame message: its First Frame waits behind the two
    const auto pm = MakePattern(120u, 0x2Cu);
    std::atomic<int> mRc{ -99 };
    std::thread bTx([&] {
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(pm.data()), pm.size());
        mRc = b.Send(bw, DmqHeader(44u, 1u));
    });
    for (int i = 0; i < 500; ++i) {
        {
            std::lock_guard<std::mutex> lock(net.mtx[0]);
            if (net.queues[0].size() >= 3u)
                break;
        }
        std::this_thread::sleep_for(1ms);
    }

    // A's Send() reads both Single Frames (queue full), then B's First Frame:
    // no WAIT allowed, so OVFLW
    const auto pn = MakePattern(100u);
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(pn.data()), pn.size());
    DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(45u, 1u)) == 0);
    bTx.join();
    DMQ_ASSERT_TRUE(mRc.load() == CAN_ERR_OVERFLOW);
    DMQ_ASSERT_TRUE(a.GetRxQueueDropCount() == 1u);
    DMQ_ASSERT_TRUE(errs.Count(CAN_ERR_RX_QUEUE_FULL) == 1u);

    // The two queued messages are still delivered
    int got = 0;
    for (int i = 0; i < 10 && got < 2; ++i) {
        dmq::ByteReader br;
        DmqHeader rh;
        if (a.Receive(br, rh) == 0) {
            DMQ_ASSERT_TRUE(rh.GetId() == 43u);
            ++got;
        }
    }
    DMQ_ASSERT_TRUE(got == 2);

    stop = true;
    bRx.join();
    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 9d: Receive()'s ACK is a Send() from the Receive() thread. While it
//          waits for its Flow Control, the queue can fill: it used to stop
//          reading then and wait for a Receive() that couldn't come (this very
//          thread), so the ACK failed after the whole FC timeout.
// ---------------------------------------------------------------------------
static void TestAckNotStalledByFullQueue()
{
    // A sends Classic frames (its 10-byte ACK is multi-frame, so it waits for
    // B's Flow Control); B sends CAN-FD Single Frames
    MockCanNetwork net(CanFrame::FD_MAX_LEN);
    IsoTpTransport<256, 2> a, b;
    b.SetSendTransport(nullptr);   // A ACKs (the default), B doesn't
    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x140u, 0x141u, false)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x141u, 0x140u, true)) == 0);
    a.SetRecvTimeout(100ms);
    b.SetRecvTimeout(50ms);

    // Three messages wait on A's bus: the first is received, the other two
    // fill the queue while its ACK waits for Flow Control
    for (uint16_t i = 1; i <= 3; ++i) {
        dmq::ByteWriter bw;
        DMQ_ASSERT_TRUE(b.Send(bw, DmqHeader(50u, i)) == 0);
    }

    std::atomic<bool> stop{ false };
    std::thread bRx([&] {
        while (!stop.load()) {
            dmq::ByteReader br;
            DmqHeader rh;
            (void)b.Receive(br, rh);
        }
    });

    for (uint16_t i = 1; i <= 3; ++i) {
        dmq::ByteReader br;
        DmqHeader rh;
        const auto t0 = std::chrono::steady_clock::now();
        DMQ_ASSERT_TRUE(a.Receive(br, rh) == 0);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        DMQ_ASSERT_TRUE(rh.GetId() == 50u && rh.GetSeqNum() == i);
        DMQ_ASSERT_TRUE(ms < 250);   // the FC timeout is 500 ms
    }
    stop = true;
    bRx.join();

    DMQ_ASSERT_TRUE(a.GetSendErrorCount() == 0u);
    DMQ_ASSERT_TRUE(a.GetRxQueueDropCount() == 0u);

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 12: The error handler may Send() (documented). If that Send() finds a
//          receive error while it pumps the bus, the error is reported but the
//          handler isn't called again. It used to deadlock on the handler lock.
// ---------------------------------------------------------------------------
static void TestErrorHandlerSends()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<256> a, b;
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x150u, 0x151u, false, /*bs=*/0u)) == 0);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x151u, 0x150u, false, /*bs=*/0u)) == 0);
    a.SetRecvTimeout(50ms);
    b.SetRecvTimeout(200ms);
    GlobalErrors errs;

    CanFrame bad{};
    bad.id = 0x150u;
    bad.len = 8u;
    bad.data[0] = 0x40u;   // no such PCI type

    const auto p = MakePattern(20u);
    std::atomic<int> handlerCalls{ 0 };
    std::atomic<int> handlerSendRc{ -99 };
    b.SetRecvErrorHandler(MakeDelegate([&](CanError) {
        if (++handlerCalls > 1)
            return;
        // A second bad frame is waiting when the handler's Send() pumps the bus
        net.InjectTo(1, bad);
        dmq::ByteWriter bw;
        bw.write(reinterpret_cast<const char*>(p.data()), p.size());
        handlerSendRc = b.Send(bw, DmqHeader(60u, 1u));
    }));

    // A's Receive() answers the handler's First Frame
    std::atomic<bool> stop{ false };
    std::atomic<int> aGot{ 0 };
    std::thread aRx([&] {
        while (!stop.load()) {
            dmq::ByteReader br;
            DmqHeader rh;
            if (a.Receive(br, rh) == 0 && rh.GetId() == 60u)
                ++aGot;
        }
    });

    net.InjectTo(1, bad);
    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == CAN_ERR_BAD_FRAME);

    const auto end = std::chrono::steady_clock::now() + 2s;
    while (aGot.load() == 0 && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(1ms);
    stop = true;
    aRx.join();

    DMQ_ASSERT_TRUE(handlerCalls.load() == 1);
    DMQ_ASSERT_TRUE(handlerSendRc.load() == 0);
    DMQ_ASSERT_TRUE(aGot.load() == 1);
    DMQ_ASSERT_TRUE(errs.Count(CAN_ERR_BAD_FRAME, "IsoTpTransport") == 2u);

    a.Close();
    b.Close();
}

// ---------------------------------------------------------------------------
// Test 13: A failing RecvFrame() is CAN_ERR_BUS: counted every time, reported
//          once per run of failures, IsOpen() stays true, and a polling caller
//          doesn't spin. It used to be CAN_ERR_CLOSED, unreported and uncounted.
// ---------------------------------------------------------------------------
static void TestBusErrorReported()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<256> a;
    a.SetSendTransport(nullptr);
    IsoTpConfig cfg = MakeCfg(0x170u, 0x171u, false);
    cfg.fcTimeoutMs = 200u;
    DMQ_ASSERT_TRUE(a.Create(net.busA, cfg) == 0);
    a.SetRecvTimeout(0ms);   // polling
    GlobalErrors errs;
    std::atomic<int> busErrs{ 0 };
    a.SetRecvErrorHandler(MakeDelegate([&](CanError e) {
        if (e == CAN_ERR_BUS) ++busErrs;
    }));

    net.failRecv = [](int side) { return side == 0; };
    dmq::ByteReader br;
    DmqHeader rh;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 5; ++i)
        DMQ_ASSERT_TRUE(a.Receive(br, rh) == CAN_ERR_BUS);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    DMQ_ASSERT_TRUE(ms >= 20);   // each call waited out a poll slice
    DMQ_ASSERT_TRUE(a.GetRecvErrorCount() == 5u);
    DMQ_ASSERT_TRUE(errs.Count(CAN_ERR_BUS, "IsoTpTransport") == 1u);
    DMQ_ASSERT_TRUE(busErrs.load() == 1);
    DMQ_ASSERT_TRUE(a.IsOpen());

    // The bus recovers, then fails again: a new run, reported again
    net.failRecv = nullptr;
    DMQ_ASSERT_TRUE(a.Receive(br, rh) == ITransport::RECEIVE_NO_DATA);
    net.failRecv = [](int side) { return side == 0; };
    DMQ_ASSERT_TRUE(a.Receive(br, rh) == CAN_ERR_BUS);
    DMQ_ASSERT_TRUE(errs.Count(CAN_ERR_BUS, "IsoTpTransport") == 2u);

    // A Send() waiting for Flow Control on the failing bus times out without
    // spinning on RecvFrame() (5 ms per failed read)
    net.recvCalls[0] = 0u;
    const auto p = MakePattern(30u);
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(p.data()), p.size());
    DMQ_ASSERT_TRUE(a.Send(bw, DmqHeader(70u, 1u)) == CAN_ERR_FC_TIMEOUT);
    DMQ_ASSERT_TRUE(net.recvCalls[0].load() < 100u);

    net.failRecv = nullptr;
    a.Close();
}

// ---------------------------------------------------------------------------
// Test 14: A Consecutive Frame with no reassembly in progress is ignored and
//          counted (ISO 15765-2), not a sequence error: the rest of a failed
//          message used to be one error per frame, enough to trip LinkNode's
//          consecutive-error limit
// ---------------------------------------------------------------------------
static void TestStrayCfIgnored()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<256> b;
    b.SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x181u, 0x180u, false)) == 0);
    b.SetRecvTimeout(30ms);
    GlobalErrors errs;

    for (uint8_t seq = 1; seq <= 3; ++seq) {
        CanFrame cf{};
        cf.id = 0x180u;
        cf.len = 8u;
        cf.data[0] = static_cast<uint8_t>(0x20u | seq);
        net.InjectTo(1, cf);
    }
    dmq::ByteReader br;
    DmqHeader rh;
    DMQ_ASSERT_TRUE(b.Receive(br, rh) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(b.GetRxIgnoredCount() == 3u);
    DMQ_ASSERT_TRUE(b.GetRecvErrorCount() == 0u);
    DMQ_ASSERT_TRUE(errs.Count(CAN_ERR_SEQ_MISMATCH) == 0u);

    b.Close();
}

// ---------------------------------------------------------------------------
// Test 15: Frames the bus driver lost (ICanBus::TakeFault()) are reported by
//          IsoTpTransport after its locks are released: the hook may Send() on
//          the same transport, a multi-frame message too, whose Flow Control
//          the Send() must read from the bus. Drivers used to report from
//          inside RecvFrame(), under Receive()'s locks: that Send() then waited
//          for the Receive() it was called from to read the Flow Control, and
//          failed (or deadlocked reading the bus itself). CanLoopbackDemux
//          passes a physical bus error on instead of calling it "no data", and
//          forwards the bus's losses.
// ---------------------------------------------------------------------------
IsoTpTransport<256>* g_faultTp = nullptr;
std::atomic<int> g_faultSendRc{ -99 };
std::atomic<long> g_faultLost{ 0 };
void OnFaultSend(const dmq::ErrorEvent& e)
{
    if (e.code != TRANSPORT_ERR_RX_DROPPED || e.name == nullptr || std::strcmp(e.name, "MockCanBus") != 0)
        return;
    g_faultLost += e.aux;
    // Classic CAN, 100 bytes: a First Frame, then Consecutive Frames once the
    // peer's Flow Control arrives
    const auto pattern = MakePattern(100u, 0x6Bu);
    dmq::ByteWriter bw;
    bw.write(reinterpret_cast<const char*>(pattern.data()), pattern.size());
    g_faultSendRc = g_faultTp->Send(bw, DmqHeader(80u, 1u));
}

static void TestBusFaultsReported()
{
    {
        MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
        IsoTpTransport<256> a, b;
        a.SetSendTransport(nullptr);
        b.SetSendTransport(nullptr);
        DMQ_ASSERT_TRUE(a.Create(net.busA, MakeCfg(0x190u, 0x191u, false)) == 0);
        DMQ_ASSERT_TRUE(b.Create(net.busB, MakeCfg(0x191u, 0x190u, false)) == 0);
        a.SetRecvTimeout(10ms);
        b.SetRecvTimeout(20ms);

        // B receives on its own thread: it answers A's First Frame with FC
        std::atomic<bool> stop{ false };
        std::atomic<int> bGot{ 0 };
        std::thread bRx([&] {
            while (!stop.load()) {
                dmq::ByteReader br;
                DmqHeader rh;
                if (b.Receive(br, rh) == 0 && rh.GetId() == 80u && br.size() == 100u)
                    ++bGot;
            }
        });

        g_faultTp = &a;
        g_faultSendRc = -99;
        g_faultLost = 0;
        const dmq::ErrorHandler prev = dmq::GetErrorHandler();
        dmq::SetErrorHandler(&OnFaultSend);

        net.lostFrames[0] = 3u;
        dmq::ByteReader br;
        DmqHeader rh;
        const auto t0 = std::chrono::steady_clock::now();
        DMQ_ASSERT_TRUE(a.Receive(br, rh) == ITransport::RECEIVE_NO_DATA);
        const auto took = std::chrono::steady_clock::now() - t0;
        dmq::SetErrorHandler(prev);
        g_faultTp = nullptr;

        DMQ_ASSERT_TRUE(g_faultLost.load() == 3);
        DMQ_ASSERT_TRUE(g_faultSendRc.load() == 0);
        DMQ_ASSERT_TRUE(took < 400ms);      // not the 500 ms Flow Control timeout
        for (int i = 0; i < 100 && bGot.load() == 0; ++i)
            std::this_thread::sleep_for(5ms);
        DMQ_ASSERT_TRUE(bGot.load() == 1);

        stop = true;
        bRx.join();
        a.Close();
        b.Close();
    }
    {
        MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
        CanLoopbackDemux<8> demux(net.busA, 0x1A0u, 0x1A1u);

        // The physical bus's losses come through an endpoint's TakeFault()
        net.lostFrames[0] = 2u;
        CanBusFault f{};
        DMQ_ASSERT_TRUE(demux.EndpointA().TakeFault(f));
        DMQ_ASSERT_TRUE(f.code == TRANSPORT_ERR_RX_DROPPED && f.count == 2u);
        DMQ_ASSERT_TRUE(!demux.EndpointB().TakeFault(f));

        // A failing physical bus is an error from a non-blocking poll too
        net.failRecv = [](int side) { return side == 0; };
        CanFrame frame{};
        DMQ_ASSERT_TRUE(demux.EndpointA().RecvFrame(frame, 0u) < 0);
        DMQ_ASSERT_TRUE(demux.EndpointB().RecvFrame(frame, 5u) < 0);
        net.failRecv = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Test 16: Create() rejects a CAN ID wider than the configured format
// ---------------------------------------------------------------------------
static void TestCreateRejectsWideIds()
{
    MockCanNetwork net(CanFrame::CLASSIC_MAX_LEN);
    IsoTpTransport<64> t;
    DMQ_ASSERT_TRUE(t.Create(net.busA, MakeCfg(0x800u, 0x101u, false)) == CAN_ERR_CLOSED);
    DMQ_ASSERT_TRUE(!t.IsOpen());
    DMQ_ASSERT_TRUE(t.Create(net.busA, MakeCfg(0x100u, 0x800u, false)) == CAN_ERR_CLOSED);
    IsoTpConfig ext = MakeCfg(0x800u, 0x1FFFFFFFu, false);
    ext.isExtended = true;
    DMQ_ASSERT_TRUE(t.Create(net.busA, ext) == 0);
    t.Close();
    ext.txId = 0x20000000u;
    DMQ_ASSERT_TRUE(t.Create(net.busA, ext) == CAN_ERR_CLOSED);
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
    TestFirstFrameHeldWithWait();           std::cout << "  [9c] FirstFrameHeldWithWait OK" << std::endl;
    TestFirstFrameRefusedWhenNoWaits();     std::cout << "  [9e] FirstFrameRefusedWhenNoWaits OK" << std::endl;
    TestAckNotStalledByFullQueue();         std::cout << "  [9d] AckNotStalledByFullQueue OK" << std::endl;
    TestFullDuplexReceiverPauses();         std::cout << "  [9f] FullDuplexReceiverPauses OK" << std::endl;
    TestErrorHandlerSends();                std::cout << "  [12] ErrorHandlerSends OK" << std::endl;
    TestBusErrorReported();                 std::cout << "  [13] BusErrorReported OK" << std::endl;
    TestStrayCfIgnored();                   std::cout << "  [14] StrayCfIgnored OK" << std::endl;
    TestBusFaultsReported();                std::cout << "  [15] BusFaultsReported OK" << std::endl;
    TestCreateRejectsWideIds();             std::cout << "  [16] CreateRejectsWideIds OK" << std::endl;
#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
    TestLinkNodeOverCan();                  std::cout << "  [10] LinkNodeOverCan OK" << std::endl;
#endif
    TestSingleControllerLoopbackDemux();    std::cout << "  [11] SingleControllerLoopbackDemux OK" << std::endl;

    std::cout << "CanTransportTests PASSED!" << std::endl;
}
