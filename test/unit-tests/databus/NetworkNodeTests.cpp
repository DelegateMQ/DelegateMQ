#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <chrono>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <cstring>

#if defined(DMQ_DATABUS)

#include "delegate-mq/extras/databus/NetworkNode.h"
#include "delegate-mq/extras/util/NetworkConnect.h"

#if defined(_WIN32) || defined(_WIN64)
    #include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"
    using NetworkNodeTestTransport = dmq::transport::Win32UdpTransport;
#elif defined(__linux__)
    #include "delegate-mq/port/transport/linux-udp/LinuxUdpTransport.h"
    using NetworkNodeTestTransport = dmq::transport::LinuxUdpTransport;
    #include <arpa/inet.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <unistd.h>
#else
    #error "NetworkNodeTests.cpp: no UDP transport available for this platform."
#endif

using namespace dmq;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;

namespace {

// Polls pred() until it returns true or timeout elapses. NetworkNode's receive
// path is driven by a background thread + timer, not synchronously by the
// calling thread, so tests must poll rather than assert immediately -- same
// technique as the retry-poll loop in DataBusRemoteTest.cpp (test #4).
template <typename Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout,
             std::chrono::milliseconds pollInterval = std::chrono::milliseconds(10)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(pollInterval);
    }
    return pred();
}

// Serializes as Serializer<void(int)> and records the thread that serialized
// last: a node's participant sends (and serializes) on the node's thread
class ThreadRecordingSerializer : public dmq::ISerializer<void(int)> {
public:
    dmq::ByteWriter& Write(dmq::ByteWriter& os, const int& v) override {
        m_thread = dmq::ThisThread::GetCurrent();
        m_writes++;
        return m_inner.Write(os, v);
    }
    dmq::ByteReader& Read(dmq::ByteReader& is, int& v) override { return m_inner.Read(is, v); }
    dmq::IThread* Thread() const { return m_thread.load(); }
    int Writes() const { return m_writes.load(); }

private:
    Serializer<void(int)> m_inner;
    std::atomic<dmq::IThread*> m_thread{nullptr};
    std::atomic<int> m_writes{0};
};

// A UDP socket bound to a port with no reuse option, for as long as it lives
class PortHolder {
public:
    explicit PortHolder(uint16_t port) {
        m_socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_socket == INVALID_PORT_SOCKET)
            return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        m_bound = ::bind(m_socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    }
    ~PortHolder() {
        if (m_socket == INVALID_PORT_SOCKET)
            return;
#if defined(_WIN32) || defined(_WIN64)
        ::closesocket(m_socket);
#else
        ::close(m_socket);
#endif
    }
    PortHolder(const PortHolder&) = delete;
    PortHolder& operator=(const PortHolder&) = delete;
    bool Bound() const { return m_bound; }

private:
#if defined(_WIN32) || defined(_WIN64)
    static constexpr SOCKET INVALID_PORT_SOCKET = INVALID_SOCKET;
    SOCKET m_socket = INVALID_SOCKET;
#else
    static constexpr int INVALID_PORT_SOCKET = -1;
    int m_socket = -1;
#endif
    bool m_bound = false;
};

// Log lines that name the peer "Ghost" (Start()'s unmatched-name warning)
std::atomic<int> g_ghostWarnings{0};
void CountGhostWarning(dmq::LogLevel level, const char*, const char* msg) {
    if (level == dmq::LogLevel::WRN && msg && std::strstr(msg, "\"Ghost\""))
        g_ghostWarnings++;
}

// Send() with a peer list (#88), in its own frame (each node is large)
void TestPeerListCases() {
    using Node = NetworkNode<NetworkNodeTestTransport>;
    Serializer<void(int)> serializer;   // before the nodes that use it

    // A listed topic reaches the listed peers only, whether Send() runs
    // before or after AddPeer(); a topic with no list still reaches every
    // peer; a peer re-added under the same name gets its topics again.
    {
        DataBus::ResetForTesting();
        auto hub = std::make_unique<Node>();
        auto gui = std::make_unique<Node>();
        auto safety = std::make_unique<Node>();
        DMQ_ASSERT_TRUE(hub->Start("PlHub", 15370));
        DMQ_ASSERT_TRUE(gui->Start("PlGui", 15371));
        DMQ_ASSERT_TRUE(safety->Start("PlSafety", 15372));

        // Each peer receives all three IDs, under its own topic names, so a
        // frame that reaches the wrong peer is counted
        for (auto* n : { gui.get(), safety.get() }) {
            const char* sfx = (n == gui.get()) ? "g" : "s";
            n->Receive<int>(dmq::xstring("nn/pl/all/") + sfx, 8001, serializer);
            n->Receive<int>(dmq::xstring("nn/pl/gui/") + sfx, 8002, serializer);
            n->Receive<int>(dmq::xstring("nn/pl/rel/") + sfx, 8003, serializer);
        }
        std::atomic<int> allG{0}, allS{0}, guiG{0}, guiS{0}, relG{0}, relS{0};
        auto c1 = DataBus::Subscribe<int>("nn/pl/all/g", [&](int) { allG++; });
        auto c2 = DataBus::Subscribe<int>("nn/pl/all/s", [&](int) { allS++; });
        auto c3 = DataBus::Subscribe<int>("nn/pl/gui/g", [&](int) { guiG++; });
        auto c4 = DataBus::Subscribe<int>("nn/pl/gui/s", [&](int) { guiS++; });
        auto c5 = DataBus::Subscribe<int>("nn/pl/rel/g", [&](int) { relG++; });
        auto c6 = DataBus::Subscribe<int>("nn/pl/rel/s", [&](int) { relS++; });

        hub->Send<int>("nn/pl/all", 8001, serializer);                                   // every peer
        hub->Send<int>("nn/pl/gui", 8002, serializer, Reliability::UNRELIABLE, {"GUI"}); // before AddPeer()
        DMQ_ASSERT_TRUE(hub->AddPeer("GUI", "127.0.0.1", 15371));
        DMQ_ASSERT_TRUE(hub->AddPeer("Safety", "127.0.0.1", 15372));
        // After AddPeer(), with a name that matches no peer
        hub->Send<int>("nn/pl/rel", 8003, serializer, Reliability::RELIABLE, {"GUI", "NotAPeer"});

        // Unreliable: publish until one arrives (the first can beat the socket)
        DMQ_ASSERT_TRUE(WaitFor([&] {
            DataBus::Publish<int>("nn/pl/all", 1);
            DataBus::Publish<int>("nn/pl/gui", 2);
            return allG.load() > 0 && allS.load() > 0 && guiG.load() > 0;
        }, std::chrono::milliseconds(3000), std::chrono::milliseconds(50)));
        DataBus::Publish<int>("nn/pl/rel", 3);
        DMQ_ASSERT_TRUE(WaitFor([&] { return relG.load() > 0; }, std::chrono::milliseconds(3000)));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        DMQ_ASSERT_TRUE(guiS.load() == 0 && relS.load() == 0);   // never to Safety

        // Re-added under the same name: its listed topics are mapped again
        DMQ_ASSERT_TRUE(hub->RemovePeer("GUI"));
        DMQ_ASSERT_TRUE(hub->AddPeer("GUI", "127.0.0.1", 15371));
        const int guiBefore = guiG.load();
        DMQ_ASSERT_TRUE(WaitFor([&] {
            DataBus::Publish<int>("nn/pl/gui", 4);
            return guiG.load() > guiBefore;
        }, std::chrono::milliseconds(3000), std::chrono::milliseconds(50)));
        DMQ_ASSERT_TRUE(guiS.load() == 0);

        hub->Stop();
        gui->Stop();
        safety->Stop();
        DataBus::ResetForTesting();
    }

    // Start() warns about a listed name that isn't a peer by then (a typo
    // would otherwise send nothing, silently); a name that is one isn't named
    {
        DataBus::ResetForTesting();
        auto node = std::make_unique<Node>();
        DMQ_ASSERT_TRUE(node->AddPeer("Real", "127.0.0.1", 15378));
        node->Send<int>("nn/pl/ghost", 8005, serializer, Reliability::UNRELIABLE, {"Real", "Ghost"});
        const dmq::LogHandler saved = dmq::GetLogHandler();
        g_ghostWarnings = 0;
        dmq::SetLogHandler(&CountGhostWarning);
        DMQ_ASSERT_TRUE(node->Start("PlWarn", 15377));
        dmq::SetLogHandler(saved);
        DMQ_ASSERT_TRUE(g_ghostWarnings.load() == 1);
        node->Stop();
        DataBus::ResetForTesting();
    }

    // Delivery::RELAY forwards a topic only to the peers its Send() lists
    {
        DataBus::ResetForTesting();
        auto gwIn = std::make_unique<Node>();
        auto gwOut = std::make_unique<Node>();
        auto sink = std::make_unique<Node>();
        auto other = std::make_unique<Node>();
        DMQ_ASSERT_TRUE(gwIn->Start("PlGwIn", 15373));
        DMQ_ASSERT_TRUE(gwOut->Start("PlGwOut", 15374));
        DMQ_ASSERT_TRUE(sink->Start("PlSink", 15375));
        DMQ_ASSERT_TRUE(other->Start("PlOther", 15376));

        gwIn->Receive<int>("nn/pl/relay", 8004, serializer, Delivery::RELAY);
        DMQ_ASSERT_TRUE(gwOut->AddPeer("Sink", "127.0.0.1", 15375));
        DMQ_ASSERT_TRUE(gwOut->AddPeer("Other", "127.0.0.1", 15376));
        gwOut->Send<int>("nn/pl/relay", 8004, serializer, Reliability::UNRELIABLE, {"Sink"});
        sink->Receive<int>("nn/pl/relay/sink", 8004, serializer);
        other->Receive<int>("nn/pl/relay/other", 8004, serializer);

        std::atomic<int> sinkCount{0}, otherCount{0};
        auto sc = DataBus::Subscribe<int>("nn/pl/relay/sink", [&](int v) { if (v == 66) sinkCount++; });
        auto oc = DataBus::Subscribe<int>("nn/pl/relay/other", [&](int v) { if (v == 66) otherCount++; });

        // A bare Participant as the source, so the frame reaches gwIn
        // without going through the shared DataBus
        NetworkNodeTestTransport srcTransport;
        DMQ_ASSERT_TRUE(srcTransport.Create(NetworkNodeTestTransport::Type::PUB, "127.0.0.1", 15373) == 0);
        Participant source(srcTransport);
        source.AddRemoteTopic("nn/pl/relay", 8004);
        DMQ_ASSERT_TRUE(WaitFor([&] {
            source.Send<int>("nn/pl/relay", 66, serializer);
            return sinkCount.load() > 0;
        }, std::chrono::milliseconds(3000), std::chrono::milliseconds(50)));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        DMQ_ASSERT_TRUE(otherCount.load() == 0);

        srcTransport.Close();
        gwIn->Stop();
        gwOut->Stop();
        sink->Stop();
        other->Stop();
        DataBus::ResetForTesting();
    }
}

