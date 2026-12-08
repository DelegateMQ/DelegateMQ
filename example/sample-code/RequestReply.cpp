/// @file
/// @brief Request/reply between two DataBus nodes with ServiceLink: a call that
/// returns a value, a status and a timeout, instead of "publish and hope".
///
/// Two nodes in one process, joined by an in-memory pipe (in a real system, a
/// UDP, serial or shared-memory transport). Each node has a Participant (its
/// end of the link), a ServiceLink on it, and a receive loop.
///
/// - The server registers the service and serves it: a handler returns a
///   RequestResult<Rep> (a value, or a status such as REJECTED).
/// - The client calls Request() (blocks until the reply or the timeout) or
///   RequestAsync() (the result arrives on a thread of its choosing).
/// - Every call ends with a status: OK, TIMEOUT, REJECTED, NO_SERVER, ...
///   A request sent again after a TIMEOUT runs the handler again, so make
///   requests set a state, not toggle one.
///
/// A NetworkNode has a ServiceLink built in (NetworkNode::Services()); this
/// sample builds one by hand to show the parts. See docs/DATABUS.md.

#include "RequestReply.h"
#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace std;
using namespace std::chrono_literals;

namespace Example
{
    namespace
    {
        // The service's ID and types, shared by both nodes (one header in an app)
        constexpr DelegateRemoteId READ_CHANNEL = 400;      // int channel -> int value

        // One end of an in-memory pipe: Send() queues to the peer's end
        class PipeTransport : public ITransport
        {
        public:
            PipeTransport* peer = nullptr;

            int Send(const ByteWriter& os, const DmqHeader& header) override
            {
                std::lock_guard<std::mutex> lock(peer->m_mutex);
                peer->m_queue.push({ header, std::vector<char>(os.data(), os.data() + os.size()) });
                return 0;
            }

            int Receive(ByteReader& is, DmqHeader& header) override
            {
                is.assign(nullptr, 0);                      // set on every call (ITransport contract)
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_queue.empty())
                    return RECEIVE_NO_DATA;
                m_current = std::move(m_queue.front());     // the reader views it until the next Receive()
                m_queue.pop();
                header = m_current.header;
                is.assign(m_current.data.data(), m_current.data.size());
                return 0;
            }

        private:
            struct Packet { DmqHeader header; std::vector<char> data; };
            std::mutex m_mutex;
            std::queue<Packet> m_queue;
            Packet m_current;
        };

        // The raw serializer is always built in (whatever DMQ_SERIALIZE_* is),
        // and fits peers that share an ABI, as two nodes in one process do
        serialization::raw::Serializer<void(int)> s_intSer;

        // A node: transport, Participant, ServiceLink and a receive loop. The loop
        // also runs ProcessTimeouts(), which ends overdue async requests.
        class Node
        {
        public:
            Node() : m_participant(m_transport), m_link(m_participant, m_transport)
            {
                m_link.AddService<int, int>(READ_CHANNEL, s_intSer, s_intSer);
            }
            ~Node() { Stop(); }

            void ConnectTo(Node& other) { m_transport.peer = &other.m_transport; }
            ServiceLink& Link() { return m_link; }

            void Start()
            {
                m_running = true;
                m_rx = std::thread([this]() {
                    while (m_running) {
                        while (m_participant.ProcessIncoming() == 0) {}
                        m_link.ProcessTimeouts();
                        std::this_thread::sleep_for(1ms);
                    }
                });
            }

            void Stop()
            {
                m_running = false;
                if (m_rx.joinable())
                    m_rx.join();
            }

        private:
            PipeTransport m_transport;
            Participant m_participant;
            ServiceLink m_link;
            std::atomic<bool> m_running{ false };
            std::thread m_rx;
        };

        // The server's handler: runs on the server's receive thread (or on a
        // thread given to Serve() for slow work)
        RequestResult<int> ReadChannel(const int& channel)
        {
            if (channel < 0 || channel > 7)
                return RequestStatus::REJECTED;     // a status instead of a value
            return channel * 100 + 42;
        }

        const char* StatusName(RequestStatus s)
        {
            switch (s) {
            case RequestStatus::OK: return "OK";
            case RequestStatus::TIMEOUT: return "TIMEOUT";
            case RequestStatus::REJECTED: return "REJECTED";
            case RequestStatus::NO_SERVER: return "NO_SERVER";
            default: return "other";
            }
        }
    }

    void RequestReplyExample()
    {
        Node server;
        Node client;
        server.ConnectTo(client);
        client.ConnectTo(server);
        server.Link().Serve<int, int>(READ_CHANNEL, MakeDelegate(&ReadChannel));
        server.Start();
        client.Start();

        // Blocking: the caller waits for the reply (not on the link's receive
        // thread: that returns WOULD_DEADLOCK)
        auto r = client.Link().Request<int, int>(READ_CHANNEL, 3, 1s);
        cout << "[Client] Request(3): " << StatusName(r.status);
        if (r)
            cout << ", value " << *r.value;
        cout << "\n";

        r = client.Link().Request<int, int>(READ_CHANNEL, 99, 1s);
        cout << "[Client] Request(99): " << StatusName(r.status) << " by the server\n";

        // Async: the result arrives on a thread of the caller's choosing
        Thread replyThread("ReplyThread");
        replyThread.CreateThread();
        // The future is taken before the request can complete: a promise's
        // members aren't safe to call from two threads at once
        std::promise<void> done;
        auto doneFuture = done.get_future();
        auto onResult = [&done](RequestResult<int> result) {
            cout << "[Client] RequestAsync(5) on ReplyThread: " << StatusName(result.status)
                 << ", value " << (result ? *result.value : -1) << "\n";
            done.set_value();
        };
        client.Link().RequestAsync<int, int>(READ_CHANNEL, 5, 1s, MakeDelegate(onResult, replyThread));
        doneFuture.wait();

        // A peer that doesn't answer: stop the server's receive loop
        server.Stop();
        r = client.Link().Request<int, int>(READ_CHANNEL, 1, 50ms);
        cout << "[Client] Request(1) with the server stopped: " << StatusName(r.status) << endl;

        // Shutdown: the receive loops, then the reply thread
        client.Stop();
        replyThread.ExitThread();
    }
}

#else

namespace Example
{
    void RequestReplyExample() { }
}

#endif
