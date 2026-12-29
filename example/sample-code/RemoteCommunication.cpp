/// @file
/// @brief Implements a complete Remote Delegate example using a mock transport layer.
///
/// @details
/// This example demonstrates the current DelegateMQ remote delegate pattern using
/// `RemoteChannel<Sig>` to send data between two active objects (`Sender` and `Receiver`)
/// running on separate threads.
///
/// **Key Components:**
/// * **MockTransport:** Implements `ITransport` — `Send()` stores the serialized payload
///   and `DmqHeader` in a shared buffer; `Receive()` retrieves them for the polling side,
///   or returns `RECEIVE_NO_DATA` when the buffer is empty.
/// * **Data:** User-defined type inheriting `serialize::I` — binary serialization
///   handled by `msg_serialize` via the predefined `Serializer<>`.
/// * **RemoteChannel<Sig>:** Single setup object per message signature — owns the
///   `Dispatcher`, stream, and serializer. `Bind()` wires everything in one call.
/// * **Active Objects:** Both `Sender` and `Receiver` run on their own `Thread` and
///   use `Timer` objects to drive periodic sending and polling. The timers only fire
///   while something calls `Timer::ProcessTimers()` (here, test/main.cpp's loop).

#include "RemoteCommunication.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <mutex>
#include <chrono>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace dmq::transport;
using namespace std;

namespace Example
{
    // Data transferred between Sender and Receiver.
    // Inherits serialize::I so msg_serialize can binary-serialize it via Serializer<>.
    class Data : public serialize::I
    {
    public:
        int x = 0;
        int y = 0;
        std::string msg;

        virtual dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override {
            ms.write(os, x);
            ms.write(os, y);
            ms.write(os, msg);
            return os;
        }

        virtual dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override {
            ms.read(is, x);
            ms.read(is, y);
            ms.read(is, msg);
            return is;
        }
    };

    // Mock transport implementing ITransport.
    // Send() stores the payload + header in a shared buffer (thread-safe).
    // Receive() retrieves the stored payload and header, returning RECEIVE_NO_DATA if none available.
    class MockTransport : public ITransport
    {
    public:
        int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
            std::lock_guard<std::mutex> lk(m_mutex);
            // One-message buffer: refuse to overwrite an unread message. A real
            // transport would queue it (or block) instead.
            if (m_hasData)
                return -1;
            m_payload.assign(os.data(), os.size());
            m_header = header;
            m_hasData = true;
            return 0;
        }

        int Receive(dmq::ByteReader& is, DmqHeader& header) override {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (!m_hasData)
                return RECEIVE_NO_DATA;
            m_rxPayload = m_payload;    // the reader views this copy until the next Receive()
            is.assign(m_rxPayload.data(), m_rxPayload.size());
            header = m_header;
            m_hasData = false;
            return 0;
        }

