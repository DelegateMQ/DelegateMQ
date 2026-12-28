#ifndef DMQ_CAN_LOOPBACK_APP_H
#define DMQ_CAN_LOOPBACK_APP_H

/// @file CanLoopbackApp.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Portable CAN / ISO-TP loopback verification suite shared verbatim
/// across all four targets:
///   1. Host (Linux SocketCAN `vcan0`/`can0` Classic + FD, or `--mock` self-echo)
///   2. ESP32-S3 DevKitC (`Esp32TwaiBus`, `TWAI_MODE_NO_ACK` + selfReception, Classic 8 B)
///   3. STM32F4 Discovery (`Stm32BxcanBus`, `CAN_MODE_SILENT_LOOPBACK`, Classic 8 B)
///   4. NUCLEO-H755ZI-Q CM7 (`Stm32FdcanBus`, `FDCAN_MODE_INTERNAL_LOOPBACK`, Classic 8 B + FD 64 B)
///
/// Uses `CanLoopbackDemux` to split one self-looping physical `ICanBus` into two
/// ID-routed endpoints (`EndpointA()` / `EndpointB()`) so full multi-frame
/// ISO 15765-2 (`FF`/`FC`/`CF`), `LinkNode`, `DataBus`, and `ServiceLink` RPC
/// round-trips run on a single controller with zero external wiring.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/extras/databus/ServiceLink.h"
#include "delegate-mq/port/transport/can/CanLoopbackDemux.h"
#include "delegate-mq/port/transport/can/IsoTpTransport.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace can_loopback {

// ---------------------------------------------------------------------------
// Serializable payload types (portable `serialize` serializer, zero deps)
// ---------------------------------------------------------------------------
struct TelemetryMsg : public serialize::I
{
    uint32_t seq = 0;
    int32_t  tempMilliC = 0;
    uint32_t pressurePa = 0;
    std::string note;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, seq);
        ms.write(os, tempMilliC);
        ms.write(os, pressurePa);
        return ms.write(os, note);
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, seq);
        ms.read(is, tempMilliC);
        ms.read(is, pressurePa);
        return ms.read(is, note);
    }
};

struct CalibReq : public serialize::I
{
    uint32_t channel = 0;
    int32_t  offset  = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, channel);
        return ms.write(os, offset);
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, channel);
        return ms.read(is, offset);
    }
};

struct CalibResp : public serialize::I
{
    uint32_t channel = 0;
    int32_t  applied = 0;
    uint8_t  ok      = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, channel);
        ms.write(os, applied);
        return ms.write(os, ok);
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, channel);
        ms.read(is, applied);
        return ms.read(is, ok);
    }
};

