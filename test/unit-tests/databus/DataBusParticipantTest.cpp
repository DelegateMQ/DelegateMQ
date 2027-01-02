// Regression tests for issue #55 (extras/databus DataBus and Participant):
// a re-registered serializer, network-chosen remote IDs and sender node IDs
// that must not grow tables without bound, topic names in a receive-only
// participant's errors, and a stale last-value cache.
//
// Every check runs synchronously: no send thread is set, so Publish() sends
// inline and ProcessIncoming() delivers before it returns.

#include "delegate-mq/DelegateMQ.h"
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if defined(DMQ_DATABUS)

using namespace dmq::databus;

namespace {

// Prints the failed check, then faults like the other DataBus suites'
// DMQ_ASSERT_TRUE (the runner ignores a suite's return value)
#define PT_CHECK(cond) do { if (!(cond)) { \
    std::cerr << "DataBusParticipantTest failed: " #cond " (line " << __LINE__ << ")" << std::endl; \
    DMQ_ASSERT(); } } while (0)

// Records the bytes of every frame sent
class RecordingTransport : public dmq::transport::ITransport {
public:
    std::vector<std::string> sent;
    int Send(const dmq::ByteWriter& os, const dmq::transport::DmqHeader&) override {
        sent.emplace_back(os.data(), os.size());
        return 0;
    }
    int Receive(dmq::ByteReader&, dmq::transport::DmqHeader&) override { return RECEIVE_NO_DATA; }
};

// Hands ProcessIncoming() one frame per call: the header set by the test,
// and a one-byte payload
class FrameTransport : public dmq::transport::ITransport {
public:
    uint16_t id = 0;
    uint16_t seq = 0;
    uint8_t nodeId = 0;
    char payload[1] = { 'x' };
    int Send(const dmq::ByteWriter&, const dmq::transport::DmqHeader&) override { return 0; }
    int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader& header) override {
        header.SetMarker(dmq::transport::DmqHeader::MARKER);
        header.SetVersion(dmq::transport::DmqHeader::VERSION);
        header.SetId(id);
        header.SetSeqNum(seq);
        header.SetNodeId(nodeId);
        header.SetLength(sizeof(payload));
        is.assign(payload, sizeof(payload));
        return 0;
    }
};

// Writes one tag byte; reads one byte, or fails when told to
class TagSerializer : public dmq::ISerializer<void(int)> {
public:
    explicit TagSerializer(char tag) : m_tag(tag) {}
    bool failRead = false;
    dmq::ByteWriter& Write(dmq::ByteWriter& os, const int&) override {
        os.write(&m_tag, 1);
        return os;
    }
    dmq::ByteReader& Read(dmq::ByteReader& is, int& data) override {
        char c = 0;
        is.read(&c, 1);
        if (failRead) is.setfail();
        data = c;
        return is;
    }
private:
    char m_tag;
};

bool SentWithTag(const RecordingTransport& t, char tag) {
    return !t.sent.empty() && t.sent.back().find(tag) != std::string::npos;
}

// Issue #55, row 1: a second RegisterSerializer() for a topic already sent
// used to free the first serializer while the participant's channel kept a
// raw pointer to it. The channel now owns it and switches on the next publish.
int ReRegisteredSerializer() {
    DataBus::ResetForTesting();
    RecordingTransport transport;
    auto participant = dmq::xmake_shared<Participant>(transport);
    participant->AddRemoteTopic("ser/topic", 100);
    DataBus::AddParticipant(participant);

    auto first = std::make_shared<TagSerializer>('a');
    std::weak_ptr<TagSerializer> firstWeak = first;
    DataBus::RegisterSerializer<int>("ser/topic", std::shared_ptr<dmq::ISerializer<void(int)>>(first));
    first.reset();
    DataBus::Publish<int>("ser/topic", 1);
    PT_CHECK(SentWithTag(transport, 'a'));

    DataBus::RegisterSerializer<int>("ser/topic",
        std::shared_ptr<dmq::ISerializer<void(int)>>(std::make_shared<TagSerializer>('b')));
    // DataBus let go of it, but the channel still holds it
    PT_CHECK(!firstWeak.expired());

    DataBus::Publish<int>("ser/topic", 2);
    PT_CHECK(SentWithTag(transport, 'b'));
    // The replaced channel was the last owner
    PT_CHECK(firstWeak.expired());

    // A serializer the application owns (no ownership given to DataBus) also takes effect
    TagSerializer third('c');
    DataBus::RegisterSerializer<int>("ser/topic", third);
    DataBus::Publish<int>("ser/topic", 3);
    PT_CHECK(SentWithTag(transport, 'c'));

    DataBus::RemoveParticipant(participant);
    std::cout << "  ReRegisteredSerializer passed" << std::endl;
    return 0;
}

