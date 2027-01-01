/// @file DmqInterop.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief C++ implementation of the DelegateMQ Native Interop DLL.
///
/// @details This DLL wraps the C++ DelegateMQ core to provide a C-compatible
/// API for languages like C# and Python.
///
/// Outgoing messages use the same reliability stack as NetworkNode's RELIABLE
/// mode: ReliableTransport -> RetryMonitor -> TransportMonitor over the raw send
/// transport. A dedicated send-monitor thread drains ACKs and runs
/// TransportMonitor::Process(), so ACK handling isn't held up by the recv
/// channel's blocking receive.
///
/// Every failure reaches the caller's error callback: the DLL's own, the C++
/// library's recoverable errors (dmq::SetErrorHandler, as DMQ_ERR_LIBRARY) and
/// rejected incoming frames (DMQ_ERR_RECEIVE). The library's log lines go to the
/// log callback (dmq::SetLogHandler).

#include <iostream>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <atomic>
#include <thread>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

// DelegateMQ core includes
#include "delegate-mq/delegate/IDispatcher.h"  // For DelegateRemoteId and ACK_REMOTE_ID
#include "delegate-mq/delegate/Signal.h"

// Port and Extra includes
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "delegate-mq/extras/util/TransportMonitor.h"
#include "delegate-mq/extras/util/RetryMonitor.h"
#include "delegate-mq/extras/util/ReliableTransport.h"
#include "delegate-mq/extras/util/DuplicateFilter.h"
#include "delegate-mq/extras/util/Error.h"
#include "delegate-mq/extras/util/Log.h"

#include "DmqInterop.h"

// ---------------------------------------------------------------------------
// Transport Selection based on DMQ_TRANSPORT_* defines
// ---------------------------------------------------------------------------

// The recv (incoming/subscribe) and send (outgoing/command) channels use distinct
// transport types for the UDP ports: recv joins a multicast group so any number of
// clients can receive the same stream concurrently, while send stays a plain unicast
// socket back to the single remote peer. ZeroMQ's PUB/SUB sockets already fan out to
// multiple subscribers without OS-level port sharing, so both channels share one type.
#if defined(DMQ_TRANSPORT_ZEROMQ)
    #include "delegate-mq/port/transport/zeromq/ZeroMqTransport.h"
    using SendTransportType = dmq::transport::ZeroMqTransport;
    using RecvTransportType = dmq::transport::ZeroMqTransport;
#elif defined(DMQ_TRANSPORT_WIN32_UDP)
    #include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"
    #include "delegate-mq/port/transport/win32-udp/MulticastTransport.h"
    using SendTransportType = dmq::transport::Win32UdpTransport;
    using RecvTransportType = dmq::transport::MulticastTransport;
#elif defined(DMQ_TRANSPORT_LINUX_UDP)
    #include "delegate-mq/port/transport/linux-udp/LinuxUdpTransport.h"
    #include "delegate-mq/port/transport/linux-udp/MulticastTransport.h"
    using SendTransportType = dmq::transport::LinuxUdpTransport;
    using RecvTransportType = dmq::transport::MulticastTransport;
#else
    #error "DmqInterop requires a supported network transport (UDP or ZeroMQ)."
#endif

using namespace dmq::transport;
using namespace dmq::util;

namespace {
    // How often the send-monitor thread runs TransportMonitor::Process(),
    // matching NetworkNode.
    constexpr auto MONITOR_PROCESS_INTERVAL = std::chrono::milliseconds(100);

    // At most one DMQ_ERR_RECEIVE report per channel in this interval; the rest
    // are counted into the next report.
    constexpr auto RECEIVE_ERROR_REPORT_INTERVAL = std::chrono::seconds(1);

    // Pause after a failed receive, so a socket that fails at once every time
    // doesn't turn the receive loop into a spin.
    constexpr auto RECEIVE_ERROR_BACKOFF = std::chrono::milliseconds(10);

    // ---- Process-wide settings and callbacks (survive Start/Stop) ----------

    /// A registered callback and the caller's context, passed back unchanged.
    template <typename Fn>
    struct Registered {
        Fn fn = nullptr;
        void* context = nullptr;
    };