    private:
        std::mutex m_mutex;
        xstring m_payload;
        xstring m_rxPayload;
        DmqHeader m_header;
        bool m_hasData = false;
    };

    // Sender is an active object that periodically sends Data to the remote.
    class Sender : public std::enable_shared_from_this<Sender>
    {
    public:
        Sender(MockTransport& transport, DelegateRemoteId id)
            : m_thread("Sender")
            , m_channel(transport, m_serializer, id)    // send-only: id here, no Bind() needed
        {
        }

        void Init()
        {
            // Report send failures (e.g. the transport refused the message)
            m_channel.SetErrorHandler(MakeDelegate(this, &Sender::OnSendError));

            m_thread.CreateThread();

            // MakeTimerDelegate: at most one tick in flight, so a slow Send() can't flood the queue
            m_sendTimerConn = m_sendTimer.OnExpired.Connect(MakeTimerDelegate(shared_from_this(), &Sender::Send, m_thread));
            m_sendTimer.Start(std::chrono::milliseconds(100));
        }

        ~Sender()
        {
            Term();
        }

        // Quiesce all activity. Must be called while the transport is still alive:
        // stops the timer, severs the timer connection, and joins the worker thread
        // so no in-flight Send() can touch the transport afterward. Calling Term()
        // explicitly (rather than relying on the destructor) also guarantees the
        // final shared_ptr release destroys Sender on the caller's thread — if the
        // worker's async delegate held the last reference, ~Sender would run on the
        // worker thread and ExitThread() could not join itself.
        void Term()
        {
            m_sendTimer.Stop();
            m_sendTimerConn.Disconnect();
            m_thread.ExitThread();
        }

        // Invoked on m_thread: serialize Data and dispatch to the remote
        void Send()
        {
            static int pos = 0;
            Data data;
            data.x = pos++;
            data.y = pos++;
            data.msg = "Hello";
            m_channel(data);
        }

        // Called on m_thread after each send; SUCCESS is reported too
        void OnSendError(DelegateRemoteId id, DelegateError error, DelegateErrorAux aux)
        {
            if (error != DelegateError::SUCCESS)
                cout << "Sender: send failed, id " << id << " error " << static_cast<int>(error)
                     << " aux " << aux << endl;
        }

    private:
        Thread m_thread;
        Timer m_sendTimer;
        dmq::ScopedConnection m_sendTimerConn;

        dmq::serialization::Serializer<void(Data)> m_serializer;
        dmq::RemoteChannel<void(Data)> m_channel;
    };

    // Receiver is an active object that polls the transport and dispatches incoming data.
    class Receiver : public std::enable_shared_from_this<Receiver>
    {
    public:
        Receiver(MockTransport& transport, DelegateRemoteId id)
            : m_thread("Receiver")
            , m_transport(transport)
            , m_channel(transport, m_serializer)
            , m_id(id)
        {
        }

        void Init()
        {
            // Receiver-side bind: wire DataUpdate as the remote target function
            m_channel.Bind(this, &Receiver::DataUpdate, m_id);

            m_thread.CreateThread();

            m_recvTimerConn = m_recvTimer.OnExpired.Connect(MakeTimerDelegate(shared_from_this(), &Receiver::Poll, m_thread));
            m_recvTimer.Start(std::chrono::milliseconds(50));
        }

        ~Receiver()
        {
            Term();
        }

        // Quiesce all activity. See Sender::Term() for why this must be called
        // explicitly before the transport is destroyed.
        void Term()
        {
            m_recvTimer.Stop();
            m_recvTimerConn.Disconnect();
            m_thread.ExitThread();
        }

        // Invoked on m_thread: poll transport, deserialize, and invoke DataUpdate
        void Poll()
        {
            DmqHeader header;
            dmq::ByteReader is;
            int rc = m_transport.Receive(is, header);
            if (rc == ITransport::RECEIVE_NO_DATA)
                return;     // nothing arrived: poll again next tick
            if (rc < 0) {
                cout << "Receiver: transport receive error " << rc << endl;
                return;
            }
            if (!m_channel.GetEndpoint()->Invoke(is))
                cout << "Receiver: failed to invoke DataUpdate" << endl;
        }

        // Remote target function: called when Sender dispatches a Data value
        void DataUpdate(Data data)
        {
            cout << "Receiver::DataUpdate: " << data.x
                 << " " << data.y
                 << " " << data.msg << endl;
        }

    private:
        Thread m_thread;
        Timer m_recvTimer;
        dmq::ScopedConnection m_recvTimerConn;

        MockTransport& m_transport;
        dmq::serialization::Serializer<void(Data)> m_serializer;
        dmq::RemoteChannel<void(Data)> m_channel;
        DelegateRemoteId m_id;
    };

    void RemoteCommunicationExample()
    {
        DelegateRemoteId id = 1;

        MockTransport transport;
        auto sender = xmake_shared<Sender>(transport, id);
        sender->Init();
        auto receiver = xmake_shared<Receiver>(transport, id);
        receiver->Init();

        // Wait while sender and receiver communicate
        this_thread::sleep_for(chrono::milliseconds(500));

        // Quiesce sender and receiver BEFORE transport goes out of scope. The timer
        // dispatches Send()/Poll() through async delegates that lock a shared_ptr to
        // the target during invocation; without an explicit join here, a worker thread
        // can still be inside Send()/Poll() using the transport after this scope
        // destroys it (use-after-free).
        sender->Term();
        receiver->Term();
    }
}