// Issue #55, row 2: ForwardParticipantErrors() turns the participant's own
// latch off, and DataBus kept one latch entry per unknown remote ID.
int UnknownRemoteIdsShareOneLatch() {
    DataBus::ResetForTesting();
    DataBus::EnableContinuousErrors(false);
    FrameTransport transport;
    auto participant = dmq::xmake_shared<Participant>(transport);
    auto fwd = DataBus::ForwardParticipantErrors(*participant);

    int noDispatcher = 0;
    dmq::xstring firstTopic;
    auto conn = DataBus::SubscribeError([&](const dmq::xstring& topic, dmq::DelegateError e) {
        if (e == dmq::DelegateError::ERR_NO_DISPATCHER) {
            if (noDispatcher++ == 0) firstTopic = topic;
        }
    });

    for (uint16_t id = 5000; id < 5100; ++id) {
        transport.id = id;
        transport.seq = id;
        PT_CHECK(participant->ProcessIncoming() == 0);
    }
    PT_CHECK(noDispatcher == 1);
    PT_CHECK(firstTopic == "UnknownRemoteId:5000");

    std::cout << "  UnknownRemoteIdsShareOneLatch passed" << std::endl;
    return 0;
}

// Issue #55, row 11: on a receive-only participant every registered channel
// counted as unknown, so their errors shared one latch entry and hid each other.
int ReceiveOnlyErrorsNameTheTopic() {
    DataBus::ResetForTesting();
    FrameTransport transport;
    auto participant = dmq::xmake_shared<Participant>(transport);

    TagSerializer serA('a'), serB('b'), serC('c');
    serA.failRead = serB.failRead = serC.failRead = true;
    DataBus::AddIncomingTopic<int>("in/a", 200, *participant, serA);
    DataBus::AddIncomingTopic<int>("in/b", 201, *participant, serB);
    participant->RegisterHandler<int>(202, serC, [](int) {});

    std::vector<dmq::xstring> topics;
    auto conn = participant->SubscribeError([&](const dmq::xstring& topic, dmq::DelegateError e) {
        if (e == dmq::DelegateError::ERR_DESERIALIZE)
            topics.push_back(topic);
    });

    uint16_t seq = 1;
    for (uint16_t id : { uint16_t(200), uint16_t(201), uint16_t(202) }) {
        transport.id = id;
        transport.seq = seq++;
        PT_CHECK(participant->ProcessIncoming() == 0);
    }
    PT_CHECK(topics.size() == 3);
    PT_CHECK(topics[0] == "in/a");
    PT_CHECK(topics[1] == "in/b");
    PT_CHECK(topics[2] == "RemoteId:202");
    std::cout << "  ReceiveOnlyErrorsNameTheTopic passed" << std::endl;
    return 0;
}

