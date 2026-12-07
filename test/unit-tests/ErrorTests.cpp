// dmq::SetErrorHandler(), dmq::GetErrorHandler(), dmq::ReportError(), and
// end-to-end reporting from DelegateMQ subsystems (extras/util/Error.h).

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include <atomic>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct CapturedEvent {
    dmq::ErrorSource source = dmq::ErrorSource::DATABUS;
    int code = 0;
    int aux = 0;
    uint16_t id = 0;
    uint16_t seq = 0;
    std::string name;
};

struct CaptureState {
    std::mutex mtx;
    std::vector<CapturedEvent> events;
    bool recurseOnce = false;
};

CaptureState& State() {
    static CaptureState s;
    return s;
}

void ResetCapture() {
    std::lock_guard<std::mutex> lock(State().mtx);
    State().events.clear();
    State().recurseOnce = false;
}

void CaptureHandler(const dmq::ErrorEvent& e) {
    bool shouldRecurse = false;
    {
        std::lock_guard<std::mutex> lock(State().mtx);
        State().events.push_back(CapturedEvent{
            e.source, e.code, e.aux, e.id, e.seq, e.name ? e.name : ""
        });
        if (State().recurseOnce) {
            State().recurseOnce = false;
            shouldRecurse = true;
        }
    }
    if (shouldRecurse) {
        // Must be skipped by the re-entrancy guard without recursing
        dmq::ReportError(dmq::ErrorSource::TIMER, 99, 0, 0, 0, "recursive");
    }
}

class FailingSendTransport : public dmq::transport::ITransport {
public:
    int sendReturn = -42;
    int recvReturn = dmq::transport::ITransport::RECEIVE_NO_DATA;
    int Send(const dmq::ByteWriter&, const dmq::transport::DmqHeader&) override { return sendReturn; }
    int Receive(dmq::ByteReader&, dmq::transport::DmqHeader&) override { return recvReturn; }
};

class FailingByteStream : public dmq::transport::IByteStream {
public:
    bool Write(const uint8_t*, size_t) override { return false; }
    int Read(uint8_t*, size_t, dmq::Duration) override { return 0; }
};

} // namespace

void ErrorTests()
{
    const dmq::ErrorHandler saved = dmq::GetErrorHandler();

    // 1. No handler set: ReportError() is a safe no-op
    dmq::SetErrorHandler(nullptr);
    DMQ_ASSERT_TRUE(dmq::GetErrorHandler() == nullptr);
    ResetCapture();
    dmq::ReportError(dmq::ErrorSource::DATABUS, 1, 2, 3, 4, "ignored");
    DMQ_ASSERT_TRUE(State().events.empty());

    // 2. ErrorSourceName() covers every enum value
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::DATABUS), "DATABUS") == 0);
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::REMOTE), "REMOTE") == 0);
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::TRANSPORT), "TRANSPORT") == 0);
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::RELIABILITY), "RELIABILITY") == 0);
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::SERVICE), "SERVICE") == 0);
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::THREAD), "THREAD") == 0);
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::TIMER), "TIMER") == 0);
    DMQ_ASSERT_TRUE(std::strcmp(dmq::ErrorSourceName(dmq::ErrorSource::REPORTER), "REPORTER") == 0);

    // 3. Direct ReportError() preserves all fields & re-entrancy guard blocks recursion
    dmq::SetErrorHandler(&CaptureHandler);
    DMQ_ASSERT_TRUE(dmq::GetErrorHandler() == &CaptureHandler);
    ResetCapture();
    State().recurseOnce = true;
    const uint32_t skippedBefore = dmq::GetErrorSkippedCount();
    dmq::ReportError(dmq::ErrorSource::REMOTE, 7, -3, 100, 55, "test/topic");
    DMQ_ASSERT_TRUE(State().events.size() == 1);
    DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::REMOTE);
    DMQ_ASSERT_TRUE(State().events[0].code == 7);
    DMQ_ASSERT_TRUE(State().events[0].aux == -3);
    DMQ_ASSERT_TRUE(State().events[0].id == 100);
    DMQ_ASSERT_TRUE(State().events[0].seq == 55);
    DMQ_ASSERT_TRUE(State().events[0].name == "test/topic");
    DMQ_ASSERT_TRUE(dmq::GetErrorSkippedCount() == skippedBefore + 1);

    // 4. DataBus: ERR_NO_SERIALIZER fires UNLATCHED to SetErrorHandler while
    //    DataBus::SubscribeError stays latched (1 local, 3 global for 3 publishes).