// ---------------------------------------------------------------------------
// Test 1: Raw IsoTpTransport multi-frame loopback (Classic CAN or CAN-FD)
// ---------------------------------------------------------------------------
inline bool RunRawIsoTpTest(dmq::transport::ICanBus& hwBus, bool useFd, size_t payloadBytes)
{
    constexpr uint32_t ID_A_TO_B = 0x100u;
    constexpr uint32_t ID_B_TO_A = 0x101u;

    // Drain any stale frames from previous tests before starting
    dmq::transport::CanFrame stale{};
    while (hwBus.RecvFrame(stale, 0u) == 0) {}

    struct State {
        dmq::transport::CanLoopbackDemux<32u> demux;
        dmq::transport::IsoTpTransport<256u>  txEnd;
        dmq::transport::IsoTpTransport<256u>  rxEnd;
        dmq::Semaphore                        rxDone;
        std::atomic<int>                      rxRc{ -99 };
        dmq::transport::DmqHeader             rxHdr;
        std::string                           rxPayload;

        explicit State(dmq::transport::ICanBus& bus)
            : demux(bus, ID_B_TO_A, ID_A_TO_B)
        {}
    };

    auto st = std::make_unique<State>(hwBus);

    dmq::transport::IsoTpConfig cfgA{};
    cfgA.txId      = ID_A_TO_B;
    cfgA.rxId      = ID_B_TO_A;
    cfgA.useFd     = useFd;
    cfgA.blockSize = 4u;    // Exercise multiple FC/CF blocks & seq rollover
    cfgA.stMin     = 0u;

    dmq::transport::IsoTpConfig cfgB{};
    cfgB.txId      = ID_B_TO_A;
    cfgB.rxId      = ID_A_TO_B;
    cfgB.useFd     = useFd;
    cfgB.blockSize = 4u;
    cfgB.stMin     = 0u;

    if (st->txEnd.Create(st->demux.EndpointA(), cfgA) != 0 ||
        st->rxEnd.Create(st->demux.EndpointB(), cfgB) != 0)
    {
        std::printf("  [FAIL] Raw ISO-TP (%s %u B): Create() failed\n",
            useFd ? "CAN-FD" : "Classic", static_cast<unsigned>(payloadBytes));
        return false;
    }

    st->rxEnd.SetRecvTimeout(std::chrono::milliseconds(1500));

    // Build deterministic test pattern
    std::string expected(payloadBytes, '\0');
    for (size_t i = 0u; i < payloadBytes; ++i) {
        expected[i] = static_cast<char>((i * 37u + 0xA5u) & 0xFFu);
    }

    // Receive on a dedicated dmq::os::Thread so FC replies flow concurrently with TX
    dmq::os::Thread rxThread("IsoTpRx");
    rxThread.CreateThread();

    State* raw = st.get();
    auto rxTask = [raw]() {
        dmq::ByteReader br;
        const int rc = raw->rxEnd.Receive(br, raw->rxHdr);
        if (rc == 0) {
            raw->rxPayload.assign(br.data(), br.size());
        }
        raw->rxRc.store(rc, std::memory_order_release);
        raw->rxDone.Signal();
    };
    dmq::MakeDelegate(rxTask, rxThread)();

    // Give RX thread a moment to enter Receive()
    dmq::ThisThread::sleep_for(std::chrono::milliseconds(5));

    dmq::ByteWriter bw;
    bw.write(expected.data(), expected.size());

    dmq::transport::DmqHeader txHdr(0x2001u, 42u);

    const int sendRc = st->txEnd.Send(bw, txHdr);
    const bool signaled = st->rxDone.Wait(std::chrono::milliseconds(2000));

    st->txEnd.Close();
    st->rxEnd.Close();
    rxThread.ExitThread();

    const int rxRc = st->rxRc.load(std::memory_order_acquire);
    const bool ok = (sendRc == 0) && signaled && (rxRc == 0) &&
                    (st->rxHdr.GetId() == 0x2001u) &&
                    (st->rxHdr.GetSeqNum() == 42u) &&
                    (st->rxPayload.size() == expected.size()) &&
                    (std::memcmp(st->rxPayload.data(), expected.data(), expected.size()) == 0);

    std::printf("  [%s] Raw ISO-TP (%s, %u B payload): sendRc=%d rxRc=%d rxLen=%u\n",
        ok ? "PASS" : "FAIL",
        useFd ? "CAN-FD" : "Classic",
        static_cast<unsigned>(payloadBytes),
        sendRc, rxRc, static_cast<unsigned>(st->rxPayload.size()));
    return ok;
}

