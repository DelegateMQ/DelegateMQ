// Needs a real thread port (DMQ_HAS_THREADING) and compiles to nothing on bare
// metal, so every DelegateMQ source file can be added to a build (see
// src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_HAS_THREADING)

#include "RemoteDispatcher.h"
#include "delegate-mq/extras/util/TimerDelegate.h"

namespace dmq::rpc {

using namespace dmq;
using namespace dmq::transport;
using dmq::util::TransportMonitor;
using dmq::util::RetryMonitor;

RemoteDispatcher::RemoteDispatcher(dmq::Duration ackTimeout)
    : m_thread("RemoteDispatcher", dmq::REMOTE_DISPATCHER_QUEUE_SIZE, dmq::os::FullPolicy::FAULT)
    , m_transportMonitor(ackTimeout)
    , m_recvThread("NetworkRecv")
{
    // No thread is created here: Attach() creates the network thread and
    // Start() the receive thread, so an MCU application can give them stacks
    // (SetStackMem()) first.
    m_statusConn = m_transportMonitor.OnSendStatus.Connect(dmq::MakeDelegate(this, &RemoteDispatcher::InternalStatusHandler));
}

RemoteDispatcher::~RemoteDispatcher()
{
    Stop();
    m_thread.ExitThread();
}

void RemoteDispatcher::Attach(dmq::transport::ITransport& sendTransport, dmq::transport::ITransport& recvTransport)
{
    DMQ_ASSERT_TRUE(m_txTransport == nullptr && m_rxTransport == nullptr); // Attach() called more than once
    m_txTransport = &sendTransport;
    m_rxTransport = &recvTransport;

    // The object can't work without its network thread
    const bool created = m_thread.CreateThread();
    DMQ_ASSERT_TRUE(created);
    (void)created;
}

void RemoteDispatcher::AttachRetryMonitor(RetryMonitor& retryMonitor)
{
    m_retryMonitor = &retryMonitor;
    m_deliveryFailedConn = retryMonitor.OnDeliveryFailed.Connect(dmq::MakeDelegate(this, &RemoteDispatcher::InternalDeliveryFailedHandler));
}

dmq::Duration RemoteDispatcher::GetInvokeWaitLimit() const
{
    const dmq::Duration ack = m_transportMonitor.GetTimeout();
    int retries = m_retryMonitor ? m_retryMonitor->GetMaxRetries() : 0;
    if (retries < 0)
        retries = 0;
    // Each attempt's TIMEOUT is seen up to one poll interval after it expires;
    // half an ACK timeout on top is scheduling slack.
    return (ack + TIMEOUT_POLL_INTERVAL) * (retries + 1) + ack / 2;
}

dmq::transport::ITransport& RemoteDispatcher::GetSendTransport()
{
    DMQ_ASSERT_TRUE(m_txTransport != nullptr); // Attach() must be called first
    return m_sendTracker;
}

int RemoteDispatcher::SendTracker::Send(const dmq::ByteWriter& os, const DmqHeader& header)
{
    ITransport* const tx = m_owner.m_txTransport;
    DMQ_ASSERT_TRUE(tx != nullptr); // Attach() must be called first

    // Only a RemoteInvokeWait() send, on the network thread. The thread check
    // comes first: m_trackNextSend is only ever touched on that thread.
    if (!m_owner.m_thread.IsCurrentThread() || !m_owner.m_trackNextSend)
        return tx->Send(os, header);
    m_owner.m_trackNextSend = false;

    // Register before sending, so the ACK can't arrive first. A failed Add()
    // (pending map full, sequence collision) is reported by the monitor; the
    // send fails with it, and RemoteInvokeWait() returns false at once.
    if (!m_owner.m_transportMonitor.Add(header.GetSeqNum(), header.GetId()))
        return -1;
    const int err = tx->Send(os, header);
    if (err != 0)
        // Nothing went out: free the entry without a false SUCCESS or TIMEOUT
        (void)m_owner.m_transportMonitor.Cancel(header.GetSeqNum(), header.GetId());
    return err;
}

int RemoteDispatcher::SendTracker::Receive(dmq::ByteReader& is, DmqHeader& header)
{
    ITransport* const tx = m_owner.m_txTransport;
    DMQ_ASSERT_TRUE(tx != nullptr); // Attach() must be called first
    return tx->Receive(is, header);
}

void RemoteDispatcher::Start()
{
    dmq::LockGuard<dmq::Mutex> lock(m_lifecycleMutex);
    DMQ_ASSERT_TRUE(m_state != State::STOPPED);   // single use: Start() after Stop()
    if (m_state == State::RUNNING)
        return;
    DMQ_ASSERT_TRUE(m_txTransport != nullptr && m_rxTransport != nullptr); // Attach() must be called first

    // The object can't receive without its receive thread
    const bool created = m_recvThread.CreateThread();
    DMQ_ASSERT_TRUE(created);
    (void)created;

    // Post the "RecvThread" loop to run on this new thread.
    dmq::MakeDelegate(this, &RemoteDispatcher::RecvThread, m_recvThread).AsyncInvoke();

    m_timeoutTimerConn = m_timeoutTimer.OnExpired.Connect(dmq::util::MakeTimerDelegate(this, &RemoteDispatcher::Timeout, m_thread));
    m_timeoutTimer.Start(TIMEOUT_POLL_INTERVAL);
    m_state = State::RUNNING;
}

void RemoteDispatcher::Stop()
{
    // On the network thread the flush below would wait for itself; on the
    // receive thread ExitThread() would join itself
    if (m_thread.IsCurrentThread() || m_recvThread.IsCurrentThread()) {
        dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::WOULD_DEADLOCK));
        DMQ_ASSERT();   // Stop() called from a RemoteDispatcher thread: call it from another thread
    }

    bool flushed = true;
    {
        // A second caller waits here until the first has finished
        dmq::LockGuard<dmq::Mutex> lock(m_lifecycleMutex);
        if (m_state == State::RUNNING)
            flushed = StopRunning();
        else if (m_state == State::IDLE)
            m_thread.ExitThread();   // attached, never started (or not attached: no-op)
        m_state = State::STOPPED;   // single use, also when never started
    }

    // Logged with no lock held
    if (!flushed) {
        DMQ_LOG_WRN("RemoteDispatcher", "Stop(): queued sends not done after %ld ms; closing anyway",
                    static_cast<long>(dmq::STOP_FLUSH_TIMEOUT.count()));
    }
}