#if defined(DMQ_DATABUS)
    {
        dmq::databus::DataBus::ResetForTesting();
        dmq::databus::DataBus::EnableContinuousErrors(false);
        ResetCapture();

        FailingSendTransport transport;
        auto participant = dmq::xmake_shared<dmq::databus::Participant>(transport);
        participant->AddRemoteTopic("err/noser", 200);
        dmq::databus::DataBus::AddParticipant(participant);

        int localCount = 0;
        auto conn = dmq::databus::DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError) {
            ++localCount;
        });

        dmq::databus::DataBus::Publish<int>("err/noser", 1);
        dmq::databus::DataBus::Publish<int>("err/noser", 2);
        dmq::databus::DataBus::Publish<int>("err/noser", 3);

        DMQ_ASSERT_TRUE(localCount == 1);
        DMQ_ASSERT_TRUE(State().events.size() == 3);
        DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::DATABUS);
        DMQ_ASSERT_TRUE(State().events[0].code == static_cast<int>(dmq::DelegateError::ERR_NO_SERIALIZER));
        DMQ_ASSERT_TRUE(State().events[0].name == "err/noser");

        // Participant::ProcessIncoming() negative error surfaces with aux code
        ResetCapture();
        transport.recvReturn = -7;
        DMQ_ASSERT_TRUE(participant->ProcessIncoming() == -7);
        DMQ_ASSERT_TRUE(State().events.size() == 1);
        DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::DATABUS);
        DMQ_ASSERT_TRUE(State().events[0].code == static_cast<int>(dmq::DelegateError::ERR_TRANSPORT_RECEIVE));
        DMQ_ASSERT_TRUE(State().events[0].aux == -7);

        dmq::databus::DataBus::ResetForTesting();
    }
#endif

    // 5. DelegateRemote / RemoteChannel: ERR_DISPATCH preserves aux and fires
    //    alongside the channel's own SetErrorHandler (no double global emit)
    {
        ResetCapture();
        FailingSendTransport transport;
        transport.sendReturn = -9;
        dmq::serialization::serializer::Serializer<void(int)> ser;
        dmq::RemoteChannel<void(int)> ch(transport, ser, 321);

        int localCalls = 0;
        ch.SetErrorHandler(dmq::MakeDelegate(std::function<void(dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux)>(
            [&](dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux) {
                ++localCalls;
            })));

        ch(123);
        DMQ_ASSERT_TRUE(localCalls == 1);
        DMQ_ASSERT_TRUE(State().events.size() == 1);
        DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::REMOTE);
        DMQ_ASSERT_TRUE(State().events[0].code == static_cast<int>(dmq::DelegateError::ERR_DISPATCH));
        DMQ_ASSERT_TRUE(State().events[0].aux == -9);
        DMQ_ASSERT_TRUE(State().events[0].id == 321);
    }

    // 6. TransportMonitor & RetryMonitor: SEQ_COLLISION & DELIVERY_FAILED
    {
        ResetCapture();
        FailingSendTransport transport;
        transport.sendReturn = -1;
        dmq::util::TransportMonitor monitor;
        dmq::util::RetryMonitor retry(transport, monitor, 1);

        // Collision on TransportMonitor::Add
        DMQ_ASSERT_TRUE(monitor.Add(10, 50));
        DMQ_ASSERT_TRUE(!monitor.Add(10, 50));
        DMQ_ASSERT_TRUE(State().events.size() == 1);
        DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::RELIABILITY);
        DMQ_ASSERT_TRUE(State().events[0].code == static_cast<int>(dmq::ReliabilityError::SEQ_COLLISION));
        DMQ_ASSERT_TRUE(State().events[0].id == 50);
        DMQ_ASSERT_TRUE(State().events[0].seq == 10);

        // Immediate send failure on RetryMonitor -> DELIVERY_FAILED
        ResetCapture();
        dmq::ByteWriter os;
        os.write("x", 1);
        dmq::transport::DmqHeader hdr(51, 11);
        DMQ_ASSERT_TRUE(retry.SendWithRetry(os, hdr) == -1);
        DMQ_ASSERT_TRUE(State().events.size() == 1);
        DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::RELIABILITY);
        DMQ_ASSERT_TRUE(State().events[0].code == static_cast<int>(dmq::ReliabilityError::DELIVERY_FAILED));
        DMQ_ASSERT_TRUE(State().events[0].id == 51);
        DMQ_ASSERT_TRUE(State().events[0].seq == 11);
    }

    // 7. Thread queue drop under FullPolicy::DROP