// ---------------------------------------------------------------------------
// Test 2: Full LinkNode<IsoTpTransport> + DataBus + ServiceLink RPC loopback
// ---------------------------------------------------------------------------
inline bool RunLinkNodeTest(dmq::transport::ICanBus& hwBus, bool useFd)
{
    using CanTransport  = dmq::transport::IsoTpTransport<256u>;
    using CanLink       = dmq::databus::LinkNode<CanTransport>;
    using dmq::databus::DataBus;
    using dmq::databus::Reliability;
    using dmq::databus::RequestResult;

    constexpr uint32_t ID_A_TO_B = 0x120u;
    constexpr uint32_t ID_B_TO_A = 0x121u;

    DataBus::ResetForTesting();

    struct State {
        dmq::transport::CanLoopbackDemux<32u> demux;
        // Before the links that use them: members are destroyed in reverse
        // order, so the links (and their topics and services) go first
        dmq::serialization::Serializer<void(TelemetryMsg)> telemSer;
        dmq::serialization::Serializer<void(CalibReq)>     reqSer;
        dmq::serialization::Serializer<void(CalibResp)>    respSer;
        CanLink linkA;
        CanLink linkB;
        dmq::Semaphore telemSem;
        TelemetryMsg   gotTelem;

        explicit State(dmq::transport::ICanBus& bus)
            : demux(bus, ID_B_TO_A, ID_A_TO_B)
            , linkA("canA")
            , linkB("canB")
        {}
    };

    auto st = std::make_unique<State>(hwBus);

    dmq::transport::IsoTpConfig cfgA{};
    cfgA.txId      = ID_A_TO_B;
    cfgA.rxId      = ID_B_TO_A;
    cfgA.useFd     = useFd;
    cfgA.blockSize = 4u;

    dmq::transport::IsoTpConfig cfgB{};
    cfgB.txId      = ID_B_TO_A;
    cfgB.rxId      = ID_A_TO_B;
    cfgB.useFd     = useFd;
    cfgB.blockSize = 4u;

    if (st->linkA.GetTransport().Create(st->demux.EndpointA(), cfgA) != 0 ||
        st->linkB.GetTransport().Create(st->demux.EndpointB(), cfgB) != 0)
    {
        std::printf("  [FAIL] LinkNode (%s): transport Create() failed\n",
            useFd ? "CAN-FD" : "Classic");
        return false;
    }

    st->linkA.GetTransport().SetRecvTimeout(std::chrono::milliseconds(10));
    st->linkB.GetTransport().SetRecvTimeout(std::chrono::milliseconds(10));

    // Telemetry topic: Node A publishes "sensor/telem" -> Node B receives on "sensor/telem_rx" (RELIABLE)
    st->linkA.Send<TelemetryMsg>("sensor/telem", 1001u, st->telemSer, Reliability::RELIABLE);
    st->linkB.Receive<TelemetryMsg>("sensor/telem_rx", 1001u, st->telemSer);

    State* raw = st.get();
    auto telemSub = DataBus::Subscribe<TelemetryMsg>("sensor/telem_rx",
        [raw](const TelemetryMsg& m) {
            raw->gotTelem = m;
            raw->telemSem.Signal();
        });

    // ServiceLink RPC: Node A calls service 2001 -> Node B serves and replies
    st->linkA.Services().AddService<CalibReq, CalibResp>(2001u, st->reqSer, st->respSer);
    st->linkB.Services().AddService<CalibReq, CalibResp>(2001u, st->reqSer, st->respSer);
    st->linkB.Services().Serve<CalibReq, CalibResp>(2001u,
        dmq::MakeDelegate(+[](const CalibReq& req) -> RequestResult<CalibResp> {
            CalibResp r;
            r.channel = req.channel;
            r.applied = req.offset * 2;
            r.ok      = 1u;
            return r;
        }));

#if defined(CAN_TARGET_STM32F4) || defined(CAN_TARGET_STM32H755) || defined(CAN_TARGET_ESP32S3)
    // MCU: the receive threads sleep in Receive() until the CAN interrupt's
    // queue has a frame (event-driven, no 5 ms poll timer)
    constexpr auto recvMode = CanLink::RecvMode::INTERNAL_BLOCKING;
#else
    constexpr auto recvMode = CanLink::RecvMode::INTERNAL_THREAD;
#endif
    if (!st->linkA.Start("canB", recvMode) || !st->linkB.Start("canA", recvMode)) {
        std::printf("  [FAIL] LinkNode (%s): Start() failed\n", useFd ? "CAN-FD" : "Classic");
        st->linkA.Stop();
        st->linkB.Stop();
        DataBus::ResetForTesting();
        return false;
    }

    // 1. Multi-frame DataBus telemetry publish (note makes payload > 80 bytes -> multi-frame ISO-TP!)
    TelemetryMsg pubMsg;
    pubMsg.seq        = 77u;
    pubMsg.tempMilliC = 24850;
    pubMsg.pressurePa = 101325u;
    pubMsg.note       = "DelegateMQ CAN ISO-TP multi-frame DataBus telemetry payload check 0123456789";

    DataBus::Publish<TelemetryMsg>("sensor/telem", pubMsg);
    const bool telemOk = st->telemSem.Wait(std::chrono::milliseconds(3000)) &&
                         (st->gotTelem.seq == pubMsg.seq) &&
                         (st->gotTelem.tempMilliC == pubMsg.tempMilliC) &&
                         (st->gotTelem.pressurePa == pubMsg.pressurePa) &&
                         (st->gotTelem.note == pubMsg.note);

    // 2. Blocking ServiceLink RPC round-trip over CAN
    CalibReq req;
    req.channel = 3u;
    req.offset  = -125;
    auto reply = st->linkA.Services().Request<CalibReq, CalibResp>(2001u, req, std::chrono::milliseconds(3000));
    const bool rpcOk = static_cast<bool>(reply) &&
                       (reply.value->channel == 3u) &&
                       (reply.value->applied == -250) &&
                       (reply.value->ok == 1u);

    st->linkA.Stop();
    st->linkB.Stop();
    DataBus::ResetForTesting();

    const bool ok = telemOk && rpcOk;
    std::printf("  [%s] LinkNode + DataBus + ServiceLink (%s): telem=%s rpc=%s\n",
        ok ? "PASS" : "FAIL",
        useFd ? "CAN-FD" : "Classic",
        telemOk ? "ok" : "FAIL",
        rpcOk ? "ok" : "FAIL");
    return ok;
}