bool RemoteDispatcher::StopRunning()
{
    // 1. Signal exit flag FIRST so RecvThread knows it should terminate, and
    // Timeout() (already queued, or queued by a timer tick in progress) does
    // nothing from here on
    m_recvThreadExit = true;
    m_recvRetryWake.Signal();   // ends a wait after a failed Receive()
    m_timeoutTimer.Stop();
    m_timeoutTimerConn.Disconnect();

    // 2. Let sends already queued on the network thread go out before the
    // transports close: an application that sends and then calls Stop()
    // (a final STOP command) otherwise has that send fail on a closed
    // transport and reported as a delivery failure. Waits for the sends
    // only, not for their ACKs, and at most STOP_FLUSH_TIMEOUT: a network
    // thread stuck in a send must not hang shutdown. On timeout the no-op
    // is abandoned, not run later, and the sends still queued fail on the
    // closed transport, each reported by its own delivery-failure path.
    const bool flushed = dmq::MakeDelegate(this, &RemoteDispatcher::FlushQueued, m_thread,
                                           dmq::STOP_FLUSH_TIMEOUT).AsyncInvoke().has_value();

    // 3. Close transports to unblock any pending Receive() calls.
    // This is necessary because some transports (like sockets) are blocking
    // and won't return until a message arrives or the resource is closed.
    // ITransport has no Close() of its own -- the owning class supplies a
    // handler via SetCloseHandler() to close whichever concrete
    // transport(s) it owns. Optional: if never set, this is a no-op.
    if (m_closeHandler)
        m_closeHandler();

    // 4. Exit/Join the receive thread.
    m_recvThread.ExitThread();

    // 5. End the network thread, so nothing runs on it after Stop() returns
    // and the owner can destroy the transports, channels and RetryMonitor.
    // What is still queued runs first: a send fails on the closed transport
    // (reported), a Timeout() does nothing. This waits for a send that the
    // close handler didn't unblock; anything posted later is refused
    // (THREAD/NOT_RUNNING).
    m_thread.ExitThread();

    // 6. Stop the forwarding
    m_statusConn.Disconnect();
    m_deliveryFailedConn.Disconnect();
    return flushed;
}

void RemoteDispatcher::RegisterEndpoint(dmq::DelegateRemoteId id, dmq::IRemoteInvoker* endpoint)
{
    // Setup misuse: a null endpoint, or an id no message can carry (0 is the
    // ACK id, 65535 means "none")
    DMQ_ASSERT_TRUE(endpoint != nullptr);
    DMQ_ASSERT_TRUE(id != dmq::ACK_REMOTE_ID && id != dmq::INVALID_REMOTE_ID);

    dmq::LockGuard<dmq::Mutex> lock(m_endpointMutex);
    const bool inserted = m_receiveIdMap.emplace(id, endpoint).second;
    DMQ_ASSERT_TRUE(inserted);   // id already registered: UnregisterEndpoint() it first
    (void)inserted;
}