// Issue #55, row 20: duplicate-filter histories are capped at
// DMQ_SEQ_HISTORY_MAX_KEYS. Dropping a live one is reported.
int SeqHistoryCapped() {
    DataBus::ResetForTesting();
    FrameTransport transport;
    auto participant = dmq::xmake_shared<Participant>(transport);
    TagSerializer ser('x');
    int delivered = 0;
    participant->RegisterHandler<int>(300, ser, [&](int) { ++delivered; });

    int capacity = 0;
    auto conn = participant->SubscribeError([&](const dmq::xstring&, dmq::DelegateError e) {
        if (e == dmq::DelegateError::ERR_CAPACITY_EXCEEDED) ++capacity;
    });

    static_assert(dmq::SEQ_HISTORY_MAX_KEYS < 255, "test uses one node ID per history");
    const int senders = static_cast<int>(dmq::SEQ_HISTORY_MAX_KEYS) + 1;
    transport.id = 300;
    transport.seq = 7;
    for (int node = 1; node <= senders; ++node) {
        transport.nodeId = static_cast<uint8_t>(node);
        PT_CHECK(participant->ProcessIncoming() == 0);
    }
    PT_CHECK(delivered == senders);
    PT_CHECK(capacity == 1);    // latched: one report for the participant

    // The newest sender kept its history: its retry is still a duplicate
    PT_CHECK(participant->ProcessIncoming() == 0);
    PT_CHECK(delivered == senders);
    PT_CHECK(participant->DuplicatesDropped() == 1);

    // The evicted sender (node 1) is new again: delivered, not a duplicate
    transport.nodeId = 1;
    PT_CHECK(participant->ProcessIncoming() == 0);
    PT_CHECK(delivered == senders + 1);
    std::cout << "  SeqHistoryCapped passed" << std::endl;
    return 0;
}

// Issue #55, row 20: evicting a history that has already expired loses no
// duplicate protection, so it is not reported.
int SeqHistoryCappedExpired() {
    DataBus::ResetForTesting();
    FrameTransport transport;
    auto participant = dmq::xmake_shared<Participant>(transport);
    participant->SetSeqHistoryExpiry(std::chrono::milliseconds(20));
    TagSerializer ser('x');
    int delivered = 0;
    participant->RegisterHandler<int>(301, ser, [&](int) { ++delivered; });

    int capacity = 0;
    auto conn = participant->SubscribeError([&](const dmq::xstring&, dmq::DelegateError e) {
        if (e == dmq::DelegateError::ERR_CAPACITY_EXCEEDED) ++capacity;
    });

    const int senders = static_cast<int>(dmq::SEQ_HISTORY_MAX_KEYS) + 1;
    transport.id = 301;
    transport.seq = 7;
    for (int node = 1; node <= senders; ++node) {
        // The last one needs room: let every history expire first
        if (node == senders)
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        transport.nodeId = static_cast<uint8_t>(node);
        PT_CHECK(participant->ProcessIncoming() == 0);
    }
    PT_CHECK(delivered == senders);
    PT_CHECK(capacity == 0);
    std::cout << "  SeqHistoryCappedExpired passed" << std::endl;
    return 0;
}

// Issue #55, row 15: turning the last-value cache off kept the old value, which
// a subscriber got after it was turned back on.
int LastValueCacheClearedOnDisable() {
    DataBus::ResetForTesting();
    DataBus::LastValueCache("lvc/topic", true);
    DataBus::Publish<int>("lvc/topic", 1);
    DataBus::LastValueCache("lvc/topic", false);
    DataBus::Publish<int>("lvc/topic", 2);     // not cached: the cache is off

    int received = 0;
    QoS qos;
    qos.lastValueCache = true;
    auto conn = DataBus::Subscribe<int>("lvc/topic", [&](int) { ++received; }, nullptr, qos);
    PT_CHECK(received == 0);

    DataBus::Publish<int>("lvc/topic", 3);
    PT_CHECK(received == 1);
    std::cout << "  LastValueCacheClearedOnDisable passed" << std::endl;
    return 0;
}

} // namespace

int DataBusParticipantTestMain() {
    std::cout << "Starting DataBusParticipantTest..." << std::endl;
    int r = 0;
    r |= ReRegisteredSerializer();
    r |= UnknownRemoteIdsShareOneLatch();
    r |= ReceiveOnlyErrorsNameTheTopic();
    r |= SeqHistoryCapped();
    r |= SeqHistoryCappedExpired();
    r |= LastValueCacheClearedOnDisable();
    DataBus::ResetForTesting();
    if (r == 0)
        std::cout << "DataBusParticipantTest Finished Successfully!" << std::endl;
    return r;
}

#endif // DMQ_DATABUS
