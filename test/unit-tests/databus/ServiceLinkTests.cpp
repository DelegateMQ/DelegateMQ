// ServiceLink (request/reply on a DataBus link) unit tests: two nodes joined
// by an in-memory pipe, each with its own Participant, ServiceLink and receive
// loop, in one process.

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace std::chrono_literals;

namespace {

constexpr DelegateRemoteId SQUARE_ID = 300;     // int -> int
constexpr DelegateRemoteId NOSERVE_ID = 301;    // registered, never served
constexpr DelegateRemoteId UNKNOWN_ID = 302;    // never registered

// One end of an in-memory pipe: Send() queues to the peer's end
class PipeTransport : public ITransport {
public:
    PipeTransport* peer = nullptr;
    std::atomic<int> dropSends{0};              // drop the next N sends (a lost message)
    std::atomic<int> sends{0};

    int Send(const ByteWriter& os, const DmqHeader& header) override {
        sends++;
        if (dropSends > 0) { dropSends--; return 0; }
        std::lock_guard<std::mutex> lock(peer->m_mutex);
        peer->m_queue.push({ header, std::vector<char>(os.data(), os.data() + os.size()) });
        return 0;
    }

    int Receive(ByteReader& is, DmqHeader& header) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_queue.empty())
            return RECEIVE_NO_DATA;
        m_current = std::move(m_queue.front());     // the reader views it until the next Receive()
        m_queue.pop();
        header = m_current.header;
        is.assign(m_current.data.data(), m_current.data.size());
        return 0;
    }

    void Inject(DelegateRemoteId id, const std::vector<char>& bytes) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_queue.push({ DmqHeader(id, m_injectSeq++), bytes });
    }

private:
    struct Packet { DmqHeader header; std::vector<char> data; };
    std::mutex m_mutex;
    std::queue<Packet> m_queue;
    Packet m_current;
    uint16_t m_injectSeq = 50000;
};

// A node: transport, Participant, ServiceLink, and a receive loop that also
// runs the async timeout sweep
struct Node {
    PipeTransport transport;
    std::unique_ptr<Participant> participant;
    std::unique_ptr<ServiceLink> link;
    std::atomic<bool> pumping{false};
    std::thread pump;

    Node() : participant(std::make_unique<Participant>(transport)) {
        link = std::make_unique<ServiceLink>(*participant, transport);
    }
    ~Node() { StopPump(); link.reset(); }

    void StartPump() {
        pumping = true;
        pump = std::thread([this] {
            while (pumping) {
                while (participant->ProcessIncoming() == 0) {}
                if (link) link->ProcessTimeouts();
                std::this_thread::sleep_for(1ms);
            }
        });
    }
    void StopPump() {
        pumping = false;
        if (pump.joinable()) pump.join();
    }
};

void Connect(Node& a, Node& b) {
    a.transport.peer = &b.transport;
    b.transport.peer = &a.transport;
}

serialization::serializer::Serializer<void(int)> g_intSer;

void Register(Node& n) {
    n.link->AddService<int, int>(SQUARE_ID, g_intSer, g_intSer);
    n.link->AddService<int, int>(NOSERVE_ID, g_intSer, g_intSer);
}

std::atomic<int> g_handlerCalls{0};
std::atomic<IThread*> g_handlerThread{nullptr};
std::atomic<int> g_handlerDelayMs{0};

RequestResult<int> Square(const int& v) {
    g_handlerCalls++;
    g_handlerThread = ThisThread::GetCurrent();
    if (g_handlerDelayMs > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(g_handlerDelayMs.load()));
    if (v < 0)
        return RequestStatus::REJECTED;
    return v * v;
}

// Async results, delivered on g_callbackThread
std::mutex g_resultMutex;
std::vector<RequestResult<int>> g_results;
std::atomic<IThread*> g_resultThread{nullptr};

void OnResult(RequestResult<int> r) {
    std::lock_guard<std::mutex> lock(g_resultMutex);
    g_resultThread = ThisThread::GetCurrent();
    g_results.push_back(r);
}

size_t ResultCount() {
    std::lock_guard<std::mutex> lock(g_resultMutex);
    return g_results.size();
}