// Start() cases, in their own frame: NetworkNodeTestMain()'s blocks don't
// share stack space in a Debug build, and each node is large
void TestStartCases() {
    Serializer<void(int)> serializer;

    // Start() fails, reported, when its receive port is taken; the node can
    // start on another port afterwards. The port is held by a plain socket
    // with no reuse option (the Linux transport sets SO_REUSEPORT, so a
    // second node on the port would share it).
    {
        DataBus::ResetForTesting();
        const PortHolder holder(15348);
        DMQ_ASSERT_TRUE(holder.Bound());
        auto node = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();   // large: not on the stack
        DMQ_ASSERT_TRUE(!node->Start("NodeA_Busy", 15348));
        DMQ_ASSERT_TRUE(node->Start("NodeA_Busy", 15349));
        node->Stop();
        DataBus::ResetForTesting();
    }

    // Peers added before Start(): starting gives them their service routes
    // and the node's send thread, as for a peer added after Start()
    {
        DataBus::ResetForTesting();
        constexpr DelegateRemoteId TRIPLE_ID = 3200;
        // Both tiers: each has its own participant, given the send thread at
        // Start(). Declared before the nodes, which use them until destroyed.
        ThreadRecordingSerializer reliableSer, unreliableSer;
        auto pa = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();   // large: not on the stack
        auto pb = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();
        auto& a = *pa;
        auto& b = *pb;
        DMQ_ASSERT_TRUE(a.AddPeer("PreB", "127.0.0.1", 15349));
        DMQ_ASSERT_TRUE(b.AddPeer("PreA", "127.0.0.1", 15348));
        a.Services().AddService<int, int>(TRIPLE_ID, serializer, serializer);
        b.Services().AddService<int, int>(TRIPLE_ID, serializer, serializer);
        b.Services().Serve<int, int>(TRIPLE_ID, MakeDelegate(+[](const int& v) {
            return RequestResult<int>(v * 3);
        }));
        a.Send<int>("nn/pre", 3201, reliableSer, Reliability::RELIABLE);
        a.Send<int>("nn/pre/u", 3202, unreliableSer, Reliability::UNRELIABLE);
        b.Receive<int>("nn/pre/rx", 3201, serializer);
        b.Receive<int>("nn/pre/u/rx", 3202, serializer);
        std::atomic<int> received{0}, receivedU{0};
        auto conn = DataBus::Subscribe<int>("nn/pre/rx", [&](int v) { received = v; });
        auto connU = DataBus::Subscribe<int>("nn/pre/u/rx", [&](int v) { receivedU = v; });

        DMQ_ASSERT_TRUE(a.Start("PreA", 15348));
        DMQ_ASSERT_TRUE(b.Start("PreB", 15349));

        auto r = a.Services().Request<int, int>(TRIPLE_ID, 7, std::chrono::seconds(2));
        DMQ_ASSERT_TRUE(r && *r.value == 21);   // the service route
        DataBus::Publish<int>("nn/pre", 5);
        DMQ_ASSERT_TRUE(WaitFor([&] {
            DataBus::Publish<int>("nn/pre/u", 6);   // unreliable: again until one arrives
            return received.load() == 5 && receivedU.load() == 6;
        }, std::chrono::seconds(2), std::chrono::milliseconds(50)));
        // Serialized on a's thread, not inline on this one: the send thread
        dmq::IThread* const nodeThread = a.GetThread();
        DMQ_ASSERT_TRUE(nodeThread != nullptr);
        DMQ_ASSERT_TRUE(reliableSer.Writes() > 0 && reliableSer.Thread() == nodeThread);
        DMQ_ASSERT_TRUE(unreliableSer.Writes() > 0 && unreliableSer.Thread() == nodeThread);
        a.Stop();
        b.Stop();
        DataBus::ResetForTesting();
    }
}

// A transport whose SetRecvTimeout() is refused, as lwIP or Zephyr may refuse it
class RefusingTimeoutTransport : public NetworkNodeTestTransport {
public:
    bool SetRecvTimeout(std::chrono::milliseconds) { return false; }
};