// ---------------------------------------------------------------------------
// Entry point invoked by every target after hardware/bus bring-up
// ---------------------------------------------------------------------------
inline bool RunCanLoopbackApp(dmq::transport::ICanBus& hwBus, bool testFd, const char* targetName)
{
    std::printf("\n============================================================\n");
    std::printf("  DelegateMQ CAN / ISO-TP Loopback Self-Test\n");
    std::printf("  Target : %s\n", targetName);
    std::printf("  Mode   : Classic CAN (8 B)%s\n", testFd ? " + CAN-FD (64 B)" : "");
    std::printf("============================================================\n");

    bool allOk = true;

    // Classic CAN 8-byte tests (all 4 targets)
    allOk = RunRawIsoTpTest(hwBus, false, 6u)   && allOk;   // Single Frame (SF)
    allOk = RunRawIsoTpTest(hwBus, false, 150u) && allOk;   // Multi-frame (~22 frames, BS=4, seq rollover)
    allOk = RunLinkNodeTest(hwBus, false)       && allOk;   // Full LinkNode + DataBus + ServiceLink RPC

    // CAN-FD 64-byte tests (STM32H755 FDCAN, Linux SocketCAN --fd, Host --mock)
    if (testFd) {
        allOk = RunRawIsoTpTest(hwBus, true, 36u)  && allOk;  // CAN-FD Single Frame (48 B DLC padded)
        allOk = RunRawIsoTpTest(hwBus, true, 200u) && allOk;  // CAN-FD Multi-frame (4 frames)
        allOk = RunLinkNodeTest(hwBus, true)       && allOk;  // Full LinkNode + DataBus + ServiceLink over FD
    }

    std::printf("------------------------------------------------------------\n");
    std::printf("  RESULT: %s\n", allOk ? "ALL CAN LOOPBACK TESTS PASSED" : "FAILED");
    std::printf("============================================================\n");
    std::fflush(stdout);
    return allOk;
}

} // namespace can_loopback

#endif // DMQ_CAN_LOOPBACK_APP_H