bool WaitResults(size_t n, std::chrono::milliseconds limit = 2000ms) {
    auto end = std::chrono::steady_clock::now() + limit;
    while (ResultCount() < n && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(1ms);
    return ResultCount() >= n;
}

void ResetResults() {
    std::lock_guard<std::mutex> lock(g_resultMutex);
    g_results.clear();
    g_resultThread = nullptr;
}

// Test 7: a blocking request from the receive thread itself
// A handler that makes a blocking request of its own on the same link, from
// the receive thread it runs on (test 7b)
ServiceLink* g_nestedLink = nullptr;
std::atomic<int> g_nestedStatus{-1};
std::atomic<long long> g_nestedMs{-1};
RequestResult<int> NestedRequest(const int& v) {
    const auto start = std::chrono::steady_clock::now();
    g_nestedStatus = static_cast<int>(g_nestedLink->Request<int, int>(SQUARE_ID, v, 2s).status);
    g_nestedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    return v * v;
}

ServiceLink* g_deadlockLink = nullptr;
RequestStatus RequestFromReceiveThread() {
    return g_deadlockLink->Request<int, int>(SQUARE_ID, 3, 500ms).status;
}

// Test 12: an int serializer that throws on demand, as msgpack and cereal do
// on bad input or a full buffer
class ThrowingIntSer : public dmq::ISerializer<void(int)> {
public:
    std::atomic<bool> throwWrite{false};
    std::atomic<bool> throwRead{false};
    ByteWriter& Write(ByteWriter& os, const int& v) override {
        if (throwWrite) throw std::runtime_error("write");
        return g_intSer.Write(os, v);
    }
    ByteReader& Read(ByteReader& is, int& v) override {
        if (throwRead) throw std::runtime_error("read");
        return g_intSer.Read(is, v);
    }
};
constexpr DelegateRemoteId THROW_ID = 303;

// Test 13: a handler on the receive thread that detaches its own link twice
ServiceLink* g_detachLink = nullptr;
std::atomic<bool> g_detachedTwice{false};
RequestResult<int> DetachTwice(const int& v) {
    g_detachLink->Detach();
    g_detachLink->Detach();     // waited on its own message for ever
    g_detachedTwice = true;
    return v;
}

} // namespace