    std::mutex g_cbMutex;
    std::map<uint16_t, Registered<DmqMessageCallback>> g_msgCallbacks;
    Registered<DmqStatusCallback> g_statusCallback;
    Registered<DmqErrorCallback> g_errorCallback;
    Registered<DmqLogCallback> g_logCallback;

    // The library's log handler before ours was installed (prints to stdout),
    // put back when the log callback is unregistered.
    dmq::LogHandler g_defaultLogHandler = nullptr;   // guarded by g_cbMutex

    struct ReliabilityConfig {
        bool enabled = true;
        int timeoutMs = 0;      // <= 0: library default
        int maxRetries = -1;    // < 0: library default
    };
    ReliabilityConfig g_reliability;   // guarded by g_lifecycleMutex

    /// @brief Thread-safe helper to invoke the user's error callback.
    /// @details Copies the callback pointer under lock and calls it outside,
    /// so the callback may re-register itself without deadlocking.
    void RaiseError(DmqErrorCode code, uint16_t remoteId, const std::string& msg) {
        Registered<DmqErrorCallback> cb;
        {
            std::lock_guard<std::mutex> lock(g_cbMutex);
            cb = g_errorCallback;
        }
        if (cb.fn) {
            cb.fn(cb.context, static_cast<int>(code), remoteId, msg.c_str());
        } else {
            std::cerr << "DmqInterop Error " << static_cast<int>(code) << " (no callback): " << msg << std::endl;
        }
    }

    void RaiseStatus(uint16_t remoteId, uint16_t seqNum, DmqSendStatus status) {
        Registered<DmqStatusCallback> cb;
        {
            std::lock_guard<std::mutex> lock(g_cbMutex);
            cb = g_statusCallback;
        }
        if (cb.fn) {
            cb.fn(cb.context, remoteId, seqNum, static_cast<int>(status));
        }
    }

    /// @brief dmq::SetErrorHandler() hook: the library's recoverable errors, as
    /// DMQ_ERR_LIBRARY. Runs on the thread that hit the error, outside the
    /// library's locks.
    void OnLibraryError(const dmq::ErrorEvent& e) {
        // Already reported through their own path: CAP_EXCEEDED and
        // PENDING_EXCEEDED as error codes, DELIVERY_FAILED as a status
        if (e.source == dmq::ErrorSource::RELIABILITY &&
            (e.code == static_cast<int>(dmq::ReliabilityError::CAP_EXCEEDED) ||
             e.code == static_cast<int>(dmq::ReliabilityError::PENDING_EXCEEDED) ||
             e.code == static_cast<int>(dmq::ReliabilityError::DELIVERY_FAILED)))
            return;

        std::ostringstream ss;
        ss << dmq::ErrorSourceName(e.source) << " code=" << e.code << " aux=" << e.aux
           << " seq=" << e.seq << " name=" << (e.name ? e.name : "");
        RaiseError(DMQ_ERR_LIBRARY, e.id, ss.str());
    }

    /// @brief dmq::SetLogHandler() hook, installed while a log callback is registered.
    void OnLibraryLog(dmq::LogLevel level, const char* tag, const char* msg) {
        Registered<DmqLogCallback> cb;
        {
            std::lock_guard<std::mutex> lock(g_cbMutex);
            cb = g_logCallback;
        }
        if (cb.fn)
            cb.fn(cb.context, static_cast<int>(level), tag ? tag : "", msg ? msg : "");
    }

    /// Installs the error hook when the DLL loads, so errors raised during
    /// Start() reach the caller too. The DLL has its own copy of the library,
    /// so this doesn't touch a host application's handler.
    struct InstallErrorHook {
        InstallErrorHook() { dmq::SetErrorHandler(&OnLibraryError); }
    } g_installErrorHook;

    /// @brief Rate-limits DMQ_ERR_RECEIVE for one channel (one thread only).
    class ReceiveErrorReporter {
    public:
        explicit ReceiveErrorReporter(const char* channel) : m_channel(channel) {}