// Counts RELIABILITY/STOP_WAIT_TIMEOUT reports (a plain function pointer)
std::atomic<int> g_stopWaitReports{0};
std::atomic<int> g_stopWaitAux{-1};
void CountStopWaitTimeout(const dmq::ErrorEvent& e) {
    if (e.source == dmq::ErrorSource::RELIABILITY &&
        e.code == static_cast<int>(dmq::ReliabilityError::STOP_WAIT_TIMEOUT)) {
        g_stopWaitAux = e.aux;
        g_stopWaitReports++;
    }
}

// Issue #54 cases, in their own frame (each node is large)
void TestIssue54Cases() {
    Serializer<void(int)> serializer;

    // A duplicate name or node ID behind a free slot is refused without
    // touching that slot: it opened and activated it as a nameless peer
    {
        DataBus::ResetForTesting();
        auto node = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();
        DMQ_ASSERT_TRUE(node->AddPeer("P1", "127.0.0.1", 15366));
        DMQ_ASSERT_TRUE(node->AddPeer("P2", "127.0.0.1", 15367, 7));
        DMQ_ASSERT_TRUE(node->RemovePeer("P1"));          // slot 0 free, before P2
        DMQ_ASSERT_TRUE(!node->AddPeer("P2", "127.0.0.1", 15368));
        DMQ_ASSERT_TRUE(!node->AddPeer("P3", "127.0.0.1", 15368, 7));
        DMQ_ASSERT_TRUE(node->GetPeerCount() == 1);
        DMQ_ASSERT_TRUE(node->AddPeer("P1", "127.0.0.1", 15366));
        DMQ_ASSERT_TRUE(node->GetPeerCount() == 2);
        node->Stop();
        DMQ_ASSERT_TRUE(node->GetPeerCount() == 0);
        DataBus::ResetForTesting();
    }

    // Stop() without Start() removes the peers AddPeer() registered with
    // DataBus: they must not outlive the node
    {
        DataBus::ResetForTesting();
        auto node = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();
        node->Send<int>("nn/54/pre", 5401, serializer);
        DMQ_ASSERT_TRUE(node->AddPeer("Pre", "127.0.0.1", 15361));
        DMQ_ASSERT_TRUE(node->GetPeerCount() == 1);
        node->Stop();
        DMQ_ASSERT_TRUE(node->GetPeerCount() == 0);
        DMQ_ASSERT_TRUE(node->AddPeer("Pre", "127.0.0.1", 15361));
        node.reset();                          // ~NetworkNode() removes it too
        DataBus::Publish<int>("nn/54/pre", 1); // no participant left pointing into the node
        DataBus::ResetForTesting();
    }

    // A refused 1 ms receive timeout fails Start(), leaving the port closed
    {
        DataBus::ResetForTesting();
        auto refusing = std::make_unique<NetworkNode<RefusingTimeoutTransport>>();
        DMQ_ASSERT_TRUE(!refusing->Start("NodeA_Tmo", 15362));
        DMQ_ASSERT_TRUE(refusing->GetThread() == nullptr);
        auto node = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();
        DMQ_ASSERT_TRUE(node->Start("NodeB_Tmo", 15362));   // the port was released
        node->Stop();
        DataBus::ResetForTesting();
    }

    // Start(nullptr) names the node "Node"
    {
        DataBus::ResetForTesting();
        auto node = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();
        DMQ_ASSERT_TRUE(node->Start(nullptr, 15363));
        node->Stop();
        DataBus::ResetForTesting();
    }

    // A second Stop() waits for the first one, still running on another
    // thread, up to DMQ_NODE_STOP_WAIT_TIMEOUT: held inside it by a request
    // whose CANCELLED completion runs on the stopping thread and blocks until
    // released
    {
        DataBus::ResetForTesting();
        constexpr DelegateRemoteId SILENT_ID = 5402;
        auto pnode = std::make_unique<NetworkNode<NetworkNodeTestTransport>>();
        auto& node = *pnode;
        DMQ_ASSERT_TRUE(node.Start("NodeA_Stop2", 15364));
        DMQ_ASSERT_TRUE(node.AddPeer("Silent", "127.0.0.1", 15365, 9));   // nothing listens there
        node.Services().AddService<int, int>(SILENT_ID, serializer, serializer);

        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool released = false;
        std::atomic<bool> inCallback{false};
        std::atomic<int> callbackStatus{-1};
        auto onResult = MakeDelegate(std::function<void(RequestResult<int>)>(
            [&](RequestResult<int> res) {
                callbackStatus = static_cast<int>(res.status);
                inCallback = true;
                std::unique_lock<std::mutex> lock(gateMutex);
                gateCv.wait(lock, [&] { return released; });
            }));
        DMQ_ASSERT_TRUE((node.Services().RequestAsync<int, int>(9, SILENT_ID, 1, std::chrono::seconds(30), onResult) != 0));

        std::atomic<bool> firstDone{false}, secondDone{false};
        std::thread first([&] { node.Stop(); firstDone = true; });
        DMQ_ASSERT_TRUE(WaitFor([&] { return inCallback.load(); }, std::chrono::seconds(2)));
        DMQ_ASSERT_TRUE(callbackStatus == static_cast<int>(RequestStatus::CANCELLED));

        const dmq::ErrorHandler previousHandler = dmq::GetErrorHandler();
        g_stopWaitReports = 0;
        dmq::SetErrorHandler(&CountStopWaitTimeout);
        std::thread second([&] { node.Stop(); secondDone = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DMQ_ASSERT_TRUE(!secondDone);          // waiting for the first Stop()
        // Bounded: with the first one held, the second gives up (reported
        // RELIABILITY/STOP_WAIT_TIMEOUT) instead of waiting for ever
        DMQ_ASSERT_TRUE(WaitFor([&] { return secondDone.load(); },
                                dmq::NODE_STOP_WAIT_TIMEOUT + std::chrono::seconds(3)));
        dmq::SetErrorHandler(previousHandler);
        DMQ_ASSERT_TRUE(!firstDone);
        DMQ_ASSERT_TRUE(g_stopWaitReports.load() == 1);
        DMQ_ASSERT_TRUE(g_stopWaitAux.load() == static_cast<int>(dmq::NODE_STOP_WAIT_TIMEOUT.count()));
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            released = true;
        }
        gateCv.notify_all();
        // Bounded: a regression fails here instead of hanging in join()
        DMQ_ASSERT_TRUE(WaitFor([&] { return firstDone.load() && secondDone.load(); }, std::chrono::seconds(3)));
        first.join();
        second.join();
        DMQ_ASSERT_TRUE(node.GetPeerCount() == 0);
        pnode.reset();
        DataBus::ResetForTesting();
    }
}

} // namespace

