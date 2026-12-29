#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <queue>
#include <atomic>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

#if defined(DMQ_DATABUS)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;

// Simple loopback transport for testing
class DataBusLoopbackTransport : public ITransport {
public:
    struct Packet {
        DmqHeader header;
        std::vector<char> data;
    };

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
        m_queue.push({header, std::vector<char>(os.data(), os.data() + os.size())});
        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        if (m_queue.empty()) return -1;
        m_current = std::move(m_queue.front());   // the reader views it until the next Receive()
        m_queue.pop();
        header = m_current.header;
        is.assign(m_current.data.data(), m_current.data.size());
        return 0;
    }

    /// Queue a message as if received from another node.
    void Inject(const DmqHeader& header, const xstring& payload) {
        m_queue.push({header, std::vector<char>(payload.begin(), payload.end())});
    }

private:
    std::queue<Packet> m_queue;
    Packet m_current;
};

// Send() blocks while held, then fails: a send whose error arrives later
class HoldFailTransport : public ITransport {
public:
    int Send(const dmq::ByteWriter&, const DmqHeader&) override {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_entered = true;
        m_cv.notify_all();
        m_cv.wait(lock, [this] { return !m_hold; });
        ++m_sends;
        m_cv.notify_all();
        return -1;
    }
    int Receive(dmq::ByteReader&, DmqHeader&) override { return -1; }

    void Release() { std::lock_guard<std::mutex> lock(m_mutex); m_hold = false; m_cv.notify_all(); }
    bool WaitForEntered() {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::seconds(3), [this] { return m_entered; });
    }
    bool WaitForSends(int n) {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::seconds(3), [&] { return m_sends >= n; });
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_hold = true;
    bool m_entered = false;
    int m_sends = 0;
};