        void Report(int rc) {
            const auto now = dmq::Clock::now();
            if (m_reported && now - m_lastReport < RECEIVE_ERROR_REPORT_INTERVAL) {
                m_suppressed++;
                return;
            }
            std::string msg = std::string(m_channel) + ": incoming frame rejected or receive failed (rc="
                + std::to_string(rc) + ")";
            if (m_suppressed > 0)
                msg += "; " + std::to_string(m_suppressed) + " more since the last report";
            m_suppressed = 0;
            m_lastReport = now;
            m_reported = true;
            RaiseError(DMQ_ERR_RECEIVE, 0, msg);
        }

    private:
        const char* m_channel;
        bool m_reported = false;
        dmq::TimePoint m_lastReport{};
        uint32_t m_suppressed = 0;
    };

    /// @brief Native transports, reliability stack and background threads for one
    /// Start()/Stop() session.
    struct InteropState {
        NetworkContext netContext;
        std::unique_ptr<RecvTransportType> recvTransport;
        std::unique_ptr<SendTransportType> sendTransport;

        // Reliability stack (null when reliability is disabled). Declared after the
        // transports so it is destroyed before them.
        std::unique_ptr<TransportMonitor> monitor;
        std::unique_ptr<RetryMonitor> retry;
        std::unique_ptr<ReliableTransport> reliableTransport;
        dmq::ScopedConnection statusConn;
        dmq::ScopedConnection deliveryFailedConn;
        dmq::ScopedConnection capConn;
        dmq::ScopedConnection pendingConn;

        std::thread recvThread;
        std::thread sendMonitorThread;
        std::atomic<bool> running{false};
        std::atomic<uint16_t> nextSeqNum{1};

        // Drops a retried message whose original was delivered (its ACK was
        // lost). Used only by RecvLoop().
        dmq::util::DuplicateFilter dupFilter;

        // Sends hold it shared for their whole call; Stop() takes it exclusively,
        // so no send is half done when Stop() reports what is still pending.
        std::shared_mutex sendGate;

        // Reliable messages sent and not yet ACKed or failed: seq -> remote ID.
        // Whatever is left at Stop() is reported as DELIVERY_FAILED.
        std::mutex unackedMutex;
        std::map<uint16_t, uint16_t> unacked;

        ~InteropState() {
            Stop();
        }

        /// @brief True on one of this session's own threads (inside a callback).
        bool IsOwnThread() const {
            const auto self = std::this_thread::get_id();
            return self == recvThread.get_id() || self == sendMonitorThread.get_id();
        }

        /// @brief Shuts down threads and transports, then reports each message
        /// still awaiting an ACK as DELIVERY_FAILED.
        /// @details Waits for sends in progress, stops the send-monitor thread so no
        /// retries or status callbacks race with closing the sockets, then closes the
        /// transports to unblock the recv thread's receive.
        void Stop() {
            if (!running.exchange(false))
                return;
            {
                std::unique_lock<std::shared_mutex> gate(sendGate);
            }
            if (sendMonitorThread.joinable()) sendMonitorThread.join();
            statusConn.Disconnect();
            deliveryFailedConn.Disconnect();
            capConn.Disconnect();
            pendingConn.Disconnect();
            if (recvTransport) recvTransport->Close();
            if (sendTransport) sendTransport->Close();
            if (recvThread.joinable()) recvThread.join();

            std::map<uint16_t, uint16_t> abandoned;
            {
                std::lock_guard<std::mutex> lock(unackedMutex);
                abandoned.swap(unacked);
            }
            for (const auto& [seq, id] : abandoned)
                RaiseStatus(id, seq, DMQ_STATUS_DELIVERY_FAILED);
        }

        /// @brief TransportMonitor::OnSendStatus: an ACK (final) or a timeout.
        void OnSendStatus(dmq::DelegateRemoteId id, uint16_t seq, TransportMonitor::Status status) {
            if (status == TransportMonitor::Status::SUCCESS) {
                Settle(seq);
                RaiseStatus(id, seq, DMQ_STATUS_ACKED);
            } else {
                RaiseStatus(id, seq, DMQ_STATUS_TIMEOUT);
            }
        }

