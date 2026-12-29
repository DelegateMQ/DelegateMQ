#ifndef PUMPTRON_LINK_ERROR_REPORTER_H
#define PUMPTRON_LINK_ERROR_REPORTER_H

#include <type_traits>
#include "delegate-mq/DelegateMQ.h"
#include "pump/PumpController.h"
#include "util/Constants.h"
#include <atomic>
#include <cstdio>

namespace pumptron {
namespace pump {

namespace detail {
// The link's up/down signal: NetworkNode::OnPeerStateChanged or
// LinkNode::OnLinkStateChanged (same signature)
template <typename L, typename = void>
struct HasPeerState : std::false_type {};
template <typename L>
struct HasPeerState<L, std::void_t<decltype(std::declval<L&>().OnPeerStateChanged)>> : std::true_type {};
template <typename L, typename = void>
struct HasLinkState : std::false_type {};
template <typename L>
struct HasLinkState<L, std::void_t<decltype(std::declval<L&>().OnLinkStateChanged)>> : std::true_type {};
} // namespace detail

/// @brief Routes every DelegateMQ error/status channel on the controller to
///        PumpController.
///
/// Used by every controller platform (simulator, STM32F4, ESP32-S3, H755 CM4),
/// so UDP, serial, and shared-memory links report errors identically:
/// - dmq::SetErrorHandler()         -> logs every non-ISR DelegateMQ error
///                                     (REMOTE and REPORTER rate-limited) and
///                                     escalates TRANSPORT/REMOTE/SERVICE/THREAD
///                                     errors to LINK_DEGRADED
/// - DataBus::SubscribeError        -> LINK_DEGRADED (covers inbound & outbound)
/// - DataBus::SubscribeUnhandled    -> log only (a wiring bug, not a link fault)
/// - link OnDeliveryFailed          -> LINK_DEGRADED, and a status/alarm resync
///                                     if the abandoned message was status or alarm
/// - link OnPeerCapExceeded /
///   OnPeerPendingExceeded          -> LINK_DEGRADED
/// - link OnDuplicateDropped        -> log warning (retry or restarted peer)
/// - send-queue drops (LinkNode)    -> LINK_DEGRADED, via WatchSendDropped()
/// - link up/down (OnPeerStateChanged /
///   OnLinkStateChanged)            -> log only: the link's SetHeartbeat() must be
///                                     on. The pump's safe stop on a lost GUI stays
///                                     with the GUI heartbeat (GUI_LINK_LOST).
///
/// Owns the connections: keep it alive as long as the link.
class LinkErrorReporter {
public:
    template <typename Link>
    LinkErrorReporter(Link& link, PumpController& pump) : m_pump(pump)
    {
        Active().store(this, std::memory_order_release);
        dmq::SetErrorHandler(&LinkErrorReporter::OnDmqError);

        m_busErrorConn = dmq::databus::DataBus::SubscribeError(
            dmq::MakeDelegate(this, &LinkErrorReporter::OnBusError));
        m_unhandledConn = dmq::databus::DataBus::SubscribeUnhandled(
            dmq::MakeDelegate(this, &LinkErrorReporter::OnUnhandled));
        m_deliveryConn = link.OnDeliveryFailed.Connect(
            dmq::MakeDelegate(this, &LinkErrorReporter::OnDeliveryFailed));
        m_capConn = link.OnPeerCapExceeded.Connect(
            dmq::MakeDelegate(this, &LinkErrorReporter::OnCapExceeded));
        m_pendingConn = link.OnPeerPendingExceeded.Connect(
            dmq::MakeDelegate(this, &LinkErrorReporter::OnPendingExceeded));
        m_dupConn = link.OnDuplicateDropped.Connect(
            dmq::MakeDelegate(this, &LinkErrorReporter::OnDuplicateDropped));
        if constexpr (detail::HasPeerState<Link>::value)
            m_stateConn = link.OnPeerStateChanged.Connect(
                dmq::MakeDelegate(this, &LinkErrorReporter::OnLinkState));
        else if constexpr (detail::HasLinkState<Link>::value)
            m_stateConn = link.OnLinkStateChanged.Connect(
                dmq::MakeDelegate(this, &LinkErrorReporter::OnLinkState));
    }

    ~LinkErrorReporter()
    {
        if (Active().load(std::memory_order_acquire) == this) {
            dmq::SetErrorHandler(nullptr);
            Active().store(nullptr, std::memory_order_release);
        }
    }

    /// LinkNode only: frames dropped because its send queue was full.
    void WatchSendDropped(dmq::Signal<void(size_t)>& onSendDropped)
    {
        m_droppedConn = onSendDropped.Connect(
            dmq::MakeDelegate(this, &LinkErrorReporter::OnSendDropped));
    }

    LinkErrorReporter(const LinkErrorReporter&) = delete;
    LinkErrorReporter& operator=(const LinkErrorReporter&) = delete;

private:
    static std::atomic<LinkErrorReporter*>& Active()
    {
        static std::atomic<LinkErrorReporter*> s_active{ nullptr };
        return s_active;
    }