int ServiceLinkTestMain() {
    std::cout << "Starting ServiceLinkTest..." << std::endl;
    Thread callbackThread("SvcCallback");
    callbackThread.CreateThread();

    // 1. Blocking round trip; REJECTED; NO_SERVER; UNKNOWN_SERVICE
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        client.StartPump();
        server.StartPump();

        auto r = client.link->Request<int, int>(SQUARE_ID, 7, 1s);
        DMQ_ASSERT_TRUE(r && r.status == RequestStatus::OK && *r.value == 49);

        r = client.link->Request<int, int>(SQUARE_ID, -1, 1s);
        DMQ_ASSERT_TRUE(!r && r.status == RequestStatus::REJECTED && !r.value);

        r = client.link->Request<int, int>(NOSERVE_ID, 2, 1s);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::NO_SERVER);

        r = client.link->Request<int, int>(UNKNOWN_ID, 2, 1s);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::UNKNOWN_SERVICE);
        DMQ_ASSERT_TRUE(client.link->GetPendingCount() == 0);
    }

    // 2. Timeout, then the late reply is dropped, counted and reported
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        std::atomic<int> dropped{0};
        std::atomic<int> droppedReason{-1};
        auto conn = client.link->OnDropped().Connect(MakeDelegate(
            std::function<void(DelegateRemoteId, RequestId, RequestStatus)>(
                [&](DelegateRemoteId, RequestId, RequestStatus s) { dropped++; droppedReason = static_cast<int>(s); })));
        client.StartPump();
        // The server isn't receiving yet
        auto r = client.link->Request<int, int>(SQUARE_ID, 4, 50ms);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::TIMEOUT && !r.value);
        server.StartPump();       // now it answers the old request
        for (int i = 0; i < 200 && dropped == 0; i++) std::this_thread::sleep_for(5ms);
        DMQ_ASSERT_TRUE(dropped == 1 && droppedReason == static_cast<int>(RequestStatus::TIMEOUT));
        DMQ_ASSERT_TRUE(client.link->GetDroppedCount() == 1);
        // The link still works
        r = client.link->Request<int, int>(SQUARE_ID, 5, 1s);
        DMQ_ASSERT_TRUE(r && *r.value == 25);
    }

    // 3. Async: the result on the callback's thread; timeout by the sweep
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        client.StartPump();
        server.StartPump();
        ResetResults();

        RequestId id = client.link->RequestAsync<int, int>(SQUARE_ID, 6, 1s, MakeDelegate(&OnResult, callbackThread));
        DMQ_ASSERT_TRUE(id != 0);
        DMQ_ASSERT_TRUE(WaitResults(1));
        {
            std::lock_guard<std::mutex> lock(g_resultMutex);
            DMQ_ASSERT_TRUE(g_results[0] && *g_results[0].value == 36);
            DMQ_ASSERT_TRUE(g_resultThread == &callbackThread);
        }

        // No server pump: the client's sweep times it out
        server.StopPump();
        ResetResults();
        id = client.link->RequestAsync<int, int>(SQUARE_ID, 6, 50ms, MakeDelegate(&OnResult, callbackThread));
        DMQ_ASSERT_TRUE(id != 0);
        DMQ_ASSERT_TRUE(WaitResults(1));
        {
            std::lock_guard<std::mutex> lock(g_resultMutex);
            DMQ_ASSERT_TRUE(g_results[0].status == RequestStatus::TIMEOUT);
        }
        DMQ_ASSERT_TRUE(client.link->GetPendingCount() == 0);

        // A timeout of zero, or a negative one, times out at the next sweep
        // with no reply
        ResetResults();
        id = client.link->RequestAsync<int, int>(SQUARE_ID, 6, 0ms, MakeDelegate(&OnResult, callbackThread));
        DMQ_ASSERT_TRUE(id != 0);
        id = client.link->RequestAsync<int, int>(SQUARE_ID, 6, -10ms, MakeDelegate(&OnResult, callbackThread));
        DMQ_ASSERT_TRUE(id != 0);
        DMQ_ASSERT_TRUE(WaitResults(2));
        {
            std::lock_guard<std::mutex> lock(g_resultMutex);
            DMQ_ASSERT_TRUE(g_results[0].status == RequestStatus::TIMEOUT);
            DMQ_ASSERT_TRUE(g_results[1].status == RequestStatus::TIMEOUT);
        }
        DMQ_ASSERT_TRUE(client.link->GetPendingCount() == 0);

        // A failure at once comes through the callback too
        ResetResults();
        id = client.link->RequestAsync<int, int>(UNKNOWN_ID, 1, 1s, MakeDelegate(&OnResult, callbackThread));
        DMQ_ASSERT_TRUE(id == 0);
        DMQ_ASSERT_TRUE(WaitResults(1));
        {
            std::lock_guard<std::mutex> lock(g_resultMutex);
            DMQ_ASSERT_TRUE(g_results[0].status == RequestStatus::UNKNOWN_SERVICE);
        }
    }

    // 4. Cancel: async, blocking (from another thread), and CancelAll
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        client.StartPump();       // the server never answers
        ResetResults();

        RequestId id = client.link->RequestAsync<int, int>(SQUARE_ID, 1, 10s, MakeDelegate(&OnResult, callbackThread));
        DMQ_ASSERT_TRUE(client.link->Cancel(id));
        DMQ_ASSERT_TRUE(!client.link->Cancel(id));      // already done
        DMQ_ASSERT_TRUE(WaitResults(1));
        {
            std::lock_guard<std::mutex> lock(g_resultMutex);
            DMQ_ASSERT_TRUE(g_results[0].status == RequestStatus::CANCELLED);
        }

        std::atomic<int> blockedStatus{-1};
        std::thread caller([&] {
            blockedStatus = static_cast<int>(client.link->Request<int, int>(SQUARE_ID, 1, 10s).status);
        });
        while (client.link->GetPendingCount() == 0) std::this_thread::sleep_for(1ms);
        auto start = std::chrono::steady_clock::now();
        client.link->CancelAll();
        caller.join();
        DMQ_ASSERT_TRUE(blockedStatus == static_cast<int>(RequestStatus::CANCELLED));
        DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < 1s);
        DMQ_ASSERT_TRUE(client.link->GetPendingCount() == 0);
    }

    // 5. Table full: SERVICE_MAX_PENDING in flight, the next fails at once
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        client.StartPump();       // the server never answers
        ResetResults();
        for (size_t i = 0; i < dmq::SERVICE_MAX_PENDING; i++)
            DMQ_ASSERT_TRUE((client.link->RequestAsync<int, int>(SQUARE_ID, 1, 10s, MakeDelegate(&OnResult, callbackThread)) != 0));
        auto r = client.link->Request<int, int>(SQUARE_ID, 1, 1s);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::TABLE_FULL);
        client.link->CancelAll();
        DMQ_ASSERT_TRUE(WaitResults(dmq::SERVICE_MAX_PENDING));
    }

    // 6. Handler on its own thread; handler on the receive thread
    {
        Thread serverWorker("SvcWorker");
        serverWorker.CreateThread();
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square), &serverWorker);
        client.StartPump();
        server.StartPump();
        g_handlerThread = nullptr;
        auto r = client.link->Request<int, int>(SQUARE_ID, 9, 1s);
        DMQ_ASSERT_TRUE(r && *r.value == 81);
        DMQ_ASSERT_TRUE(g_handlerThread == &serverWorker);

        // A slow handler on its thread doesn't stop the server receiving: while
        // it sleeps, a request answered on the receive thread (NO_SERVER) comes
        // straight back
        g_handlerDelayMs = 300;
        ResetResults();
        client.link->RequestAsync<int, int>(SQUARE_ID, 2, 2s, MakeDelegate(&OnResult, callbackThread));
        std::this_thread::sleep_for(20ms);
        const auto start = std::chrono::steady_clock::now();
        auto fast = client.link->Request<int, int>(NOSERVE_ID, 1, 1s);
        DMQ_ASSERT_TRUE(fast.status == RequestStatus::NO_SERVER);
        DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < 150ms);
        DMQ_ASSERT_TRUE(WaitResults(1));
        g_handlerDelayMs = 0;
        serverWorker.ExitThread();
    }

    // 7. A blocking request on the receive thread returns WOULD_DEADLOCK
    {
        Thread receiveThread("SvcReceive");
        receiveThread.CreateThread();
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        server.StartPump();
        client.link->SetReceiveThread(&receiveThread);
        g_deadlockLink = client.link.get();
        auto status = MakeDelegate(&RequestFromReceiveThread, receiveThread, WAIT_INFINITE)();
        DMQ_ASSERT_TRUE(status == RequestStatus::WOULD_DEADLOCK);
        // From another thread it's fine
        client.StartPump();
        DMQ_ASSERT_TRUE((client.link->Request<int, int>(SQUARE_ID, 3, 1s)));
        receiveThread.ExitThread();
    }

    // 7b. The same on a receive thread the library didn't create (a plain
    //     std::thread driving ProcessIncoming(), no SetReceiveThread()): once
    //     a request has arrived on it, a blocking request from its handler
    //     returns WOULD_DEADLOCK at once instead of waiting for a reply only
    //     that thread could receive
    {
        Node a, b;
        Connect(a, b);
        Register(a);
        Register(b);
        a.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&NestedRequest));
        b.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        g_nestedLink = a.link.get();
        g_nestedStatus = -1;
        g_nestedMs = -1;
        a.StartPump();
        b.StartPump();
        auto r = b.link->Request<int, int>(SQUARE_ID, 4, 2s);   // runs NestedRequest on a's pump
        DMQ_ASSERT_TRUE(r && *r.value == 16);
        DMQ_ASSERT_TRUE(g_nestedStatus == static_cast<int>(RequestStatus::WOULD_DEADLOCK));
        DMQ_ASSERT_TRUE(g_nestedMs >= 0 && g_nestedMs < 500);   // returned at once, not after the 2 s timeout
        // From another thread a's requests still work
        DMQ_ASSERT_TRUE((a.link->Request<int, int>(SQUARE_ID, 5, 1s)));
        g_nestedLink = nullptr;
    }

    // 8. Concurrent callers on one link: every reply reaches its own caller
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        client.StartPump();
        server.StartPump();
        std::atomic<int> ok{0};
        std::vector<std::thread> callers;
        for (int t = 0; t < 4; t++) {
            callers.emplace_back([&, t] {
                for (int i = 0; i < 50; i++) {
                    const int v = t * 100 + i;
                    auto r = client.link->Request<int, int>(SQUARE_ID, v, 2s);
                    if (r && *r.value == v * v) ok++;
                }
            });
        }
        for (auto& c : callers) c.join();
        DMQ_ASSERT_TRUE(ok == 200);
    }

    // 9. Destroying the link releases a blocked caller (CANCELLED)
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        client.StartPump();
        std::atomic<int> status{-1};
        std::thread caller([&] {
            status = static_cast<int>(client.link->Request<int, int>(SQUARE_ID, 1, 10s).status);
        });
        while (client.link->GetPendingCount() == 0) std::this_thread::sleep_for(1ms);
        client.StopPump();
        client.link.reset();      // waits for the caller to leave
        caller.join();
        DMQ_ASSERT_TRUE(status == static_cast<int>(RequestStatus::CANCELLED));
    }

    // 10. Replies are routed by the requester's node ID (two clients, one server)
    {
        PipeTransport clientA, clientB, serverToA, serverToB;
        clientA.peer = &serverToA;          // A's requests arrive at the server ...
        serverToA.peer = &clientA;          // ... whose replies to A go back to A
        clientB.peer = &serverToB;
        serverToB.peer = &clientB;
        // The server receives on two transports; one Participant per transport
        Participant serverInA(serverToA), serverInB(serverToB);
        Participant clientInA(clientA), clientInB(clientB);
        ServiceLink linkA(clientInA, clientA);
        ServiceLink linkB(clientInB, clientB);
        ServiceLink serverA(serverInA);
        serverA.AddRoute(5, serverToA);
        serverA.AddRoute(6, serverToB);
        ServiceLink serverB(serverInB);
        serverB.AddRoute(5, serverToA);
        serverB.AddRoute(6, serverToB);
        for (ServiceLink* l : { &linkA, &linkB, &serverA, &serverB })
            l->AddService<int, int>(SQUARE_ID, g_intSer, g_intSer);
        serverA.Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        serverB.Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));

        // Node ID is per process: switch it per requester, single-threaded
        auto pumpAll = [&] {
            for (int i = 0; i < 4; i++)
                for (Participant* p : { &serverInA, &serverInB, &clientInA, &clientInB })
                    while (p->ProcessIncoming() == 0) {}
        };
        DmqHeader::SetLocalNodeId(5);
        std::atomic<bool> doneA{false};
        RequestResult<int> resultA;
        linkA.RequestAsync<int, int>(SQUARE_ID, 2, 1s, MakeDelegate(std::function<void(RequestResult<int>)>(
            [&](RequestResult<int> r) { resultA = r; doneA = true; })));
        const int bSendsBefore = serverToB.sends;
        pumpAll();
        DMQ_ASSERT_TRUE(doneA && resultA && *resultA.value == 4);
        DMQ_ASSERT_TRUE(serverToB.sends == bSendsBefore);      // nothing went to B

        DmqHeader::SetLocalNodeId(6);
        std::atomic<bool> doneB{false};
        RequestResult<int> resultB;
        linkB.RequestAsync<int, int>(SQUARE_ID, 3, 1s, MakeDelegate(std::function<void(RequestResult<int>)>(
            [&](RequestResult<int> r) { resultB = r; doneB = true; })));
        pumpAll();
        DMQ_ASSERT_TRUE(doneB && resultB && *resultB.value == 9);

        // A requester with no route of its own: the reply is dropped and reported
        DmqHeader::SetLocalNodeId(7);
        std::atomic<int> noRoute{0};
        auto conn = serverA.OnDropped().Connect(MakeDelegate(
            std::function<void(DelegateRemoteId, RequestId, RequestStatus)>(
                [&](DelegateRemoteId, RequestId, RequestStatus s) { if (s == RequestStatus::NO_ROUTE) noRoute++; })));
        linkA.RequestAsync<int, int>(SQUARE_ID, 4, 1s, MakeDelegate(std::function<void(RequestResult<int>)>(
            [&](RequestResult<int>) {})));
        pumpAll();
        DMQ_ASSERT_TRUE(noRoute == 1);
        linkA.CancelAll();
        DmqHeader::SetLocalNodeId(0);
    }

    // 11. Malformed messages are dropped and reported, not delivered
    {
        Node node;
        Register(node);
        node.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        std::atomic<int> bad{0};
        auto conn = node.link->OnDropped().Connect(MakeDelegate(
            std::function<void(DelegateRemoteId, RequestId, RequestStatus)>(
                [&](DelegateRemoteId, RequestId, RequestStatus s) { if (s == RequestStatus::BAD_MESSAGE) bad++; })));
        const int calls = g_handlerCalls;
        // The envelope is the last 8 bytes: request ID, node, kind, status, version
        node.transport.Inject(SQUARE_ID, { 1, 2, 3 });                         // shorter than an envelope
        node.transport.Inject(SQUARE_ID, { 0, 0, 0, 1, 0, 1, 0, 9 });         // wrong version
        node.transport.Inject(SQUARE_ID, { 0, 0, 0, 0, 0, 1, 0, 1 });         // request ID 0
        node.transport.Inject(SQUARE_ID, { 0, 0, 0, 2, 0, 2, char(200), 1 });  // status out of range
        node.transport.Inject(SQUARE_ID, { 0, 0, 0, 3, 0, 1, 6, 1 });         // a request with a status
        while (node.participant->ProcessIncoming() == 0) {}
        DMQ_ASSERT_TRUE(bad == 5);
        DMQ_ASSERT_TRUE(g_handlerCalls == calls);
    }