        /// @brief RetryMonitor::OnDeliveryFailed: abandoned (final).
        void OnDeliveryFailed(dmq::DelegateRemoteId id, uint16_t seq) {
            Settle(seq);
            RaiseStatus(id, seq, DMQ_STATUS_DELIVERY_FAILED);
        }

        void OnCapExceeded(size_t count) {
            RaiseError(DMQ_ERR_CAP_EXCEEDED, 0, "Unacknowledged message limit reached ("
                + std::to_string(count) + " pending); send rejected");
        }

        void OnPendingExceeded(size_t remaining) {
            RaiseError(DMQ_ERR_PENDING_EXCEEDED, 0, "Timed-out messages accumulating ("
                + std::to_string(remaining) + " still expired after one pass)");
        }

        /// @brief A message got its final status: stop tracking it.
        void Settle(uint16_t seq) {
            std::lock_guard<std::mutex> lock(unackedMutex);
            unacked.erase(seq);
        }

        int Send(uint16_t remoteId, const uint8_t* data, uint32_t len, uint16_t* seqNum);
        void RecvLoop();
        void SendMonitorLoop();
    };

    // Current session. Swapped under g_stateMutex; Send() takes a reference so a
    // concurrent Stop() can't destroy the state out from under it.
    std::shared_ptr<InteropState> g_state;
    std::mutex g_stateMutex;

    // Serializes Start(), Stop() and SetReliability().
    std::mutex g_lifecycleMutex;

    std::shared_ptr<InteropState> GetState() {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        return g_state;
    }

    int InteropState::Send(uint16_t remoteId, const uint8_t* data, uint32_t len, uint16_t* seqNum) {
        std::shared_lock<std::shared_mutex> gate(sendGate);
        if (!running) return -1;

        dmq::ByteWriter os;
        os.write((const char*)data, len);

        DmqHeader header;
        header.SetId(remoteId);
        const uint16_t seq = nextSeqNum++;
        header.SetSeqNum(seq);
        if (seqNum) *seqNum = seq;

        if (!reliableTransport)
            return sendTransport->Send(os, header);

        // Tracked before the send, so an ACK or failure reported during it finds the
        // entry. A seq still in flight (16-bit wrap) isn't tracked twice: the library
        // rejects that send (DMQ_ERR_LIBRARY, SEQ_COLLISION).
        bool tracked = false;
        {
            std::lock_guard<std::mutex> lock(unackedMutex);
            tracked = unacked.emplace(seq, remoteId).second;
        }

        // RetryMonitor tracks the message and reports its outcome (including an
        // immediate failure) through the status callback.
        const int rc = reliableTransport->Send(os, header);
        if (rc != 0 && tracked)
            Settle(seq);    // Failed at once: reported as DELIVERY_FAILED, or rejected
        return rc;
    }