#if defined(DMQ_HAS_THREADING)
    {
        ResetCapture();
        dmq::os::Thread worker("ErrDropThread", 1, dmq::os::FullPolicy::DROP);
        worker.CreateThread();

        std::atomic<bool> blockWorker{ true };
        std::atomic<bool> inHandler{ false };
        auto blocker = dmq::MakeDelegate(std::function<void()>([&]() {
            inHandler.store(true);
            while (blockWorker.load())
                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }), worker);
        blocker();
        while (!inHandler.load())
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));

        // Queue size is 1: first fills the queue, second drops
        auto nop = dmq::MakeDelegate(std::function<void()>([]() {}), worker);
        nop();
        nop();

        blockWorker.store(false);
        worker.ExitThread();

        bool sawDrop = false;
        for (const auto& ev : State().events) {
            if (ev.source == dmq::ErrorSource::THREAD &&
                ev.code == static_cast<int>(dmq::ThreadError::QUEUE_DROPPED) &&
                ev.name == "ErrDropThread") {
                sawDrop = true;
                break;
            }
        }
        DMQ_ASSERT_TRUE(sawDrop);
    }
#endif

    // 8. FramedStreamTransport & ShmRingTransport transport errors
    {
        ResetCapture();
        FailingByteStream stream;
        dmq::transport::FramedStreamTransport<64> framed(&stream);
        dmq::ByteWriter os;
        os.write("hi", 2);
        dmq::transport::DmqHeader hdr(1, 1);
        DMQ_ASSERT_TRUE(framed.Send(os, hdr) == -1);
        DMQ_ASSERT_TRUE(State().events.size() == 1);
        DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::TRANSPORT);
        DMQ_ASSERT_TRUE(State().events[0].code == static_cast<int>(dmq::transport::StreamError::WRITE_FAILED));

        // ShmRingTransport malformed slot
        ResetCapture();
        dmq::transport::ShmRingTransport<4, 32>::ControlBlock block{};
        dmq::transport::ShmRingTransport<4, 32> sideA, sideB;
        DMQ_ASSERT_TRUE(sideA.Create(block, dmq::transport::ShmRingTransport<4, 32>::Side::A) == 0);
        DMQ_ASSERT_TRUE(sideB.Create(block, dmq::transport::ShmRingTransport<4, 32>::Side::B) == 0);
        // Corrupt slot 0 header directly and advance head
        std::memset(block.aToB.slots[0].header, 0, sizeof(block.aToB.slots[0].header));
        block.aToB.head.store(1, std::memory_order_release);

        dmq::ByteReader is;
        dmq::transport::DmqHeader rxHdr;
        DMQ_ASSERT_TRUE(sideB.Receive(is, rxHdr) == dmq::transport::SHM_ERR_BAD_SLOT);
        DMQ_ASSERT_TRUE(State().events.size() == 1);
        DMQ_ASSERT_TRUE(State().events[0].source == dmq::ErrorSource::TRANSPORT);
        DMQ_ASSERT_TRUE(State().events[0].code == static_cast<int>(dmq::transport::SHM_ERR_BAD_SLOT));
    }

    // 9. Concurrent calls from two threads both execute without dropping each other
    {
        static std::atomic<int> s_inside{ 0 };
        static std::atomic<int> s_maxConcurrent{ 0 };
        static std::atomic<int> s_handled{ 0 };
        s_inside.store(0);
        s_maxConcurrent.store(0);
        s_handled.store(0);

        auto concurrentHandler = [](const dmq::ErrorEvent&) {
            const int cur = s_inside.fetch_add(1) + 1;
            int prev = s_maxConcurrent.load();
            while (cur > prev && !s_maxConcurrent.compare_exchange_weak(prev, cur)) {}
            // Wait briefly so the second thread overlaps inside the handler
            for (int i = 0; i < 50 && s_maxConcurrent.load() < 2; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            s_handled.fetch_add(1);
            s_inside.fetch_sub(1);
        };

        const uint32_t skippedBefore = dmq::GetErrorSkippedCount();
        dmq::SetErrorHandler(concurrentHandler);
        std::thread t1([]() { dmq::ReportError(dmq::ErrorSource::DATABUS, 1, 0, 0, 0, "t1"); });
        std::thread t2([]() { dmq::ReportError(dmq::ErrorSource::DATABUS, 2, 0, 0, 0, "t2"); });
        t1.join();
        t2.join();
        DMQ_ASSERT_TRUE(s_handled.load() == 2);
        DMQ_ASSERT_TRUE(s_maxConcurrent.load() == 2);
        DMQ_ASSERT_TRUE(dmq::GetErrorSkippedCount() == skippedBefore);
    }

    dmq::SetErrorHandler(saved);
    std::cout << "ErrorTests PASSED!" << std::endl;
}