#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)
    // 12. Issue #56: a serializer that throws fails the request instead of
    //     escaping: no leaked slot or count, and the links still destroy
    //     (their destructors waited for ever on a count a throw skipped)
    {
        ThrowingIntSer clientReq, clientRep, serverReq, serverRep;
        Node client, server;
        Connect(client, server);
        client.link->AddService<int, int>(THROW_ID, clientReq, clientRep);
        server.link->AddService<int, int>(THROW_ID, serverReq, serverRep);
        server.link->Serve<int, int>(THROW_ID, MakeDelegate(&Square));
        client.StartPump();
        server.StartPump();
        DMQ_ASSERT_TRUE((client.link->Request<int, int>(THROW_ID, 2, 1s)));

        clientReq.throwWrite = true;            // the request can't be written
        auto r = client.link->Request<int, int>(THROW_ID, 2, 1s);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::BAD_MESSAGE);
        DMQ_ASSERT_TRUE(client.link->GetPendingCount() == 0);
        clientReq.throwWrite = false;

        serverReq.throwRead = true;             // the server can't read it: replies BAD_MESSAGE
        r = client.link->Request<int, int>(THROW_ID, 2, 1s);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::BAD_MESSAGE);
        serverReq.throwRead = false;

        clientRep.throwRead = true;             // the client can't read the reply
        r = client.link->Request<int, int>(THROW_ID, 2, 1s);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::BAD_MESSAGE);
        ResetResults();
        client.link->RequestAsync<int, int>(THROW_ID, 2, 1s, MakeDelegate(&OnResult, callbackThread));
        DMQ_ASSERT_TRUE(WaitResults(1));
        {
            std::lock_guard<std::mutex> lock(g_resultMutex);
            DMQ_ASSERT_TRUE(g_results[0].status == RequestStatus::BAD_MESSAGE);
        }
        clientRep.throwRead = false;

        DMQ_ASSERT_TRUE((client.link->Request<int, int>(THROW_ID, 3, 1s)));   // still works
        DMQ_ASSERT_TRUE(client.link->GetPendingCount() == 0);
    }