    /// @brief Receives incoming data and dispatches it to registered callbacks.
    void InteropState::RecvLoop() {
        ReceiveErrorReporter errors("recv channel");
        while (running) {
            try {
                dmq::ByteReader is;
                DmqHeader header;

                // Receive blocks up to the transport's receive timeout
                const int rc = recvTransport->Receive(is, header);
                if (rc == 0) {
                    // ACKs are consumed by the transport (TransportMonitor::Remove)
                    if (header.GetId() != dmq::ACK_REMOTE_ID) {
                        std::string payload(is.data(), is.size());
                        Registered<DmqMessageCallback> cb;
                        {
                            std::lock_guard<std::mutex> lock(g_cbMutex);
                            auto it = g_msgCallbacks.find(header.GetId());
                            if (it != g_msgCallbacks.end()) {
                                cb = it->second;
                            }
                        }
                        // A retry of a message already delivered: the callback doesn't
                        // get it twice. Only for an id with a callback, as the C++
                        // receivers do. (ZeroMQ builds ACK it again; the UDP multicast
                        // receive channel never ACKs.)
                        dmq::util::DuplicateFilter::Result seen;
                        if (cb.fn) {
                            seen = dupFilter.Check(header.GetNodeId(), header.GetId(),
                                                    header.GetSeqNum(), dmq::Clock::now());
                            // WRN: a restarted sender's real message, or one from a second
                            // sender left at node ID 0, is dropped the same way as a retry
                            if (seen.duplicate)
                                DMQ_LOG_WRN("DmqInterop", "Duplicate dropped: id=%u seq=%u node=%u%s",
                                            static_cast<unsigned>(header.GetId()), static_cast<unsigned>(header.GetSeqNum()),
                                            static_cast<unsigned>(header.GetNodeId()),
                                            header.GetNodeId() == 0 ? " (node ID 0: give each sender a unique node ID)" : "");
                        }
                        if (cb.fn && !seen.duplicate) {
                            cb.fn(cb.context, header.GetId(), (const uint8_t*)payload.data(), (uint32_t)payload.size());
                        }
                        // A live history was dropped to make room (DMQ_SEQ_HISTORY_MAX_KEYS):
                        // a retry on it can now be delivered twice. Reaches the error
                        // callback as DMQ_ERR_LIBRARY. After the message callback: the
                        // error callback may unregister it and free its context.
                        if (seen.evicted)
                            dmq::ReportError(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_CAPACITY_EXCEEDED),
                                             header.GetNodeId(), header.GetId(), header.GetSeqNum());
                    }
                } else if (rc < 0 && running) {
                    // RECEIVE_NO_DATA (> 0) is an idle timeout, not an error. After
                    // Stop() closes the socket, a failed receive is expected.
                    errors.Report(rc);
                    std::this_thread::sleep_for(RECEIVE_ERROR_BACKOFF);
                }
            } catch (const std::exception& e) {
                RaiseError(DMQ_ERR_EXCEPTION, 0, std::string("Exception in receive loop: ") + e.what());
                // Prevent tight-looping on persistent errors
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            } catch (...) {
                RaiseError(DMQ_ERR_EXCEPTION, 0, "Unknown exception in receive loop");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }

    /// @brief Drains ACKs and drives timeouts/retries for outgoing messages.
    /// @details Peers send ACKs to the source address they received from -- the
    /// send socket's OS-assigned port -- so for UDP this thread reads that socket;
    /// Receive() calls TransportMonitor::Remove() on each ACK. Process() then fires
    /// timeouts, which RetryMonitor turns into resends or a final delivery failure.
    void InteropState::SendMonitorLoop() {
        ReceiveErrorReporter errors("send channel (ACKs)");
        auto lastProcess = dmq::Clock::now();
        while (running) {
            try {
#if !defined(DMQ_TRANSPORT_ZEROMQ)
                // Short recv timeout on the send socket (2 ms) keeps this loop responsive.
                // ZeroMQ PUB sockets can't receive; there ACKs arrive on the recv socket.
                for (int i = 0; i < 16; ++i) {
                    DmqHeader ackHeader;
                    dmq::ByteReader ackStream;
                    const int rc = sendTransport->Receive(ackStream, ackHeader);
                    if (rc < 0 && running)
                        errors.Report(rc);
                    if (rc != 0) break;
                }
#endif
                // Paces the loop when Receive() returns at once instead of waiting its
                // timeout -- e.g. on Windows, before the first send binds the socket.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));

                auto now = dmq::Clock::now();
                if (now - lastProcess >= MONITOR_PROCESS_INTERVAL) {
                    monitor->Process();
                    lastProcess = now;
                }
            } catch (const std::exception& e) {
                RaiseError(DMQ_ERR_EXCEPTION, 0, std::string("Exception in send-monitor loop: ") + e.what());
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            } catch (...) {
                RaiseError(DMQ_ERR_EXCEPTION, 0, "Unknown exception in send-monitor loop");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }
}

// Provide implementation for the library's fault and watchdog handlers.
// Since we filtered out Fault.cpp, we must provide these to avoid linker errors.
namespace dmq::util {
    DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) {
        std::stringstream ss;
        ss << "DelegateMQ Fault at " << file << ":" << line;
        RaiseError(DMQ_ERR_FAULT, 0, ss.str());
        std::cerr << ss.str() << std::endl;
        abort();
    }
}

extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) {
    dmq::util::FaultHandler(file, line);
}

extern "C" DMQ_NORETURN void WatchdogHandler(const char* threadName) {
    std::stringstream ss;
    ss << "DelegateMQ Watchdog Expired: " << threadName;
    RaiseError(DMQ_ERR_WATCHDOG, 0, ss.str());
    std::cerr << ss.str() << std::endl;
    abort();
}

extern "C" {
    int DMQ_CALL DmqInterop_SetReliability(int enabled, int timeoutMs, int maxRetries) {
        std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
        if (GetState()) return -1;
        g_reliability.enabled = enabled != 0;
        g_reliability.timeoutMs = timeoutMs;
        g_reliability.maxRetries = maxRetries;
        return 0;
    }

    int DMQ_CALL DmqInterop_SetNodeId(uint8_t nodeId) {
        std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
        if (GetState()) return -1;
        dmq::transport::DmqHeader::SetLocalNodeId(nodeId);
        return 0;
    }

    /// @brief Initialize and start the transport system and background threads.
    /// @return 0 on success, -1 on failure (e.g. already started or bind error).
    int DMQ_CALL DmqInterop_Start(const char* remoteHost, int recvPort, int sendPort, const char* multicastGroup) {
        std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
        if (GetState()) return -1;

        try {
            auto state = std::make_shared<InteropState>();
            state->recvTransport = std::make_unique<RecvTransportType>();
            state->sendTransport = std::make_unique<SendTransportType>();

#if defined(DMQ_TRANSPORT_ZEROMQ)
            // ZeroMQ expects a full address string. Client side connects both:
            // SUB to listen, PUB to send.
            std::string recvAddr = "tcp://" + std::string(remoteHost) + ":" + std::to_string(recvPort);
            std::string sendAddr = "tcp://" + std::string(remoteHost) + ":" + std::to_string(sendPort);
            if (state->recvTransport->Create(RecvTransportType::Type::SUB, recvAddr.c_str()) != 0) {
                RaiseError(DMQ_ERR_TRANSPORT, 0, "Failed to create recv transport for " + recvAddr);
                return -1;
            }
            if (state->sendTransport->Create(SendTransportType::Type::PUB, sendAddr.c_str()) != 0) {
                RaiseError(DMQ_ERR_TRANSPORT, 0, "Failed to create send transport for " + sendAddr);
                return -1;
            }
#else
            // Recv joins the multicast group on recvPort so any number of clients can
            // receive the same stream concurrently. Send stays a unicast socket back to
            // the single remote peer (e.g. commands to a server), which needs no fan-out.
            std::string localIP = NetworkContext::GetLocalAddress();
            if (state->recvTransport->Create(RecvTransportType::Type::SUB, multicastGroup, static_cast<uint16_t>(recvPort), localIP.c_str()) != 0) {
                RaiseError(DMQ_ERR_TRANSPORT, 0, "Failed to join multicast group " + std::string(multicastGroup)
                    + " on port " + std::to_string(recvPort));
                return -1;
            }
            if (state->sendTransport->Create(SendTransportType::Type::PUB, remoteHost, static_cast<uint16_t>(sendPort)) != 0) {
                RaiseError(DMQ_ERR_TRANSPORT, 0, "Failed to create send transport to " + std::string(remoteHost)
                    + ":" + std::to_string(sendPort));
                return -1;
            }
#endif

            if (g_reliability.enabled) {
                state->monitor = g_reliability.timeoutMs > 0
                    ? std::make_unique<TransportMonitor>(std::chrono::milliseconds(g_reliability.timeoutMs))
                    : std::make_unique<TransportMonitor>();

                // Connect before RetryMonitor does (it connects in its constructor), so
                // a timeout is reported before the retry or DELIVERY_FAILED it causes.
                state->statusConn = state->monitor->OnSendStatus.Connect(
                    dmq::MakeDelegate(state.get(), &InteropState::OnSendStatus));

                state->retry = std::make_unique<RetryMonitor>(*state->sendTransport, *state->monitor,
                    g_reliability.maxRetries >= 0 ? g_reliability.maxRetries : dmq::RETRY_MONITOR_MAX_RETRIES);
                state->reliableTransport = std::make_unique<ReliableTransport>(*state->sendTransport, *state->retry);

#if defined(DMQ_TRANSPORT_ZEROMQ)
                // ACKs for our sends arrive on the SUB socket; ACKs for received data
                // go out through the PUB socket.
                state->recvTransport->SetTransportMonitor(state->monitor.get());
                state->recvTransport->SetSendTransport(state->sendTransport.get());
#else
                // ACKs come back to the send socket's source port (drained by SendMonitorLoop).
                state->sendTransport->SetTransportMonitor(state->monitor.get());
#endif

                state->deliveryFailedConn = state->retry->OnDeliveryFailed.Connect(
                    dmq::MakeDelegate(state.get(), &InteropState::OnDeliveryFailed));
                state->capConn = state->monitor->OnCapExceeded.Connect(
                    dmq::MakeDelegate(state.get(), &InteropState::OnCapExceeded));
                state->pendingConn = state->monitor->OnPendingExceeded.Connect(
                    dmq::MakeDelegate(state.get(), &InteropState::OnPendingExceeded));
            }

            state->running = true;
            state->recvThread = std::thread(&InteropState::RecvLoop, state.get());
            if (state->monitor)
                state->sendMonitorThread = std::thread(&InteropState::SendMonitorLoop, state.get());

            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_state = std::move(state);
            return 0;
        } catch (const std::exception& e) {
            RaiseError(DMQ_ERR_EXCEPTION, 0, std::string("Exception in DmqInterop_Start: ") + e.what());
            return -1;
        } catch (...) {
            RaiseError(DMQ_ERR_EXCEPTION, 0, "Unknown exception in DmqInterop_Start");
            return -1;
        }
    }

    void DMQ_CALL DmqInterop_RegisterCallback(uint16_t remoteId, DmqMessageCallback cb, void* context) {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        if (cb)
            g_msgCallbacks[remoteId] = { cb, context };
        else
            g_msgCallbacks.erase(remoteId);
    }

    void DMQ_CALL DmqInterop_RegisterStatusCallback(DmqStatusCallback cb, void* context) {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        g_statusCallback = { cb, context };
    }

    void DMQ_CALL DmqInterop_RegisterErrorCallback(DmqErrorCallback cb, void* context) {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        g_errorCallback = { cb, context };
    }

    void DMQ_CALL DmqInterop_RegisterLogCallback(DmqLogCallback cb, void* context) {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        if (dmq::GetLogHandler() != &OnLibraryLog)
            g_defaultLogHandler = dmq::GetLogHandler();
        g_logCallback = { cb, context };
        dmq::SetLogHandler(cb ? &OnLibraryLog : g_defaultLogHandler);
    }

    int DMQ_CALL DmqInterop_Send(uint16_t remoteId, const uint8_t* data, uint32_t len, uint16_t* seqNum) {
        auto state = GetState();
        if (!state) return -1;

        try {
            return state->Send(remoteId, data, len, seqNum);
        } catch (const std::exception& e) {
            RaiseError(DMQ_ERR_EXCEPTION, remoteId, std::string("Exception in DmqInterop_Send: ") + e.what());
            return -1;
        } catch (...) {
            RaiseError(DMQ_ERR_EXCEPTION, remoteId, "Unknown exception in DmqInterop_Send");
            return -1;
        }
    }

    void DMQ_CALL DmqInterop_Stop() {
        // From a callback, Stop() would wait for the thread it runs on
        if (auto current = GetState(); current && current->IsOwnThread()) {
            RaiseError(DMQ_ERR_EXCEPTION, 0, "DmqInterop_Stop() called from a DmqInterop callback: ignored "
                "(it would wait for its own thread); call it from an application thread");
            return;
        }

        try {
            std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
            std::shared_ptr<InteropState> state;
            {
                std::lock_guard<std::mutex> lock(g_stateMutex);
                state = std::move(g_state);
            }
            // Outside g_stateMutex, so a callback calling DmqInterop_Send while the
            // threads are being joined can't deadlock.
            if (state) state->Stop();
        } catch (const std::exception& e) {
            RaiseError(DMQ_ERR_EXCEPTION, 0, std::string("Exception in DmqInterop_Stop: ") + e.what());
        } catch (...) {
            RaiseError(DMQ_ERR_EXCEPTION, 0, "Unknown exception in DmqInterop_Stop");
        }
    }
}