    static std::atomic<uint32_t>& RemoteErrors()
    {
        static std::atomic<uint32_t> s_count{ 0 };
        return s_count;
    }

    static void OnDmqError(const dmq::ErrorEvent& e)
    {
        if (e.source == dmq::ErrorSource::TIMER &&
            e.code == static_cast<int>(dmq::TimerError::FELL_BEHIND) &&
            e.aux != 1 && (e.aux % 100) != 0)
            return;

        // A diagnostic reporter (dmq-spy, dmq-monitor) that can't send: aux
        // is its drop count. Log the first and every 100th only: the log line
        // itself goes to dmq-spy through the same reporter (SpyLogSink), so
        // logging each one would feed the failure back into itself. Not a
        // link error: the tools are off the control path.
        if (e.source == dmq::ErrorSource::REPORTER) {
            if (e.aux == 1 || (e.aux % 100) == 0)
                DMQ_LOG_ERR("DmqErr", "REPORTER code=%d, %d messages dropped so far", e.code, e.aux);
            return;
        }

        // With no network every send fails (telemetry, heartbeats): count
        // them all as link errors, but log the first and every 100th
        if (e.source == dmq::ErrorSource::REMOTE) {
            const uint32_t n = RemoteErrors().fetch_add(1, std::memory_order_relaxed) + 1;
            if (n == 1 || (n % 100) == 0)
                DMQ_LOG_ERR("DmqErr", "REMOTE code=%d id=%u (%lu so far)", e.code,
                            static_cast<unsigned>(e.id), static_cast<unsigned long>(n));
            if (auto* self = Active().load(std::memory_order_acquire))
                self->m_pump.ReportLinkError("REMOTE");
            return;
        }

        DMQ_LOG_ERR("DmqErr", "%s code=%d aux=%d id=%u seq=%u name=%s",
                    dmq::ErrorSourceName(e.source), e.code, e.aux,
                    static_cast<unsigned>(e.id), static_cast<unsigned>(e.seq),
                    e.name ? e.name : "");

        // Escalate transport/remote/service/thread failures not already covered
        // by DataBus::SubscribeError or link reliability signals.
        if (e.source == dmq::ErrorSource::TRANSPORT ||
            e.source == dmq::ErrorSource::SERVICE ||
            e.source == dmq::ErrorSource::THREAD) {
            if (auto* self = Active().load(std::memory_order_acquire))
                self->m_pump.ReportLinkError(dmq::ErrorSourceName(e.source));
        }
    }

    void OnBusError(const dmq::xstring& topic, dmq::DelegateError error)
    {
        DMQ_LOG_ERR("Link", "DataBus error topic=%s error=%d", topic.c_str(), static_cast<int>(error));
        m_pump.ReportLinkError("DataBus error");
    }

    void OnUnhandled(const dmq::xstring& topic)
    {
        DMQ_LOG_WRN("Link", "published with no subscriber: %s", topic.c_str());
    }

    void OnDeliveryFailed(const dmq::xstring& peer, dmq::DelegateRemoteId id, uint16_t seq)
    {
        DMQ_LOG_WRN("Link", "delivery to %s failed (id=%u seq=%u)", peer.c_str(), id, seq);
        m_pump.ReportLinkError("delivery failed");
        if (id == RID_STATUS || id == RID_ALARM)
            m_pump.RequestResync();
    }

    void OnDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seq, uint8_t nodeId)
    {
        DMQ_LOG_WRN("Link", "duplicate dropped (id=%u seq=%u node=%u)",
                    static_cast<unsigned>(id), static_cast<unsigned>(seq), static_cast<unsigned>(nodeId));
    }

    void OnLinkState(const dmq::xstring& peer, bool up)
    {
        if (up)
            DMQ_LOG_INF("Link", "link to %s up", peer.c_str());
        else
            DMQ_LOG_WRN("Link", "link to %s DOWN (no heartbeat ACK)", peer.c_str());
    }

    void OnCapExceeded(const dmq::xstring&, size_t)       { m_pump.ReportLinkError("unacked-message cap exceeded"); }
    void OnPendingExceeded(const dmq::xstring&, size_t)   { m_pump.ReportLinkError("retry backlog not draining"); }
    void OnSendDropped(size_t)                             { m_pump.ReportLinkError("send queue full, frame dropped"); }

    PumpController& m_pump;
    dmq::ScopedConnection m_busErrorConn;
    dmq::ScopedConnection m_unhandledConn;
    dmq::ScopedConnection m_deliveryConn;
    dmq::ScopedConnection m_capConn;
    dmq::ScopedConnection m_pendingConn;
    dmq::ScopedConnection m_dupConn;
    dmq::ScopedConnection m_droppedConn;
    dmq::ScopedConnection m_stateConn;
};

} // namespace pump
} // namespace pumptron

#endif