void RemoteDispatcher::UnregisterEndpoint(dmq::DelegateRemoteId id)
{
    {
        dmq::LockGuard<dmq::Mutex> lock(m_endpointMutex);
        m_receiveIdMap.erase(id);
    }

    // Incoming() may have looked the endpoint up just before the erase and be
    // calling it now, on the network thread. Wait for that thread to finish
    // what it's doing, so the caller can destroy the endpoint when this
    // returns. WAIT_INFINITE: the caller frees the endpoint after returning.
    // The network thread runs from Attach() to Stop(); before Attach() and
    // after Stop() nothing can be calling an endpoint. On the receive thread
    // (an OnStatus or OnError handler) no message is being handled: that
    // thread waits for each one before it does anything else. Waiting there
    // would also stall the ACKs, and deadlock with a Stop() joining it.
    if (m_thread.IsCurrentThread() || m_recvThread.IsCurrentThread() || m_txTransport == nullptr)
        return;
    {
        dmq::LockGuard<dmq::Mutex> lock(m_lifecycleMutex);
        if (m_state == State::STOPPED)
            return;
    }
    dmq::MakeDelegate(this, &RemoteDispatcher::FlushQueued, m_thread, dmq::WAIT_INFINITE)();
}

//------------------------------------------------------------------------------
// RecvThread
//------------------------------------------------------------------------------
/// @brief The main loop for the background receive thread.
void RemoteDispatcher::RecvThread()
{
    // True while Receive() keeps failing: only the first failure of a run is
    // reported (a dead link would otherwise report on every call)
    bool receiveFailing = false;

    while (!m_recvThreadExit)
    {
        DmqHeader header;

        // A fresh (empty) reader each time: a transport that returns 0 with no
        // data and doesn't assign it must not replay the previous message
        dmq::ByteReader received;

        // Block reading from the physical transport
        int error = m_rxTransport->Receive(received, header);

        // A message, or an idle poll: the link works again
        if (error >= 0)
            receiveFailing = false;

        if (error == 0 && !m_recvThreadExit)
        {
            // Filter out ACKs before marshaling so empty ACK frames don't consume
            // queue slots on m_thread, while valid 0-byte payloads (e.g. void() RPCs)
            // still dispatch to Incoming().
            if (header.GetId() != dmq::ACK_REMOTE_ID)
            {
                // The bytes are in the transport's receive buffer, valid only until its
                // next Receive(): copy them for the RemoteDispatcher thread, which
                // gets them through a shared_ptr (no further copy)
                auto arg_data = dmq::xmake_shared<dmq::ByteWriter>();
                if (received.size() > 0)
                    arg_data->write(received.data(), received.size());
                if (!arg_data->good())
                {
                    // Longer than DMQ_MAX_MESSAGE_SIZE (a transport buffer larger
                    // than the cap): the copy holds nothing, so don't dispatch it
                    dmq::ReportError(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_MESSAGE_TOO_LARGE), 0, header.GetId(), header.GetSeqNum());
                    InternalErrorHandler(header.GetId(), dmq::DelegateError::ERR_MESSAGE_TOO_LARGE, 0);
                    continue;
                }
                // Waits until Incoming() has run on the network thread, at most
                // REMOTE_DISPATCHER_RECV_TIMEOUT: a slow handler holds up receiving
                // instead of piling received messages up in the queue
                const auto dispatched = dmq::MakeDelegate(this, &RemoteDispatcher::Incoming, m_thread,
                                                          dmq::REMOTE_DISPATCHER_RECV_TIMEOUT)
                    .AsyncInvoke(header, arg_data);
                if (!dispatched.has_value() && !m_recvThreadExit)
                {
                    // The transport already ACKed this packet, so an invoke timeout
                    // is a real message loss. aux 0: no transport error (a
                    // send-side ERR_DISPATCH carries the transport's code, where -1
                    // usually means "closed").
                    dmq::ReportError(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_DISPATCH), 0, header.GetId(), header.GetSeqNum());
                    InternalErrorHandler(header.GetId(), dmq::DelegateError::ERR_DISPATCH, 0);
                }
            }
        }
        else if (error < 0 && !m_recvThreadExit)
        {
            // Negative is a genuine transport fault (bad frame, socket error);
            // ITransport::RECEIVE_NO_DATA (a receive timeout) is not reported.
            // The m_recvThreadExit guard excludes the one expected non-fault
            // case: Stop() closing the socket to unblock this call.
            if (!receiveFailing)
            {
                receiveFailing = true;
                dmq::ReportError(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_TRANSPORT_RECEIVE), error, dmq::INVALID_REMOTE_ID);
                InternalErrorHandler(dmq::INVALID_REMOTE_ID, dmq::DelegateError::ERR_TRANSPORT_RECEIVE, error);
            }
            // A transport that fails at once (a closed socket) would otherwise
            // spin this thread. Stop() ends the wait early.
            (void)m_recvRetryWake.Wait(dmq::REMOTE_DISPATCHER_RECV_RETRY);   // timeout or Stop(): either way, loop
        }
    }
}