int DataBusRemoteTestMain() {
    std::cout << "Starting DataBusRemoteTest..." << std::endl;

    // 1. Basic remote publish/subscribe via loopback transport
    {
        DataBus::ResetForTesting();
        DataBusLoopbackTransport transport;
        dmq::serialization::serializer::Serializer<void(int)> serializer;

        auto nodeB = std::make_shared<Participant>(transport);
        int receivedValue = 0;
        nodeB->RegisterHandler<int>(100, serializer, [&](int val) {
            receivedValue = val;
        });

        auto nodeA_participant = std::make_shared<Participant>(transport);
        nodeA_participant->AddRemoteTopic("remote/topic", 100);
        DataBus::AddParticipant(nodeA_participant);
        DataBus::RegisterSerializer<int>("remote/topic", serializer);

        DataBus::Publish<int>("remote/topic", 42);
        nodeB->ProcessIncoming();

        DMQ_ASSERT_TRUE(receivedValue == 42);
    }

    // 2. PublishLocal vs Publish — PublishLocal skips remote participants
    {
        DataBus::ResetForTesting();
        dmq::serialization::serializer::Serializer<void(int)> serializer;

        // Count how many times the transport is asked to send
        struct CountingTransport : public ITransport {
            int sendCount = 0;
            int Send(const dmq::ByteWriter&, const DmqHeader&) override { sendCount++; return 0; }
            int Receive(dmq::ByteReader&, DmqHeader&) override { return -1; }
        } countingTransport;

        auto participant = std::make_shared<Participant>(countingTransport);
        participant->AddRemoteTopic("local/topic", 200);
        DataBus::AddParticipant(participant);
        DataBus::RegisterSerializer<int>("local/topic", serializer);

        bool localReceived = false;
        auto conn = DataBus::Subscribe<int>("local/topic", [&](int) { localReceived = true; });

        // PublishLocal: local subscriber gets it; transport is NOT called
        DataBus::PublishLocal<int>("local/topic", 1);
        DMQ_ASSERT_TRUE(localReceived == true);
        DMQ_ASSERT_TRUE(countingTransport.sendCount == 0);

        // Publish: local subscriber gets it AND transport is called
        localReceived = false;
        DataBus::Publish<int>("local/topic", 2);
        DMQ_ASSERT_TRUE(localReceived == true);
        DMQ_ASSERT_TRUE(countingTransport.sendCount == 1);

        // The same participant added again is ignored (logged): still one send
        DataBus::AddParticipant(participant);
        DataBus::Publish<int>("local/topic", 3);
        DMQ_ASSERT_TRUE(countingTransport.sendCount == 2);
    }

    // 3. AddIncomingTopic vs AddRelayTopic
    //    AddIncomingTopic → handler calls PublishLocal → does NOT re-forward to remote
    //    AddRelayTopic    → handler calls Publish     → DOES re-forward to remote
    {
        dmq::serialization::serializer::Serializer<void(int)> serializer;

        // Shared helper: inject one serialized int packet into transport via a temporary source node
        auto injectPacket = [&](DataBusLoopbackTransport& transport, dmq::DelegateRemoteId remoteId, int value) {
            Participant sourceNode(transport);
            sourceNode.AddRemoteTopic("src/inject", remoteId);
            sourceNode.Send("src/inject", value, serializer);
        };

        // 3a. AddIncomingTopic → PublishLocal → no re-forward
        {
            DataBus::ResetForTesting();

            struct CountingTransport : public ITransport {
                int sendCount = 0;
                int Send(const dmq::ByteWriter&, const DmqHeader&) override { sendCount++; return 0; }
                int Receive(dmq::ByteReader&, DmqHeader&) override { return -1; }
            } downstreamTransport;

            // Register a downstream participant that would receive re-forwarded data
            auto downParticipant = std::make_shared<Participant>(downstreamTransport);
            downParticipant->AddRemoteTopic("relay/data", 300);
            DataBus::AddParticipant(downParticipant);
            DataBus::RegisterSerializer<int>("relay/data", serializer);

            int localValue = -1;
            auto conn = DataBus::Subscribe<int>("relay/data", [&](int v) { localValue = v; });

            DataBusLoopbackTransport upstreamTransport;
            auto incomingParticipant = std::make_shared<Participant>(upstreamTransport);
            DataBus::AddIncomingTopic<int>("relay/data", 400, *incomingParticipant, serializer);

            injectPacket(upstreamTransport, 400, 55);
            incomingParticipant->ProcessIncoming(); // → PublishLocal("relay/data", 55)

            DMQ_ASSERT_TRUE(localValue == 55);                  // local subscriber got it
            DMQ_ASSERT_TRUE(downstreamTransport.sendCount == 0); // NOT re-forwarded
        }

        // 3b. AddRelayTopic → Publish → re-forwards to registered remote participants
        {
            DataBus::ResetForTesting();

            struct CountingTransport : public ITransport {
                int sendCount = 0;
                int Send(const dmq::ByteWriter&, const DmqHeader&) override { sendCount++; return 0; }
                int Receive(dmq::ByteReader&, DmqHeader&) override { return -1; }
            } downstreamTransport;

            auto downParticipant = std::make_shared<Participant>(downstreamTransport);
            downParticipant->AddRemoteTopic("relay/data", 300);
            DataBus::AddParticipant(downParticipant);
            DataBus::RegisterSerializer<int>("relay/data", serializer);

            int localValue = -1;
            auto conn = DataBus::Subscribe<int>("relay/data", [&](int v) { localValue = v; });

            DataBusLoopbackTransport upstreamTransport;
            auto relayParticipant = std::make_shared<Participant>(upstreamTransport);
            DataBus::AddRelayTopic<int>("relay/data", 400, *relayParticipant, serializer);

            injectPacket(upstreamTransport, 400, 77);
            relayParticipant->ProcessIncoming(); // → Publish("relay/data", 77)

            DMQ_ASSERT_TRUE(localValue == 77);                   // local subscriber got it
            DMQ_ASSERT_TRUE(downstreamTransport.sendCount > 0);  // WAS re-forwarded
        }

        // 3c. AddRelayTopic on a duplex link — the inbound participant is also registered
        //     with AddParticipant (it sends other topics on the same link). Relayed data must
        //     go downstream only, never echo back out the link it arrived on.
        {
            DataBus::ResetForTesting();

            struct CountingTransport : public ITransport {
                int sendCount = 0;
                int Send(const dmq::ByteWriter&, const DmqHeader&) override { sendCount++; return 0; }
                int Receive(dmq::ByteReader&, DmqHeader&) override { return -1; }
            } downstreamTransport;

            // Loopback that also counts sends made after the test packet is injected
            struct CountingLoopbackTransport : public DataBusLoopbackTransport {
                int sendCount = 0;
                int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
                    sendCount++;
                    return DataBusLoopbackTransport::Send(os, header);
                }
            } upstreamTransport;

            auto downParticipant = std::make_shared<Participant>(downstreamTransport);
            downParticipant->AddRemoteTopic("relay/data", 300);
            DataBus::AddParticipant(downParticipant);
            DataBus::RegisterSerializer<int>("relay/data", serializer);

            auto relayParticipant = std::make_shared<Participant>(upstreamTransport);
            DataBus::AddParticipant(relayParticipant);  // duplex: same link is also an outgoing participant
            DataBus::AddRelayTopic<int>("relay/data", 400, *relayParticipant, serializer);

            injectPacket(upstreamTransport, 400, 88);
            upstreamTransport.sendCount = 0;           // ignore the injection send itself
            relayParticipant->ProcessIncoming();       // → Publish("relay/data", 88)

            DMQ_ASSERT_TRUE(downstreamTransport.sendCount > 0);  // forwarded downstream
            DMQ_ASSERT_TRUE(upstreamTransport.sendCount == 0);   // NOT echoed back upstream
        }
    }

    // 4. Participant::SetSendThread — transport.Send executes on the send thread, not caller
    {
        DataBus::ResetForTesting();
        dmq::serialization::serializer::Serializer<void(int)> serializer;

        dmq::os::Thread sendWorker("RemoteSendWorker");
        sendWorker.CreateThread();

        std::atomic<bool> sendCalledOnWorker{false};

        class TrackingTransport : public ITransport {
        public:
            dmq::os::Thread* expectedThread = nullptr;
            std::atomic<bool>* calledOnWorker = nullptr;
            int Send(const dmq::ByteWriter&, const DmqHeader&) override {
                if (calledOnWorker)
                    calledOnWorker->store(expectedThread->IsCurrentThread());
                return 0;
            }
            int Receive(dmq::ByteReader&, DmqHeader&) override { return -1; }
        } trackingTransport;

        trackingTransport.expectedThread = &sendWorker;
        trackingTransport.calledOnWorker = &sendCalledOnWorker;

        auto participant = std::make_shared<Participant>(trackingTransport);
        participant->AddRemoteTopic("send/topic", 500);
        participant->SetSendThread(&sendWorker);
        DataBus::AddParticipant(participant);
        DataBus::RegisterSerializer<int>("send/topic", serializer);

        DataBus::Publish<int>("send/topic", 42); // returns immediately; send is async

        int retries = 0;
        while (!sendCalledOnWorker && retries++ < 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));

        DMQ_ASSERT_TRUE(sendCalledOnWorker == true);

        sendWorker.ExitThread();
    }

    // 5. DmqHeader wire format: 10 bytes, big-endian, node ID and version.
    {
        DmqHeader h(0x1234, 0x5678, 0x9ABC);
        h.SetNodeId(7);
        uint8_t buf[DmqHeader::HEADER_SIZE] = {};
        h.Encode(buf);
        const uint8_t expected[DmqHeader::HEADER_SIZE] =
            { 0xAA, 0x55, 7, DmqHeader::VERSION, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC };
        for (size_t i = 0; i < DmqHeader::HEADER_SIZE; ++i)
            DMQ_ASSERT_TRUE(buf[i] == expected[i]);

        DmqHeader d;
        d.Decode(buf);
        DMQ_ASSERT_TRUE(d.IsValid());
        DMQ_ASSERT_TRUE(d.GetNodeId() == 7);
        DMQ_ASSERT_TRUE(d.GetId() == 0x1234);
        DMQ_ASSERT_TRUE(d.GetSeqNum() == 0x5678);
        DMQ_ASSERT_TRUE(d.GetLength() == 0x9ABC);

        buf[3] = DmqHeader::VERSION + 1;   // well-formed frame, unknown version
        d.Decode(buf);
        DMQ_ASSERT_TRUE(d.HasValidMarker());
        DMQ_ASSERT_TRUE(!d.IsValid());

        // New headers carry this process's node ID.
        const uint8_t saved = DmqHeader::GetLocalNodeId();
        DmqHeader::SetLocalNodeId(42);
        DMQ_ASSERT_TRUE(DmqHeader(1, 2).GetNodeId() == 42);
        DmqHeader::SetLocalNodeId(saved);
    }

    // 6. Duplicate filtering is per sending node. Two nodes may use the same
    //    sequence number for the same remote ID; only a repeat from the same node
    //    (a retry) is a duplicate.
    {
        DataBus::ResetForTesting();
        DataBusLoopbackTransport transport;
        dmq::serialization::serializer::Serializer<void(int)> serializer;

        auto receiver = std::make_shared<Participant>(transport);
        int count = 0;
        int last = 0;
        receiver->RegisterHandler<int>(300, serializer, [&](int val) {
            count++;
            last = val;
        });
        // A dropped duplicate is reported, not dropped silently
        int dupSignals = 0;
        uint16_t dupSeq = 0;
        uint8_t dupNode = 0;
        auto dupConn = receiver->OnDuplicateDropped.Connect(dmq::MakeDelegate(
            std::function<void(dmq::DelegateRemoteId, uint16_t, uint8_t)>(
                [&](dmq::DelegateRemoteId, uint16_t seq, uint8_t node) { dupSignals++; dupSeq = seq; dupNode = node; })));

        auto inject = [&](uint8_t node, uint16_t seq, int value) {
            dmq::ByteWriter os;
            serializer.Write(os, value);
            DmqHeader h(300, seq);
            h.SetNodeId(node);
            transport.Inject(h, xstring(os.data(), os.size()));
            receiver->ProcessIncoming();
        };

        inject(1, 5, 10);
        DMQ_ASSERT_TRUE(count == 1 && last == 10);

        inject(2, 5, 20);                  // other node, same seq: delivered
        DMQ_ASSERT_TRUE(count == 2 && last == 20);

        inject(1, 5, 10);                  // same node, same seq: retry, dropped
        DMQ_ASSERT_TRUE(count == 2);
        DMQ_ASSERT_TRUE(receiver->DuplicatesDropped() == 1);
        DMQ_ASSERT_TRUE(dupSignals == 1 && dupSeq == 5 && dupNode == 1);

        inject(1, 6, 11);                  // same node, next seq: delivered
        DMQ_ASSERT_TRUE(count == 3 && last == 11);

        // A header with an unknown version is rejected, not delivered.
        {
            dmq::ByteWriter os;
            serializer.Write(os, 99);
            DmqHeader h(300, 7);
            h.SetNodeId(1);
            h.SetVersion(DmqHeader::VERSION + 1);
            transport.Inject(h, xstring(os.data(), os.size()));
            receiver->ProcessIncoming();
            DMQ_ASSERT_TRUE(count == 3);
        }

        // History expires: once the retry window has passed, the same number
        // from the same node is a restarted sender, not a retry.
        receiver->SetSeqHistoryExpiry(std::chrono::milliseconds(50));
        inject(3, 9, 30);
        DMQ_ASSERT_TRUE(count == 4);
        inject(3, 9, 30);                  // within the window: dropped
        DMQ_ASSERT_TRUE(count == 4);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        inject(3, 9, 31);                  // after the window: delivered
        DMQ_ASSERT_TRUE(count == 5 && last == 31);
    }

    // A node's participant (detail::MakeNodeParticipant()) is held weakly by its
    // channels' error handlers: a send still queued on the send thread when
    // the node destroys the participant fails without reaching it. The same
    // failure with the participant alive is reported, so the error path runs.
    {
        DataBus::ResetForTesting();
        Serializer<void(int)> serializer;
        Thread sendThread("WeakSend");
        sendThread.CreateThread();

        for (int destroy = 0; destroy <= 1; ++destroy) {
            HoldFailTransport transport;
            auto participant = dmq::databus::detail::MakeNodeParticipant(transport);
            participant->SetSendThread(&sendThread);
            participant->AddRemoteTopic("weak/topic", 400);
            std::atomic<int> errors{0};
            auto errConn = participant->SubscribeError([&](const dmq::xstring&, dmq::DelegateError) { errors++; });

            participant->Send<int>("weak/topic", 1, serializer);   // queued: AsyncSend holds the channel
            DMQ_ASSERT_TRUE(transport.WaitForEntered());
            std::weak_ptr<Participant> weak = participant;
            if (destroy) {
                errConn.Disconnect();
                participant.reset();       // the node drops it while the send is held
                DMQ_ASSERT_TRUE(weak.expired());   // nothing (the queued send's error handler) keeps it
            }
            transport.Release();           // the send fails on sendThread
            DMQ_ASSERT_TRUE(transport.WaitForSends(1));
            // Drain sendThread: the failed send's error handling has finished
            (void)dmq::MakeDelegate(+[] {}, sendThread, dmq::WAIT_INFINITE).AsyncInvoke();
            if (!destroy)
                DMQ_ASSERT_TRUE(errors.load() == 1);
        }
        sendThread.ExitThread();
        DataBus::ResetForTesting();
    }

    std::cout << "DataBusRemoteTest PASSED!" << std::endl;
    return 0;
}

#else

int DataBusRemoteTestMain() {
    return 0;
}

#endif