#endif

    // 13. Issue #56: Detach() twice from a handler on the receive thread
    //     returns: the second one waited for ever on the handler's own message
    {
        Node client, server;
        Connect(client, server);
        Register(client);
        Register(server);
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&DetachTwice));
        g_detachLink = server.link.get();
        g_detachedTwice = false;
        client.StartPump();
        server.StartPump();
        auto r = client.link->Request<int, int>(SQUARE_ID, 5, 300ms);
        DMQ_ASSERT_TRUE(r.status == RequestStatus::TIMEOUT);   // detached: no reply
        auto end = std::chrono::steady_clock::now() + 2s;
        while (!g_detachedTwice && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(1ms);
        DMQ_ASSERT_TRUE(g_detachedTwice);       // a regression faults here, not hangs
        // Attached again, it serves as before
        server.link->Serve<int, int>(SQUARE_ID, MakeDelegate(&Square));
        server.link->Attach(*server.participant);
        DMQ_ASSERT_TRUE((client.link->Request<int, int>(SQUARE_ID, 6, 1s)));
        g_detachLink = nullptr;
    }

    callbackThread.ExitThread();
    std::cout << "ServiceLinkTest PASSED" << std::endl;
    return 0;
}

#else
int ServiceLinkTestMain() { return 0; }
#endif