//------------------------------------------------------------------------------
// Incoming
//------------------------------------------------------------------------------
/// @brief Handles incoming messages on the main Network Thread.
void RemoteDispatcher::Incoming(DmqHeader& header, std::shared_ptr<dmq::ByteWriter> arg_data)
{
    // Filter out ACKs; we only dispatch application data here.
    if (header.GetId() != dmq::ACK_REMOTE_ID) {
        // Find the registered endpoint for this Message ID. Called outside the
        // lock: a handler may register or unregister endpoints. UnregisterEndpoint()
        // waits for this thread, so the endpoint outlives the call.
        dmq::IRemoteInvoker* endpoint = nullptr;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_endpointMutex);
            auto it = m_receiveIdMap.find(header.GetId());
            if (it != m_receiveIdMap.end())
                endpoint = it->second;
        }

        // A retry whose original was delivered (only its ACK was lost) reuses
        // the sequence number: drop it. Only for a known id, as Participant does.
        dmq::util::DuplicateFilter::Result seen;
        if (endpoint) {
            {
                dmq::LockGuard<dmq::Mutex> lock(m_dupMutex);
                seen = m_dupFilter.Check(header.GetNodeId(), header.GetId(), header.GetSeqNum(), dmq::Clock::now());
                // Serialized under m_dupMutex: plain load+store avoids libatomic RMW on Cortex-M0
                if (seen.duplicate)
                    m_duplicatesDropped.store(m_duplicatesDropped.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            }

            // Dropped, not delivered: counted above and reported here, never silently
            if (seen.duplicate) {
                // Node 0 (unset) senders share one history per id: several of them
                // number from 0 alike, so a real message can be taken for a retry.
                // Said once; every drop still reaches OnDuplicateDropped.
                if (header.GetNodeId() == 0 && !m_warnedNodeZeroDrop) {
                    m_warnedNodeZeroDrop = true;
                    DMQ_LOG_WRN("RemoteDispatcher", "Dropped a duplicate from node ID 0 (id=%u seq=%u): "
                                "senders at 0 share one history; set DMQ_NODE_ID",
                                static_cast<unsigned>(header.GetId()), static_cast<unsigned>(header.GetSeqNum()));
                }
                OnDuplicateDropped(header.GetId(), header.GetSeqNum(), header.GetNodeId());
                return;
            }
        }

        // If found, let the endpoint handle deserialization and execution. It
        // reports a failure to its own error handler.
        if (endpoint) {
            dmq::ByteReader reader(*arg_data);
            (void)endpoint->Invoke(reader);

            // The history table was full (DMQ_SEQ_HISTORY_MAX_KEYS): the least
            // recently heard live sender and id lost its history, so a retry of
            // one of its messages can now be handled twice. aux = the new sender.
            // Reported after the call: an error handler may unregister and
            // destroy the endpoint (UnregisterEndpoint() doesn't wait on this thread).
            if (seen.evicted) {
                dmq::ReportError(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_CAPACITY_EXCEEDED), header.GetNodeId(), header.GetId(), header.GetSeqNum());
                InternalErrorHandler(header.GetId(), dmq::DelegateError::ERR_CAPACITY_EXCEEDED, header.GetNodeId());
            }
        } else {
            dmq::ReportError(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_NO_DISPATCHER), 0, header.GetId(), header.GetSeqNum());
            InternalErrorHandler(header.GetId(), dmq::DelegateError::ERR_NO_DISPATCHER, 0);
        }
    }
}

void RemoteDispatcher::SetSeqHistoryExpiry(dmq::Duration expiry)
{
    dmq::LockGuard<dmq::Mutex> lock(m_dupMutex);
    m_dupFilter.SetExpiry(expiry);
}

void RemoteDispatcher::Timeout()
{
    // Stop() has begun: the transports may be closed or about to be destroyed
    if (m_recvThreadExit)
        return;
    m_transportMonitor.Process();
}

void RemoteDispatcher::InternalErrorHandler(dmq::DelegateRemoteId id, dmq::DelegateError error, dmq::DelegateErrorAux aux) {
    // A channel's handler is also called with SUCCESS after every good send
    if (error == dmq::DelegateError::SUCCESS)
        return;
    OnError(id, error, aux);
}

void RemoteDispatcher::InternalStatusHandler(dmq::DelegateRemoteId id, uint16_t seq, TransportMonitor::Status status) {
    OnStatus(id, seq, status);
}

void RemoteDispatcher::InternalDeliveryFailedHandler(dmq::DelegateRemoteId id, uint16_t seqNum) {
    OnDeliveryFailed(id, seqNum);
}

} // namespace dmq::rpc

#endif // DMQ_HAS_THREADING