int NetworkNodeTestMain() {
#if 1
    std::cout << "Starting NetworkNodeTest..." << std::endl;

    // RAII Winsock init/cleanup for the real UDP sockets this test opens.
    // test/main.cpp never constructs one itself (its own examples all use
    // in-process loopback transports), so this test must -- see
    // NetworkConnect.h: "Instantiate this ONCE at the top of main()." A
    // function-local static satisfies that: constructed on this function's
    // first call (across all 3 iterations of main()'s test loop) and torn
    // down once at process exit.
    static dmq::util::NetworkContext networkContext;

    Serializer<void(int)> serializer;

    // ------------------------------------------------------------------
    // 1. End-to-end round trip over a real UDP socket pair on localhost,
    //    UNRELIABLE. Also exercises order-independence: Send() is
    //    registered on NodeA BEFORE Start()/AddPeer(), Receive() is
    //    registered on NodeB AFTER Start() -- both orders the module
    //    README documents as valid.
    //
    // Single-process-test caveat (documented per CLAUDE.md's synchronous-
    // dispatch convention): DataBus is a process-wide singleton, so NodeA
    // and NodeB share ONE DataBus registry even though they represent two
    // separate machines. DataBus::Publish() dispatches to local subscribers
    // SYNCHRONOUSLY before it ever touches the network, so a subscriber to
    // "nn/basic" fires ONCE immediately regardless of the network, and
    // fires a SECOND time later once NodeB's receive thread actually
    // decodes the real UDP packet and calls PublishLocal(). Both firings
    // are expected and asserted below. This doubling is a single-process
    // test artifact only -- a real deployment runs NodeA/NodeB as separate
    // processes with separate DataBus instances, so the sender-side local
    // fan-out never reaches the receiver's subscribers directly.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        NetworkNode<NetworkNodeTestTransport> nodeA;
        NetworkNode<NetworkNodeTestTransport> nodeB;

        // Send() registered before Start()/AddPeer() on the sender.
        nodeA.Send<int>("nn/basic", 1001, serializer, Reliability::UNRELIABLE);

        // NodeA's thread pinned to core 0 (every machine has one); the round
        // trip below shows the pinned thread still receives and sends.
        DMQ_ASSERT_TRUE(nodeA.GetCoreAffinity() == 0);
        nodeA.SetCoreAffinity(1u << 0);
        DMQ_ASSERT_TRUE(nodeA.GetCoreAffinity() == 1u);

        DMQ_ASSERT_TRUE(nodeA.Start("NodeA_Basic", 15310));
        DMQ_ASSERT_TRUE(nodeB.Start("NodeB_Basic", 15311));

        nodeA.AddPeer("NodeB", "127.0.0.1", 15311);

        // Receive() registered after Start() on the receiver.
        nodeB.Receive<int>("nn/basic", 1001, serializer);

        std::atomic<int> deliveryCount{0};
        std::atomic<int> lastValue{0};
        auto conn = DataBus::Subscribe<int>("nn/basic", [&](int v) {
            deliveryCount++;
            lastValue = v;
        });

        DataBus::Publish<int>("nn/basic", 777);

        // Synchronous local dispatch happens inside Publish() itself.
        DMQ_ASSERT_TRUE(deliveryCount.load() == 1);
        DMQ_ASSERT_TRUE(lastValue.load() == 777);

        // Real network delivery arrives later via NodeB's receive thread.
        bool delivered = WaitFor([&] { return deliveryCount.load() >= 2; }, std::chrono::milliseconds(2000));
        DMQ_ASSERT_TRUE(delivered);
        DMQ_ASSERT_TRUE(lastValue.load() == 777);
    }

    // ------------------------------------------------------------------
    // 2. RELIABLE happy path: message is ACKed over the real link, so
    //    OnPeerSendStatus reports SUCCESS and OnDeliveryFailed never fires.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        NetworkNode<NetworkNodeTestTransport> nodeA;
        NetworkNode<NetworkNodeTestTransport> nodeB;

        DMQ_ASSERT_TRUE(nodeA.Start("NodeA_Reliable", 15312));
        DMQ_ASSERT_TRUE(nodeB.Start("NodeB_Reliable", 15313));

        nodeB.Receive<int>("nn/reliable", 2001, serializer);
        nodeA.AddPeer("NodeB", "127.0.0.1", 15313);
        nodeA.Send<int>("nn/reliable", 2001, serializer, Reliability::RELIABLE);

        std::atomic<int> failedCount{0};
        std::atomic<int> successCount{0};
        auto failConn = nodeA.OnDeliveryFailed.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, dmq::DelegateRemoteId, uint16_t) { failedCount++; }));
        auto statusConn = nodeA.OnPeerSendStatus.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, dmq::DelegateRemoteId, uint16_t, dmq::util::TransportMonitor::Status status) {
                if (status == dmq::util::TransportMonitor::Status::SUCCESS) successCount++;
            }));

        std::atomic<int> deliveryCount{0};
        auto conn = DataBus::Subscribe<int>("nn/reliable", [&](int) { deliveryCount++; });

        DataBus::Publish<int>("nn/reliable", 42);

        // Synchronous local dispatch.
        DMQ_ASSERT_TRUE(deliveryCount.load() == 1);

        // ACK arrives over the real loopback link well within the 2s
        // default TransportMonitor timeout.
        bool acked = WaitFor([&] { return successCount.load() >= 1; }, std::chrono::milliseconds(2000));
        DMQ_ASSERT_TRUE(acked);
        DMQ_ASSERT_TRUE(failedCount.load() == 0);

        bool delivered = WaitFor([&] { return deliveryCount.load() >= 2; }, std::chrono::milliseconds(2000));
        DMQ_ASSERT_TRUE(delivered);
    }

    // ------------------------------------------------------------------
    // 3. RELIABLE failure path: the peer at the target port never listens,
    //    so no ACK ever arrives. Deterministically exercises the full
    //    retry budget (default DMQ_RETRY_MONITOR_MAX_RETRIES=3) and the
    //    final OnDeliveryFailed signal, plus at least one TIMEOUT
    //    OnPeerSendStatus along the way. Also drives OnPeerCapExceeded via
    //    a burst of sends that all pile up unacknowledged against the same
    //    dead peer. (OnPeerPendingExceeded is intentionally not exercised
    //    here -- reliably forcing Process() to fall behind within a single
    //    batch pass needs much tighter control over Process()'s internal
    //    batch size than NetworkNode's public API exposes.)
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        NetworkNode<NetworkNodeTestTransport> nodeA;
        DMQ_ASSERT_TRUE(nodeA.Start("NodeA_Dead", 15314));

        // No one listens on 15399 -- UDP Send() still succeeds at the
        // socket level (no synchronous failure), but no ACK will ever
        // arrive, so the full retry budget must be exhausted.
        nodeA.AddPeer("Ghost", "127.0.0.1", 15399);
        nodeA.Send<int>("nn/dead", 3001, serializer, Reliability::RELIABLE);

        std::atomic<int> failedCount{0};
        std::atomic<int> timeoutCount{0};
        std::atomic<int> capExceededCount{0};
        std::atomic<dmq::DelegateRemoteId> failedId{0};

        auto failConn = nodeA.OnDeliveryFailed.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, dmq::DelegateRemoteId id, uint16_t) {
                failedCount++;
                failedId = id;
            }));
        auto statusConn = nodeA.OnPeerSendStatus.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, dmq::DelegateRemoteId, uint16_t, dmq::util::TransportMonitor::Status status) {
                if (status == dmq::util::TransportMonitor::Status::TIMEOUT) timeoutCount++;
            }));
        auto capConn = nodeA.OnPeerCapExceeded.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, size_t) { capExceededCount++; }));

        DataBus::Publish<int>("nn/dead", 1);

        // Total time to exhaust the default retry budget is roughly
        // (DMQ_RETRY_MONITOR_MAX_RETRIES + 1) * DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC
        // seconds -- 4 * 2s = 8s with the shipped defaults. Poll generously.
        bool failed = WaitFor([&] { return failedCount.load() >= 1; },
                               std::chrono::milliseconds(15000), std::chrono::milliseconds(50));
        DMQ_ASSERT_TRUE(failed);
        DMQ_ASSERT_TRUE(failedId.load() == 3001);
        DMQ_ASSERT_TRUE(timeoutCount.load() >= 1);

        // Flood past MAX_TRANSPORT_MONITOR_PENDING (default 100) with more
        // RELIABLE sends to the same dead peer, all still pending -- forces
        // TransportMonitor::OnCapExceeded (relayed as OnPeerCapExceeded).
        // Paced in batches rather than one tight loop: AddPeer() routes each
        // Publish() through SetSendThread(&*m_thread) (NetworkNode.h), so
        // this burst also queues onto NodeA's own worker thread, which has
        // an unrelated, smaller, unconditional-FAULT queue cap (100) of its
        // own -- firing all 120 without pause can trip that cap first.
        for (int batch = 0; batch < 6; ++batch) {
            for (int i = 0; i < 20; ++i) {
                DataBus::Publish<int>("nn/dead", batch * 20 + i);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        bool capHit = WaitFor([&] { return capExceededCount.load() >= 1; }, std::chrono::milliseconds(2000));
        DMQ_ASSERT_TRUE(capHit);
    }

    // ------------------------------------------------------------------
    // 4. Receive() Delivery::LOCAL vs. Delivery::RELAY on a gateway with two
    //    links: an inbound NetworkNode (gwIn) and an outbound NetworkNode
    //    (gwOut) that Send()s the topic on to a sink node.
    //
    //    The source is a bare Participant that calls Participant::Send()
    //    directly, so the frame reaches gwIn without going through the
    //    (process-wide, shared) DataBus. The sink receives the frame under a
    //    different topic name ("nn/relay/sink", same remote ID), so its
    //    deliveries are counted separately from the gateway's own.
    //
    //    LOCAL: the gateway's subscriber fires, nothing goes out gwOut.
    //    RELAY: the gateway's subscriber fires and the sink receives it too.
    // ------------------------------------------------------------------
    for (Delivery delivery : { Delivery::LOCAL, Delivery::RELAY }) {
        DataBus::ResetForTesting();
        const bool relay = (delivery == Delivery::RELAY);
        const uint16_t base = relay ? 15320 : 15316;

        NetworkNode<NetworkNodeTestTransport> gwIn;
        NetworkNode<NetworkNodeTestTransport> gwOut;
        NetworkNode<NetworkNodeTestTransport> sink;

        DMQ_ASSERT_TRUE(gwIn.Start("GwIn", base));
        DMQ_ASSERT_TRUE(gwOut.Start("GwOut", base + 1));
        DMQ_ASSERT_TRUE(sink.Start("Sink", base + 2));

        gwIn.Receive<int>("nn/relay", 4001, serializer, delivery);
        gwOut.AddPeer("Sink", "127.0.0.1", base + 2);
        gwOut.Send<int>("nn/relay", 4001, serializer);
        sink.Receive<int>("nn/relay/sink", 4001, serializer);

        std::atomic<int> gatewayCount{0};
        std::atomic<int> sinkCount{0};
        auto gwConn   = DataBus::Subscribe<int>("nn/relay", [&](int v) { if (v == 55) gatewayCount++; });
        auto sinkConn = DataBus::Subscribe<int>("nn/relay/sink", [&](int v) { if (v == 55) sinkCount++; });

        NetworkNodeTestTransport srcTransport;
        DMQ_ASSERT_TRUE(srcTransport.Create(NetworkNodeTestTransport::Type::PUB, "127.0.0.1", base) == 0);
        Participant source(srcTransport);
        source.AddRemoteTopic("nn/relay", 4001);
        source.Send<int>("nn/relay", 55, serializer);

        bool arrived = WaitFor([&] { return gatewayCount.load() >= 1; }, std::chrono::milliseconds(2000));
        DMQ_ASSERT_TRUE(arrived);

        if (relay) {
            bool forwarded = WaitFor([&] { return sinkCount.load() >= 1; }, std::chrono::milliseconds(2000));
            DMQ_ASSERT_TRUE(forwarded);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            DMQ_ASSERT_TRUE(sinkCount.load() == 0);
        }
        DMQ_ASSERT_TRUE(gatewayCount.load() == 1);

        srcTransport.Close();
    }

    // ------------------------------------------------------------------
    // 5. ITransport::Receive() contract on the UDP transport: nothing arriving
    //    within the receive timeout is RECEIVE_NO_DATA (not an error), and a
    //    valid datagram is delivered with its payload.
    // ------------------------------------------------------------------
    {
        using T = NetworkNodeTestTransport;
        T sub;
        DMQ_ASSERT_TRUE(sub.Create(T::Type::SUB, "127.0.0.1", 15320) == 0);
        sub.SetRecvTimeout(std::chrono::milliseconds(50));

        dmq::ByteReader is;
        transport::DmqHeader header;
        DMQ_ASSERT_TRUE(sub.Receive(is, header) == transport::ITransport::RECEIVE_NO_DATA);

        T pub;
        DMQ_ASSERT_TRUE(pub.Create(T::Type::PUB, "127.0.0.1", 15320) == 0);
        dmq::ByteWriter os;
        os.write("hello", 5);
        DMQ_ASSERT_TRUE(pub.Send(os, transport::DmqHeader(77, 1)) == 0);

        int result = transport::ITransport::RECEIVE_NO_DATA;
        for (int i = 0; i < 20 && result == transport::ITransport::RECEIVE_NO_DATA; ++i)
            result = sub.Receive(is, header);
        DMQ_ASSERT_TRUE(result == 0);
        DMQ_ASSERT_TRUE(header.GetId() == 77);
        DMQ_ASSERT_TRUE(header.GetLength() == 5);
        DMQ_ASSERT_TRUE(std::string(is.data(), is.size()) == "hello");

        pub.Close();
        sub.Close();
    }

    // ------------------------------------------------------------------
    // Request/reply over real UDP (Services()): a blocking request and an
    // async one from GUI to Controller, replies routed back by node ID; and
    // Stop() releasing a request in flight.
    // ------------------------------------------------------------------
    {
        constexpr DelegateRemoteId DOUBLE_ID = 3100;
        NetworkNode<NetworkNodeTestTransport> gui, controller;
        DMQ_ASSERT_TRUE(gui.Start("SvcGui", 15330));
        DMQ_ASSERT_TRUE(controller.Start("SvcCtrl", 15331));
        // One process: both sides send the same (unset) node ID, so each
        // knows the other as node 0, its only peer
        gui.AddPeer("SvcCtrl", "127.0.0.1", 15331);
        controller.AddPeer("SvcGui", "127.0.0.1", 15330);

        gui.Services().AddService<int, int>(DOUBLE_ID, serializer, serializer);
        controller.Services().AddService<int, int>(DOUBLE_ID, serializer, serializer);
        controller.Services().Serve<int, int>(DOUBLE_ID, MakeDelegate(+[](const int& v) {
            return RequestResult<int>(v * 2);
        }));

        auto r = gui.Services().Request<int, int>(DOUBLE_ID, 21, std::chrono::seconds(2));
        DMQ_ASSERT_TRUE(r && *r.value == 42);

        std::atomic<int> asyncValue{0};
        auto onResult = MakeDelegate(std::function<void(RequestResult<int>)>(
            [&](RequestResult<int> res) { asyncValue = res ? *res.value : -1; }));
        DMQ_ASSERT_TRUE((gui.Services().RequestAsync<int, int>(DOUBLE_ID, 5, std::chrono::seconds(2), onResult) != 0));
        DMQ_ASSERT_TRUE((WaitFor([&] { return asyncValue.load() != 0; }, std::chrono::seconds(3))));
        DMQ_ASSERT_TRUE(asyncValue == 10);

        // Stop() cancels a request still waiting for its reply
        controller.Stop();
        std::atomic<int> status{-1};
        std::thread caller([&] {
            status = static_cast<int>(gui.Services().Request<int, int>(DOUBLE_ID, 1, std::chrono::seconds(10)).status);
        });
        DMQ_ASSERT_TRUE((WaitFor([&] { return gui.Services().GetPendingCount() > 0; }, std::chrono::seconds(2))));
        gui.Stop();
        caller.join();
        DMQ_ASSERT_TRUE(status == static_cast<int>(RequestStatus::CANCELLED));
    }

    // ------------------------------------------------------------------
    // 7. Error reporting on NetworkNode:
    //    - AddPeer() returns false on invalid IP address, true on valid peer.
    //    - Inbound unknown remote ID surfaces via DataBus::SubscribeError
    //      as ERR_NO_DISPATCHER.
    //    - Duplicate incoming message (same remoteId + seqNum) fires
    //      NetworkNode::OnDuplicateDropped.
    //    - Clean Stop() does NOT emit a spurious ERR_TRANSPORT_RECEIVE.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();
        DataBus::EnableContinuousErrors(true);

        NetworkNode<NetworkNodeTestTransport> node;
        DMQ_ASSERT_TRUE(node.Start("Node_Err", 15335));

        // Invalid IP address -> AddPeer returns false
        DMQ_ASSERT_TRUE(!node.AddPeer("BadPeer", "not-an-ip-address", 15336));
        DMQ_ASSERT_TRUE(node.AddPeer("GoodPeer", "127.0.0.1", 15336));

        node.Receive<int>("nn/dup", 5001, serializer);

        std::atomic<int> noDispatcherCount{0};
        std::atomic<int> transportRecvErrCount{0};
        auto errConn = DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError err) {
            if (err == dmq::DelegateError::ERR_NO_DISPATCHER)
                noDispatcherCount++;
            else if (err == dmq::DelegateError::ERR_TRANSPORT_RECEIVE)
                transportRecvErrCount++;
        });

        std::atomic<int> dupCount{0};
        std::atomic<dmq::DelegateRemoteId> dupId{0};
        auto dupConn = node.OnDuplicateDropped.Connect(dmq::MakeDelegate(
            [&](dmq::DelegateRemoteId id, uint16_t, uint8_t) {
                dupId = id;
                dupCount++;
            }));

        std::atomic<int> deliveredCount{0};
        auto subConn = DataBus::Subscribe<int>("nn/dup", [&](int) { deliveredCount++; });

        NetworkNodeTestTransport rawPub;
        DMQ_ASSERT_TRUE(rawPub.Create(NetworkNodeTestTransport::Type::PUB, "127.0.0.1", 15335) == 0);

        // Send frame with unregistered remoteId (5999) -> ERR_NO_DISPATCHER
        dmq::ByteWriter payload;
        serializer.Write(payload, 99);
        DMQ_ASSERT_TRUE(rawPub.Send(payload, transport::DmqHeader(5999, 1)) == 0);
        DMQ_ASSERT_TRUE(WaitFor([&] { return noDispatcherCount.load() >= 1; }, std::chrono::milliseconds(2000)));

        // Send same (remoteId=5001, seq=7) twice -> 1 delivery, 1 OnDuplicateDropped
        DMQ_ASSERT_TRUE(rawPub.Send(payload, transport::DmqHeader(5001, 7)) == 0);
        DMQ_ASSERT_TRUE(WaitFor([&] { return deliveredCount.load() >= 1; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(rawPub.Send(payload, transport::DmqHeader(5001, 7)) == 0);
        DMQ_ASSERT_TRUE(WaitFor([&] { return dupCount.load() >= 1; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(dupId.load() == 5001);
        DMQ_ASSERT_TRUE(deliveredCount.load() == 1);

        rawPub.Close();

        // Clean Stop() must not produce a spurious ERR_TRANSPORT_RECEIVE
        node.Stop();
        DMQ_ASSERT_TRUE(transportRecvErrCount.load() == 0);
        DataBus::EnableContinuousErrors(false);
    }

    // ------------------------------------------------------------------
    // 8. NetworkNode::RemovePeer() + fixed-slot reuse + ServiceLink::RemoveRoute():
    //    With MaxPeers=2, add Peer1 and Peer2, remove Peer1, verify traffic
    //    and ServiceLink requests stop going to Peer1 (NO_ROUTE), then add
    //    Peer3 into the freed slot and verify delivery + RPC resume to Peer3.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();
        constexpr DelegateRemoteId PING_ID = 6100;

        NetworkNode<NetworkNodeTestTransport, 2> hub;
        NetworkNode<NetworkNodeTestTransport> peer1;
        NetworkNode<NetworkNodeTestTransport> peer2;
        NetworkNode<NetworkNodeTestTransport> peer3;

        DMQ_ASSERT_TRUE(hub.Start("Hub", 15340));
        DMQ_ASSERT_TRUE(peer1.Start("Peer1", 15341));
        DMQ_ASSERT_TRUE(peer2.Start("Peer2", 15342));
        DMQ_ASSERT_TRUE(peer3.Start("Peer3", 15343));

        hub.Send<int>("nn/dyn", 6001, serializer, Reliability::UNRELIABLE);
        peer1.Receive<int>("nn/dyn/p1", 6001, serializer);
        peer2.Receive<int>("nn/dyn/p2", 6001, serializer);
        peer3.Receive<int>("nn/dyn/p3", 6001, serializer);

        hub.Services().AddService<int, int>(PING_ID, serializer, serializer);
        peer1.Services().AddService<int, int>(PING_ID, serializer, serializer);
        peer3.Services().AddService<int, int>(PING_ID, serializer, serializer);
        peer1.AddPeer("Hub", "127.0.0.1", 15340, 0);
        peer3.AddPeer("Hub", "127.0.0.1", 15340, 0);
        peer1.Services().Serve<int, int>(PING_ID, MakeDelegate(+[](const int& v) {
            return RequestResult<int>(v + 10);
        }));
        peer3.Services().Serve<int, int>(PING_ID, MakeDelegate(+[](const int& v) {
            return RequestResult<int>(v + 30);
        }));

        std::atomic<int> p1Count{0}, p2Count{0}, p3Count{0};
        auto c1 = DataBus::Subscribe<int>("nn/dyn/p1", [&](int) { p1Count++; });
        auto c2 = DataBus::Subscribe<int>("nn/dyn/p2", [&](int) { p2Count++; });
        auto c3 = DataBus::Subscribe<int>("nn/dyn/p3", [&](int) { p3Count++; });

        DMQ_ASSERT_TRUE(hub.GetPeerCount() == 0);
        DMQ_ASSERT_TRUE(!hub.RemovePeer(nullptr));
        DMQ_ASSERT_TRUE(!hub.RemovePeer("NonExistent"));
        DMQ_ASSERT_TRUE(!hub.AddPeer("", "127.0.0.1", 15341, 1));

        DMQ_ASSERT_TRUE(hub.AddPeer("Peer1", "127.0.0.1", 15341, 1));
        // Duplicate active peer name must be rejected rather than silently shadowing.
        DMQ_ASSERT_TRUE(!hub.AddPeer("Peer1", "127.0.0.1", 15349, 9));
        DMQ_ASSERT_TRUE(hub.AddPeer("Peer2", "127.0.0.1", 15342, 2));
        DMQ_ASSERT_TRUE(hub.GetPeerCount() == 2);

        DataBus::Publish<int>("nn/dyn", 1);
        DMQ_ASSERT_TRUE(WaitFor([&] { return p1Count.load() >= 1 && p2Count.load() >= 1; },
                                std::chrono::milliseconds(2000)));

        auto r1 = hub.Services().Request<int, int>(1, PING_ID, 5, std::chrono::seconds(2));
        DMQ_ASSERT_TRUE(r1 && *r1.value == 15);

        // Remove Peer1: frees slot, participants, and ServiceLink route.
        DMQ_ASSERT_TRUE(hub.RemovePeer("Peer1"));
        DMQ_ASSERT_TRUE(!hub.RemovePeer("Peer1")); // second remove returns false
        DMQ_ASSERT_TRUE(hub.GetPeerCount() == 1);

        // ServiceLink request to removed node 1 must fail with NO_ROUTE.
        auto rGone = hub.Services().Request<int, int>(1, PING_ID, 5, std::chrono::seconds(1));
        DMQ_ASSERT_TRUE(rGone.status == RequestStatus::NO_ROUTE);

        // Reuse the freed slot (MaxPeers == 2) for Peer3.
        DMQ_ASSERT_TRUE(hub.AddPeer("Peer3", "127.0.0.1", 15343, 3));
        DMQ_ASSERT_TRUE(hub.GetPeerCount() == 2);

        const int p1Before = p1Count.load();
        const int p2Before = p2Count.load();
        DataBus::Publish<int>("nn/dyn", 2);
        DMQ_ASSERT_TRUE(WaitFor([&] { return p2Count.load() > p2Before && p3Count.load() >= 1; },
                                std::chrono::milliseconds(2000)));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DMQ_ASSERT_TRUE(p1Count.load() == p1Before); // Peer1 received nothing after removal

        // An in-flight async ServiceLink request to Peer2 must complete immediately
        // with NO_ROUTE when Peer2 is removed (without waiting out its 30s timeout),
        // while Peer3's route remains unaffected.
        std::atomic<bool> p2AsyncDone{false};
        std::atomic<int> p2AsyncStatus{static_cast<int>(RequestStatus::OK)};
        RequestId p2ReqId = hub.Services().RequestAsync<int, int>(
            2, PING_ID, 7, std::chrono::seconds(30),
            MakeDelegate([&](RequestResult<int> res) {
                p2AsyncStatus.store(static_cast<int>(res.status));
                p2AsyncDone.store(true);
            }));
        DMQ_ASSERT_TRUE(p2ReqId != 0);

        DMQ_ASSERT_TRUE(hub.RemovePeer("Peer2"));
        DMQ_ASSERT_TRUE(p2AsyncDone.load());
        DMQ_ASSERT_TRUE(p2AsyncStatus.load() == static_cast<int>(RequestStatus::NO_ROUTE));

        auto r3 = hub.Services().Request<int, int>(3, PING_ID, 5, std::chrono::seconds(2));
        DMQ_ASSERT_TRUE(r3 && *r3.value == 35);

        // RemovePeer() invoked from hub's own thread defers socket close and slot
        // release behind queued sends without self-deadlock.
        std::atomic<bool> selfRemoved{false};
        MakeDelegate([&] {
            selfRemoved.store(hub.RemovePeer("Peer3"));
        }, *hub.GetThread(), WAIT_INFINITE).AsyncInvoke();
        DMQ_ASSERT_TRUE(selfRemoved.load());
        DMQ_ASSERT_TRUE(hub.GetPeerCount() == 0);
        // Drain one more tick on hub's thread so FinishDeferredPeerRemoval runs.
        (void)MakeDelegate(+[] {}, *hub.GetThread(), WAIT_INFINITE).AsyncInvoke();

        // Discarding pending RELIABLE entries on RemovePeer() reports via dmq::ReportError().
        hub.Send<int>("nn/dyn/rel", 6002, serializer, Reliability::RELIABLE);
        DMQ_ASSERT_TRUE(hub.AddPeer("Ghost", "127.0.0.1", 15349, 9));
        DataBus::Publish<int>("nn/dyn/rel", 42);
        // Drain hub's thread so the RELIABLE send is actually queued in RetryMonitor.
        (void)MakeDelegate(+[] {}, *hub.GetThread(), WAIT_INFINITE).AsyncInvoke();

        static std::atomic<int> s_discardReports{0};
        static std::atomic<int> s_discardAux{0};
        s_discardReports.store(0);
        s_discardAux.store(0);
        auto prevErrHandler = dmq::GetErrorHandler();
        dmq::SetErrorHandler([](const dmq::ErrorEvent& ev) {
            if (ev.source == dmq::ErrorSource::RELIABILITY &&
                ev.code == static_cast<int>(dmq::ReliabilityError::DISCARDED) &&
                ev.name != nullptr && std::strcmp(ev.name, "Ghost") == 0) {
                s_discardAux.store(ev.aux);
                s_discardReports.fetch_add(1);
            }
        });
        DMQ_ASSERT_TRUE(hub.RemovePeer("Ghost"));
        dmq::SetErrorHandler(prevErrHandler);
        DMQ_ASSERT_TRUE(s_discardReports.load() >= 1);
        DMQ_ASSERT_TRUE(s_discardAux.load() >= 1);
        DMQ_ASSERT_TRUE(hub.GetPeerCount() == 0);
    }

    // ------------------------------------------------------------------
    // Peer supervision (SetHeartbeat / OnPeerStateChanged): both peers come
    // up; a peer that goes silent (Stop(), like a pulled cable) is reported
    // down after the timeout and up again when it returns. Heartbeats never
    // reach the DataBus.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();
        NetworkNode<NetworkNodeTestTransport> nodeA;
        NetworkNode<NetworkNodeTestTransport> nodeB;
        nodeA.SetHeartbeat(std::chrono::milliseconds(50), std::chrono::milliseconds(300));
        nodeB.SetHeartbeat(std::chrono::milliseconds(50), std::chrono::milliseconds(300));

        std::atomic<int> aUps{ 0 }, aDowns{ 0 };
        auto stateConn = nodeA.OnPeerStateChanged.Connect(dmq::MakeDelegate(
            std::function<void(const dmq::xstring&, bool)>([&](const dmq::xstring& peer, bool up) {
                if (peer == "NodeB") { if (up) aUps.store(aUps.load() + 1); else aDowns.store(aDowns.load() + 1); }
            })));
        std::atomic<int> busErrors{ 0 };
        auto errConn = DataBus::SubscribeError(std::function<void(const dmq::xstring&, dmq::DelegateError)>(
            [&](const dmq::xstring&, dmq::DelegateError) { busErrors.store(busErrors.load() + 1); }));

        DMQ_ASSERT_TRUE(!nodeA.IsPeerUp("NodeB"));
        DMQ_ASSERT_TRUE(nodeA.Start("NodeA_Hb", 15330));
        DMQ_ASSERT_TRUE(nodeB.Start("NodeB_Hb", 15331));
        DMQ_ASSERT_TRUE(nodeA.AddPeer("NodeB", "127.0.0.1", 15331));
        DMQ_ASSERT_TRUE(nodeB.AddPeer("NodeA", "127.0.0.1", 15330));

        DMQ_ASSERT_TRUE(WaitFor([&] { return nodeA.IsPeerUp("NodeB") && nodeB.IsPeerUp("NodeA"); },
                                std::chrono::milliseconds(3000)));
        DMQ_ASSERT_TRUE(WaitFor([&] { return aUps.load() == 1; }, std::chrono::milliseconds(1000)));   // emitted just after the state changes

        // B goes silent: A reports it down after about the 300 ms timeout
        const auto t0 = std::chrono::steady_clock::now();
        nodeB.Stop();
        DMQ_ASSERT_TRUE(WaitFor([&] { return !nodeA.IsPeerUp("NodeB"); }, std::chrono::milliseconds(3000)));
        DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(200));
        DMQ_ASSERT_TRUE(WaitFor([&] { return aDowns.load() == 1; }, std::chrono::milliseconds(1000)));

        // B returns
        DMQ_ASSERT_TRUE(nodeB.Start("NodeB_Hb", 15331));
        DMQ_ASSERT_TRUE(nodeB.AddPeer("NodeA", "127.0.0.1", 15330));
        DMQ_ASSERT_TRUE(WaitFor([&] { return nodeA.IsPeerUp("NodeB"); }, std::chrono::milliseconds(3000)));
        DMQ_ASSERT_TRUE(WaitFor([&] { return aUps.load() == 2; }, std::chrono::milliseconds(1000)));

        DMQ_ASSERT_TRUE(busErrors.load() == 0);   // heartbeats consumed by the nodes

        // Heartbeats off (issue #54): no peer is up any more, and A reports
        // B down on its next tick
        nodeA.SetHeartbeat(dmq::Duration::zero());
        DMQ_ASSERT_TRUE(!nodeA.IsPeerUp("NodeB"));
        DMQ_ASSERT_TRUE(WaitFor([&] { return aDowns.load() == 2; }, std::chrono::milliseconds(1000)));

        nodeA.Stop();
        DMQ_ASSERT_TRUE(aDowns.load() == 2);      // already down: Stop() reports it once only
        nodeB.Stop();

        // Issue #58: a long interval's default timeout (3 x interval) wrapped
        // 32 bits: 1431655766 ms (about 16.6 days) gave a 2 ms timeout, and the
        // peer was down at once. Now both are capped (about 12.4 days): it
        // stays up. AddPeer() after Start() still greets the peer at once.
        const auto longHb = std::chrono::milliseconds(1431655766LL);
        nodeA.SetHeartbeat(longHb);
        nodeB.SetHeartbeat(longHb);
        DMQ_ASSERT_TRUE(nodeA.Start("NodeA_Hb", 15330));
        DMQ_ASSERT_TRUE(nodeB.Start("NodeB_Hb", 15331));
        DMQ_ASSERT_TRUE(nodeA.AddPeer("NodeB", "127.0.0.1", 15331));
        DMQ_ASSERT_TRUE(nodeB.AddPeer("NodeA", "127.0.0.1", 15330));
        DMQ_ASSERT_TRUE(WaitFor([&] { return nodeA.IsPeerUp("NodeB"); }, std::chrono::milliseconds(3000)));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        DMQ_ASSERT_TRUE(nodeA.IsPeerUp("NodeB"));
        nodeA.Stop();
        nodeB.Stop();
        DataBus::ResetForTesting();
    }

    // AddPeer(): a second peer with the same non-zero node ID is rejected
    // (replies are routed by node ID); node ID 0 (unknown) may repeat
    {
        DataBus::ResetForTesting();
        NetworkNode<NetworkNodeTestTransport> node;
        DMQ_ASSERT_TRUE(node.Start("NodeA_Ids", 15340));
        DMQ_ASSERT_TRUE(node.AddPeer("P1", "127.0.0.1", 15341, 7));
        DMQ_ASSERT_TRUE(!node.AddPeer("P2", "127.0.0.1", 15342, 7));
        DMQ_ASSERT_TRUE(node.GetPeerCount() == 1);
        DMQ_ASSERT_TRUE(node.AddPeer("P3", "127.0.0.1", 15343, 8));
        DMQ_ASSERT_TRUE(node.AddPeer("P4", "127.0.0.1", 15344));
        DMQ_ASSERT_TRUE(node.AddPeer("P5", "127.0.0.1", 15345));
        DMQ_ASSERT_TRUE(node.GetPeerCount() == 4);
        // Free again once the first peer is removed
        DMQ_ASSERT_TRUE(node.RemovePeer("P1"));
        DMQ_ASSERT_TRUE(node.AddPeer("P2", "127.0.0.1", 15342, 7));
        node.Stop();
        DataBus::ResetForTesting();
    }

    // Stop() waits for a RemovePeer() still running on another thread: the
    // removal uses the peer's slot and this node until it returns. Held inside
    // the removal by a request to that peer, whose NO_ROUTE completion runs on
    // the removing thread and blocks until released.
    {
        DataBus::ResetForTesting();
        constexpr DelegateRemoteId SILENT_ID = 7101;
        NetworkNode<NetworkNodeTestTransport> node;
        DMQ_ASSERT_TRUE(node.Start("NodeA_Rm", 15346));
        DMQ_ASSERT_TRUE(node.AddPeer("Silent", "127.0.0.1", 15347, 9));   // nothing listens there
        node.Services().AddService<int, int>(SILENT_ID, serializer, serializer);

        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool released = false;
        std::atomic<bool> inCallback{false};
        std::atomic<int> callbackStatus{-1};
        auto onResult = MakeDelegate(std::function<void(RequestResult<int>)>(
            [&](RequestResult<int> res) {
                callbackStatus = static_cast<int>(res.status);
                inCallback = true;
                std::unique_lock<std::mutex> lock(gateMutex);
                gateCv.wait(lock, [&] { return released; });
            }));
        DMQ_ASSERT_TRUE((node.Services().RequestAsync<int, int>(9, SILENT_ID, 1, std::chrono::seconds(30), onResult) != 0));

        std::atomic<bool> removed{false}, removeDone{false}, stopDone{false};
        std::thread remover([&] { removed = node.RemovePeer("Silent"); removeDone = true; });
        DMQ_ASSERT_TRUE(WaitFor([&] { return inCallback.load(); }, std::chrono::seconds(2)));
        DMQ_ASSERT_TRUE(callbackStatus == static_cast<int>(RequestStatus::NO_ROUTE));

        std::thread stopper([&] { node.Stop(); stopDone = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DMQ_ASSERT_TRUE(!stopDone);                 // still waiting for the removal
        DMQ_ASSERT_TRUE(!removeDone);
        // Start() while that Stop() runs is refused (and logged). Polled:
        // before Stop() marks the node stopping, Start() is a no-op returning true
        DMQ_ASSERT_TRUE(WaitFor([&] { return !node.Start("NodeA_Rm2", 15348); }, std::chrono::seconds(2)));
        DMQ_ASSERT_TRUE(!stopDone && !removeDone);
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            released = true;
        }
        gateCv.notify_all();
        // Bounded: a regression fails here instead of hanging in join()
        DMQ_ASSERT_TRUE(WaitFor([&] { return removeDone.load() && stopDone.load(); }, std::chrono::seconds(3)));
        remover.join();
        stopper.join();
        DMQ_ASSERT_TRUE(removed);
        DMQ_ASSERT_TRUE(node.GetPeerCount() == 0);
        DataBus::ResetForTesting();
    }

    TestStartCases();
    TestIssue54Cases();
    TestPeerListCases();

    std::cout << "NetworkNodeTest PASSED!" << std::endl;
#endif
    return 0;
}

#else

int NetworkNodeTestMain() {
    return 0;
}

#endif
