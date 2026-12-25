#ifndef DMQ_DATABUS_H
#define DMQ_DATABUS_H

/// @file DataBus.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Publish/subscribe message bus built on top of DelegateMQ's Signal
/// and remote delegate infrastructure. Routes typed topics to local
/// subscribers and, via Participant, to remote nodes.
///
/// @details
/// `DataBus` is a process-wide singleton: components publish and subscribe by
/// topic string rather than holding direct references to each other. A topic's
/// C++ type is fixed by its first use and enforced afterward (see
/// `DataBus::SubscribeError`'s `ERR_TYPE_MISMATCH`).
///
/// @code
///   auto conn = dmq::databus::DataBus::Subscribe<TemperatureMsg>(
///       "sensor/temperature",
///       [](const TemperatureMsg& msg) { /* handle it */ });
///
///   dmq::databus::DataBus::Publish("sensor/temperature", msg);
/// @endcode
///
/// To span multiple processes/machines, see `NetworkNode` (this directory)
/// or manually wire a `Participant` — either way, see `docs/DATABUS.md` for
/// the full guide and `extras/databus/README.md` for a quickstart.

#include "delegate-mq/delegate/Signal.h"
#include "delegate-mq/delegate/DelegateRemote.h"
#include "delegate-mq/delegate/DelegateAsync.h"
#include "delegate-mq/delegate/IThread.h"
#include "delegate-mq/delegate/DelegateOpt.h"
#include "Participant.h"
#include "DataBusQos.h"
#include "SpyPacket.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#if !defined(DMQ_THREAD_NONE)
    #include "delegate-mq/extras/util/LatestDelegate.h"
#endif

#include <string>
#include <memory>
#include <array>
#include <cstdint>
#include <functional>
#include <atomic>
#include <type_traits>
#include <optional>
#include <new>

namespace dmq::databus {

namespace detail {
    // Helper class to implement QoS rate limiting without lambda captures.
    template <typename T>
    class RateLimiter {
        XALLOCATOR
    public:
        RateLimiter(dmq::UnicastDelegate<void(const T&)> func, uint32_t minSepRep)
            : m_func(std::move(func)), m_minSepRep(minSepRep), m_lastDeliveryRep(0) {}

        /// @note Load and store, not a read-modify-write (none in code built
        /// for every port): two publishers on different threads may both get
        /// through one window. A subscriber with a thread sees one caller.
        void Invoke(const T& data) {
            auto nowRep = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(dmq::Clock::now().time_since_epoch()).count());
            auto lastRep = m_lastDeliveryRep.load(std::memory_order_relaxed);
            // The first message always goes through: compared with 0, one
            // published within minSeparation of the clock's epoch (boot, on an
            // MCU) would be dropped
            if (!m_delivered.load(std::memory_order_relaxed) || nowRep - lastRep >= m_minSepRep) {
                m_lastDeliveryRep.store(nowRep, std::memory_order_relaxed);
                m_delivered.store(true, std::memory_order_relaxed);
                m_func(data);
            }
        }

        /// minSeparation in whole milliseconds, rounded up (a sub-millisecond
        /// one still limits), and 0 for a negative one
        static uint32_t ToRep(dmq::Duration minSep) {
            const auto ms = std::chrono::ceil<std::chrono::milliseconds>(minSep).count();
            if (ms <= 0) return 0u;
            // Over ~49 days: the most a 32-bit millisecond window holds
            return (static_cast<unsigned long long>(ms) > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(ms);
        }

    private:
        dmq::UnicastDelegate<void(const T&)> m_func;
        uint32_t m_minSepRep;
        std::atomic<uint32_t> m_lastDeliveryRep;
        std::atomic<bool> m_delivered{ false };
    };

    // Helper class to implement QoS filtering without heavy lambda captures.
    template <typename T>
    class Filter {
        XALLOCATOR
    public:
        Filter(dmq::UnicastDelegate<void(const T&)> func, dmq::UnicastDelegate<bool(const T&)> predicate)
            : m_func(std::move(func)), m_predicate(std::move(predicate)) {}

        void Invoke(const T& data) {
            if (m_predicate(data)) {
                m_func(data);
            }
        }

    private:
        dmq::UnicastDelegate<void(const T&)> m_func;
        dmq::UnicastDelegate<bool(const T&)> m_predicate;
    };

    // Holds an async subscriber's delegate for the life of its subscription.
    //
    // An async subscription is connected as a DelegateMemberAsync holding a
    // shared_ptr to this holder. Every publish clones that delegate to queue the
    // call; the clone copies only the shared_ptr. The subscriber used to be
    // wrapped in a std::function (DelegateFunctionAsync) instead, and each clone
    // then copied the std::function. libstdc++ (and libc++) keep a callable
    // inline only if it's trivially copyable, which UnicastDelegate isn't, so on
    // GCC/Clang toolchains every publish to an async subscriber made a global
    // heap allocation outside DMQ_ALLOCATOR. MSVC kept it inline, which hid it.
    //
    // The holder is allocated once per subscription (xmake_shared). Every clone
    // runs on the subscriber's own thread, so calls through it are sequential.
    template <typename Arg>
    class AsyncSubscriber {
        XALLOCATOR
    public:
        explicit AsyncSubscriber(dmq::UnicastDelegate<void(const Arg&)> func)
            : m_func(std::move(func)) {}

        void Invoke(const Arg& data) { m_func(data); }

    private:
        dmq::UnicastDelegate<void(const Arg&)> m_func;
    };

    // Build the async delegate for a subscriber on `thread` (see AsyncSubscriber).
    template <typename Arg>
    dmq::DelegateMemberAsync<AsyncSubscriber<Arg>, void(const Arg&)>
    MakeAsyncSubscriber(dmq::UnicastDelegate<void(const Arg&)> func, dmq::IThread& thread) {
        auto holder = dmq::xmake_shared<AsyncSubscriber<Arg>>(std::move(func));
        return dmq::DelegateMemberAsync<AsyncSubscriber<Arg>, void(const Arg&)>(
            holder, &AsyncSubscriber<Arg>::Invoke, thread);
    }

}

// The DataBus is a central registry for topic-based communication.
// It allows components to publish and subscribe to data topics identified by strings.
//
// LIFETIME NOTE: This class assumes that any external ISerializer or ITransport objects 
// passed to it (e.g., via AddParticipant or RegisterSerializer) will outlive 
// the DataBus instance or its Reset() calls.
class DataBus {
public:
    /// @brief Subscribe to a topic, with optional thread dispatch and QoS.
    /// @tparam T     Message type published to this topic. Must match the type
    ///               used by every other Publish/Subscribe/RegisterSerializer
    ///               call on the same topic string, or DataBus::SubscribeError
    ///               reports ERR_TYPE_MISMATCH.
    /// @tparam F     Callable type — a lambda, function pointer, member delegate,
    ///               or UnicastDelegate<void(const T&)>. Deduced from `func`.
    /// @param topic  Topic string to subscribe to.
    /// @param func   Called with each delivered T. Accepts any callable matching
    ///               void(const T&).
    /// @param thread Optional. If non-null, `func` is dispatched asynchronously
    ///               on this thread instead of firing synchronously on the
    ///               publisher's thread.
    /// @param qos    Optional quality-of-service settings (e.g. last-value
    ///               cache, rate limiting). Defaults to no special behavior.
    /// @return A ScopedConnection owning the subscription. [[nodiscard]] —
    ///         letting it go out of scope immediately unsubscribes with no
    ///         callbacks ever firing. Store it in a member variable or
    ///         container for as long as the subscription should stay active.
    /// @note Signal connection is established before LVC delivery to ensure
    /// no messages are missed.
    /// @note Unsubscribing does not wait for a delivery already in progress on
    /// a publisher's thread, and a message already queued on `thread` still
    /// runs. If `func` captures an object, guard its lifetime before destroying
    /// it right after unsubscribing (see the note in Signal.h).
    template <typename T, typename F>
    [[nodiscard]] static dmq::ScopedConnection Subscribe(const dmq::xstring& topic, F&& func, dmq::IThread* thread = nullptr, QoS qos = {}) {
        dmq::UnicastDelegate<void(const T&)> typedFunc;
        if constexpr (detail::IsDelegateOf<void(const T&), F>)
            typedFunc = std::forward<F>(func);  // pre-formed delegate — direct assignment, no std::function
        else
            typedFunc = dmq::DelegateFunction<void(const T&)>(std::forward<F>(func));  // bridge callable → const T& signature
        return GetInstance().InternalSubscribe<T>(topic, std::move(typedFunc), thread, qos);
    }

#if !defined(DMQ_THREAD_NONE)
    /// @brief Subscribe to a topic with latest-value-only (KEEP_LAST(1))
    ///        coalescing async delivery onto `thread`.
    /// @details At most one wake-up message is queued on `thread` at any time;
    ///          newer publishes overwrite any undelivered value so the subscriber
    ///          always receives the freshest snapshot without queue buildup
    ///          (including the final value after a burst stops, unlike
    ///          `QoS::minSeparation`).
    ///          Separate from `Subscribe()` so callers that do not use coalescing
    ///          incur zero `LatestDelegate` template instantiation overhead.
    /// @tparam T     Copy-constructible value message type (raw pointers are
    ///               rejected at compile time by `LatestDelegate`).
    /// @tparam F     Callable matching `void(const T&)`.
    /// @param topic  Topic string to subscribe to.
    /// @param func   Handler invoked on `thread` with the latest value.
    /// @param thread Target thread on which `func` executes.
    /// @param qos    Optional QoS (`lastValueCache` and `lifespan` supported;
    ///               `minSeparation` is mutually exclusive with coalescing and
    ///               triggers `DMQ_ASSERT_TRUE`).
    /// @return A `ScopedConnection` owning the subscription. Destroying it
    ///         unsubscribes and cancels any queued wake-up not yet started.
    /// @note `SubscribeLatest()` does not expose the per-subscription overwrite
    ///       count. To inspect `GetOverwrittenCount()`, construct a
    ///       `dmq::util::LatestDelegate<void(const T&)>` directly and connect it
    ///       to `DataBus::Subscribe<T>()` with `thread = nullptr`.
    template <typename T, typename F>
    [[nodiscard]] static dmq::ScopedConnection SubscribeLatest(const dmq::xstring& topic, F&& func, dmq::IThread& thread, QoS qos = {}) {
        dmq::UnicastDelegate<void(const T&)> typedFunc;
        if constexpr (detail::IsDelegateOf<void(const T&), F>)
            typedFunc = std::forward<F>(func);
        else
            typedFunc = dmq::DelegateFunction<void(const T&)>(std::forward<F>(func));
        return GetInstance().InternalSubscribeLatest<T>(topic, std::move(typedFunc), thread, qos);
    }
#endif

    /// @brief Subscribe to a topic, but only receive deliveries for which
    /// `predicate` returns true — messages that fail the predicate are
    /// dropped before reaching `func`, without disconnecting the subscription.
    /// @tparam T         Message type published to this topic. Must match the
    ///                   type used by every other Publish/Subscribe/
    ///                   RegisterSerializer call on the same topic string, or
    ///                   DataBus::SubscribeError reports ERR_TYPE_MISMATCH.
    /// @tparam F         Callable type for `func` — a lambda, function pointer,
    ///                   member delegate, or UnicastDelegate<void(const T&)>.
    ///                   Deduced from `func`.
    /// @tparam P         Callable type for `predicate` — a lambda, function
    ///                   pointer, member delegate, or
    ///                   UnicastDelegate<bool(const T&)>. Deduced from
    ///                   `predicate`.
    /// @param topic      Topic string to subscribe to.
    /// @param func       Called with each delivered T for which `predicate`
    ///                   returned true. Accepts any callable matching
    ///                   void(const T&).
    /// @param predicate  Evaluated for every delivery on this topic, before
    ///                   `func`. Accepts any callable matching
    ///                   bool(const T&); returning false silently skips that
    ///                   delivery.
    /// @param thread     Optional. `predicate` and `func` are evaluated
    ///                   together as one unit: with no `thread`, both run
    ///                   synchronously on the publisher's thread; with a
    ///                   `thread`, both are dispatched there together instead.
    /// @param qos        Optional quality-of-service settings (e.g. last-value
    ///                   cache, rate limiting). Defaults to no special
    ///                   behavior.
    /// @return A ScopedConnection owning the subscription. [[nodiscard]] —
    ///         letting it go out of scope immediately unsubscribes with no
    ///         callbacks ever firing. Store it in a member variable or
    ///         container for as long as the subscription should stay active.
    template <typename T, typename F, typename P>
    [[nodiscard]] static dmq::ScopedConnection SubscribeFilter(const dmq::xstring& topic, F&& func, P&& predicate, dmq::IThread* thread = nullptr, QoS qos = {}) {
        dmq::UnicastDelegate<void(const T&)> funcUD;
        if constexpr (detail::IsDelegateOf<void(const T&), F>)
            funcUD = std::forward<F>(func);
        else
            funcUD = dmq::DelegateFunction<void(const T&)>(std::forward<F>(func));

        dmq::UnicastDelegate<bool(const T&)> predUD;
        if constexpr (detail::IsDelegateOf<bool(const T&), P>)
            predUD = std::forward<P>(predicate);
        else
            predUD = dmq::DelegateFunction<bool(const T&)>(std::forward<P>(predicate));

        // Rate limit inside the filter: a message the predicate rejects isn't
        // a delivery, so it must not start a minSeparation window
        ApplyRateLimit<T>(funcUD, qos);
        qos.minSeparation.reset();
        auto filter = dmq::xmake_shared<detail::Filter<T>>(std::move(funcUD), std::move(predUD));
        // DelegateMember holds the shared_ptr strongly, so the Filter lives as long as the
        // connection. No lambda: wrapping one that captures a shared_ptr in a std::function
        // heap-allocates on GCC/Clang (not trivially copyable), see detail::AsyncSubscriber.
        return GetInstance().InternalSubscribe<T>(topic,
            dmq::DelegateMember<detail::Filter<T>, void(const T&)>(std::move(filter), &detail::Filter<T>::Invoke),
            thread, qos);
    }

    /// @brief Publish data to a topic — delivered to every local subscriber
    /// (synchronously, or asynchronously if they registered with a thread),
    /// then forwarded to any remote participants interested in this topic.
    /// @tparam T     Message type. Must match every other Publish/Subscribe/
    ///               RegisterSerializer call on this topic string.
    /// @param topic  Topic string to publish to.
    /// @param data   The message payload, copied to each subscriber/participant.
    template <typename T>
    static void Publish(const dmq::xstring& topic, const T& data) {
        GetInstance().InternalPublish<T>(topic, data, false);
    }

    /// @brief Publish data to local subscribers only — does NOT forward to
    /// remote participants.
    /// @tparam T     Message type. Must match every other Publish/Subscribe/
    ///               RegisterSerializer call on this topic string.
    /// @param topic  Topic string to publish to.
    /// @param data   The message payload, copied to each local subscriber.
    /// @note Used by AddIncomingTopic to prevent relay loops when a topic is
    /// both incoming and outgoing on the same node.
    template <typename T>
    static void PublishLocal(const dmq::xstring& topic, const T& data) {
        GetInstance().InternalPublish<T>(topic, data, true);
    }

    // Add a remote participant to the bus.
    static void AddParticipant(std::shared_ptr<Participant> participant) {
        GetInstance().InternalAddParticipant(participant);
    }

    static void RemoveParticipant(std::shared_ptr<Participant> participant) {
        GetInstance().InternalRemoveParticipant(participant);
    }

    // Register a serializer for a topic (required for remote distribution).
    // Use this overload if the serializer is a long-lived object (e.g., static or 
    // global). The DataBus does NOT take ownership: keep it alive while any
    // participant may still send the topic (a send queued on a send thread
    // uses it too).
    //
    // Registering again replaces the topic's serializer. Participant channels
    // already sending the topic switch to it on their next publish.
    template <typename T>
    static void RegisterSerializer(const dmq::xstring& topic, dmq::ISerializer<void(T)>& serializer) {
        auto shared = std::shared_ptr<void>(&serializer, [](void*) {}, ::dmq::stl_allocator<void>());
        GetInstance().InternalRegisterSerializer<T>(topic, std::move(shared));
    }

    // Register a serializer for a topic with ownership.
    // Use this overload to allow the DataBus to manage the serializer's lifetime 
    // through a shared_ptr. A replaced one (a later RegisterSerializer() for the
    // topic) lives on until no participant channel or queued send uses it.
    template <typename T>
    static void RegisterSerializer(const dmq::xstring& topic, std::shared_ptr<dmq::ISerializer<void(T)>> serializer) {
        GetInstance().InternalRegisterSerializer<T>(topic, std::static_pointer_cast<void>(serializer));
    }

    // Register an incoming remote topic and republish received data to the local bus only.
    // Uses PublishLocal — the message reaches local subscribers, the spy, and the LVC, but is
    // NOT re-forwarded to remote participants. This prevents relay loops when the same topic
    // is registered as both incoming and outgoing on the same node.
    //
    // For bridge/relay nodes that must forward incoming data to other remote participants,
    // use AddRelayTopic instead.
    template <typename T>
    static void AddIncomingTopic(const dmq::xstring& topic, dmq::DelegateRemoteId remoteId, Participant& participant, dmq::ISerializer<void(T)>& serializer) {
        participant.NameIncomingTopic(remoteId, topic);     // first, so its errors name the topic
        participant.RegisterHandler(remoteId, serializer, Republisher<T, false>{ topic });
    }

    // Register an incoming remote topic and re-publish received data to ALL local subscribers
    // AND all registered remote participants (full Publish). Use this only on bridge/relay nodes
    // where the explicit intent is to forward incoming data to other remote nodes.
    //
    // The relay forwards only to participants that already list the topic as outgoing
    // (AddRemoteTopic on the downstream participants, plus RegisterSerializer). The inbound
    // participant is NOT made outgoing for the topic, so on a duplex link (one participant
    // that both receives and is registered with AddParticipant) relayed data is not echoed
    // back out the link it arrived on.
    //
    // WARNING: Using AddRelayTopic on a node that also has the same topic as an outgoing
    // (RegisterSerializer + AddParticipant) AND receives from a node that also relays will
    // create an infinite relay loop. Use AddIncomingTopic instead for subscriber-only nodes.
    template <typename T>
    static void AddRelayTopic(const dmq::xstring& topic, dmq::DelegateRemoteId remoteId, Participant& participant, dmq::ISerializer<void(T)>& serializer) {
        participant.NameIncomingTopic(remoteId, topic);     // first, so its errors name the topic
        participant.RegisterHandler(remoteId, serializer, Republisher<T, true>{ topic });
    }

private:
    /// The incoming-topic handler of AddIncomingTopic() (relay false) and
    /// AddRelayTopic() (true): a named callable, not a capturing lambda. Bound
    /// into the channel's std::function once, at registration (RemoteChannel::Bind).
    template <typename T, bool Relay>
    struct Republisher {
        dmq::xstring topic;
        void operator()(const T& data) const {
            if constexpr (Relay)
                Publish(topic, data);
            else
                PublishLocal(topic, data);
        }
    };

public:
    // Register a stringifier for a topic to enable spying/logging.
    template <typename T, typename F>
    static void RegisterStringifier(const dmq::xstring& topic, F&& func) {
        dmq::UnicastDelegate<dmq::xstring(const T&)> ud;
        if constexpr (detail::IsDelegateOf<dmq::xstring(const T&), F>)
            ud = std::forward<F>(func);
        else
            ud = dmq::DelegateFunction<dmq::xstring(const T&)>(std::forward<F>(func));
        GetInstance().InternalRegisterStringifier<T>(topic, std::move(ud));
    }

    // Enable/Disable Last Value Cache (LVC) for a topic.
    static void LastValueCache(const dmq::xstring& topic, bool enabled) {
        GetInstance().InternalLastValueCache(topic, enabled);
    }

    // Subscribe to all bus traffic (topic and stringified value).
    // NOTE: priority is only applied when thread != nullptr; passing a non-default
    // priority without a thread is a programming error and triggers FaultHandler.
    template <typename F>
    [[nodiscard]] static dmq::ScopedConnection Monitor(F&& func, dmq::IThread* thread = nullptr, dmq::Priority priority = dmq::Priority::NORMAL) {
        DMQ_ASSERT_TRUE(thread || priority == dmq::Priority::NORMAL);

        dmq::UnicastDelegate<void(const SpyPacket&)> ud;
        if constexpr (detail::IsDelegateOf<void(const SpyPacket&), F>)
            ud = std::forward<F>(func);
        else
            ud = dmq::DelegateFunction<void(const SpyPacket&)>(std::forward<F>(func));

        DataBus& instance = GetInstance();

        // Establish connection OUTSIDE the global DataBus lock to prevent
        // lock inversion deadlocks. Signal::Connect() is already thread-safe.
        if (thread) {
            auto del = detail::MakeAsyncSubscriber<SpyPacket>(std::move(ud), *thread);  // see detail::AsyncSubscriber
            del.SetPriority(priority);
            return instance.m_monitorSignal.Connect(std::move(del));
        } else {
            return instance.m_monitorSignal.Connect(std::move(ud));
        }
    }

    /// Fired when a message is published but has no local or remote subscribers.
    template <typename F>
    [[nodiscard]] static dmq::ScopedConnection SubscribeUnhandled(F&& func) {
        dmq::UnicastDelegate<void(const dmq::xstring&)> ud;
        if constexpr (detail::IsDelegateOf<void(const dmq::xstring&), F>)
            ud = std::forward<F>(func);
        else
            ud = dmq::DelegateFunction<void(const dmq::xstring&)>(std::forward<F>(func));
        return GetInstance().m_unhandledSignal.Connect(std::move(ud));
    }

    /// Fired when a message is published but a technical error occurs (e.g. serialization failure).
    template <typename F>
    [[nodiscard]] static dmq::ScopedConnection SubscribeError(F&& func) {
        dmq::UnicastDelegate<void(const dmq::xstring&, dmq::DelegateError)> ud;
        if constexpr (detail::IsDelegateOf<void(const dmq::xstring&, dmq::DelegateError), F>)
            ud = std::forward<F>(func);
        else
            ud = dmq::DelegateFunction<void(const dmq::xstring&, dmq::DelegateError)>(std::forward<F>(func));
        return GetInstance().m_errorSignal.Connect(std::move(ud));
    }

    /// @brief Forward a receive-only Participant's errors into DataBus::SubscribeError
    /// without adding it as an outbound publish target (no MAX_PARTICIPANTS slot used,
    /// no overhead on Publish()). Follows DataBus::EnableContinuousErrors() dynamically.
    /// @note Calls `participant.EnableContinuousErrors(true)` permanently so DataBus
    /// owns the latching policy; the participant stays in continuous-error mode even
    /// after the returned connection is disconnected.
    /// @return A ScopedConnection that stops forwarding when disconnected or destroyed.
    [[nodiscard]] static dmq::ScopedConnection ForwardParticipantErrors(Participant& participant) {
        return GetInstance().InternalForwardParticipantErrors(participant);
    }

    // Reset the DataBus (mostly for testing).
    static void ResetForTesting() {
        GetInstance().InternalReset();
    }

    // Enable or disable continuous error mode (disables error latching).
    static void EnableContinuousErrors(bool enable) {
        GetInstance().InternalEnableContinuousErrors(enable);
    }

    /// Eagerly construct the DataBus singleton (called by dmq::Init()).
    static void Init() {
        (void)GetInstance();
    }

private:
    void InternalEnableContinuousErrors(bool enable) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_continuousErrors = enable;
        for (size_t i = 0; i < m_participantCount; ++i) {
            if (m_participants[i]) {
                m_participants[i]->EnableContinuousErrors(enable);
            }
        }
    }

    void InternalReportLatchedError(const dmq::xstring& topic, dmq::DelegateError error) {
        bool shouldFire = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_continuousErrors) {
                // Not latched: nothing to remember, so a stream of distinct
                // topics adds no entries
                shouldFire = true;
            } else {
                static_assert(static_cast<int>(dmq::DelegateError::ERR_NO_TARGET) < 16,
                              "error latch bits are a uint16_t");
                uint16_t bit = uint16_t(1u << static_cast<int>(error));
                // A participant's error on a remote ID with no channel names the
                // ID ("UnknownRemoteId:<id>"), which comes from the network: one
                // entry for all of them, or a sender could grow this table without
                // bound (ForwardParticipantErrors() turns the participant's own
                // latch off, so it is the only one)
                auto& bits = Participant::IsUnknownRemoteIdName(topic)
                    ? m_reportedErrors[dmq::xstring(Participant::UNKNOWN_REMOTE_ID)]
                    : m_reportedErrors[topic];
                if (!(bits & bit)) {
                    bits |= bit;
                    shouldFire = true;
                }
            }
        }
        if (shouldFire) {
            m_errorSignal(topic, error);
        }
    }

    void InternalReportError(const dmq::xstring& topic, dmq::DelegateError error) {
        m_errorSignal(topic, error);
    }

    // Report a DataBus-originated error unlatched to the global error hook, then
    // through DataBus::SubscribeError (latched unless EnableContinuousErrors(true)).
    // Called outside m_mutex.
    void ReportBusError(const dmq::xstring& topic, dmq::DelegateError error) {
        dmq::ReportError(dmq::ErrorSource::DATABUS, static_cast<int>(error), 0, 0, 0, topic.c_str());
        InternalReportLatchedError(topic, error);
    }

    dmq::ScopedConnection InternalForwardParticipantErrors(Participant& participant) {
        // Let Participant emit every error to DataBus so DataBus::InternalReportLatchedError
        // owns latching/continuous policy dynamically (including EnableContinuousErrors()
        // called after this connection is made, and ResetForTesting()).
        participant.EnableContinuousErrors(true);
        return participant.SubscribeError(
            dmq::MakeDelegate(this, &DataBus::InternalReportLatchedError));
    }

    void InternalLastValueCache(const dmq::xstring& topic, bool enabled) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_topicQos[topic].lastValueCache = enabled;
        // Publishes skip the cache while it is off, so the value it holds goes
        // stale: a subscriber after it is turned back on must not get it
        if (!enabled)
            m_lastValues.erase(topic);
    }

    friend class dmq::detail::Immortal<DataBus>;

    DataBus() = default;
    ~DataBus() = default;

    DataBus(const DataBus&) = delete;
    DataBus& operator=(const DataBus&) = delete;

    static DataBus& GetInstance() {
        // Immortal singleton: safe under gthr-single / -fno-threadsafe-statics
        // and outlives any static ScopedConnection destructors at process exit.
        static dmq::detail::Immortal<DataBus> s_instance;
        return s_instance.Get();
    }

    template <typename T>
    using SignalPtr = std::shared_ptr<dmq::Signal<void(const T&)>>;

    /// Wrap `func` in a min separation rate limiter, if `qos` asks for one.
    /// Each subscriber gets its own independent last-delivery timestamp, so
    /// different subscribers on the same topic can have different (or no) rate
    /// limits without affecting each other.
    template <typename T>
    static void ApplyRateLimit(dmq::UnicastDelegate<void(const T&)>& func, const QoS& qos) {
        if (!qos.minSeparation.has_value())
            return;
        auto limiter = dmq::xmake_shared<detail::RateLimiter<T>>(
            std::move(func), detail::RateLimiter<T>::ToRep(qos.minSeparation.value()));
        // DelegateMember holds the shared_ptr strongly (not MakeDelegate(limiter.get(), ...),
        // which would store a raw pointer), so the RateLimiter lives as long as the
        // connection. No lambda/std::function, as for the Filter above.
        func = dmq::DelegateMember<detail::RateLimiter<T>, void(const T&)>(
            std::move(limiter), &detail::RateLimiter<T>::Invoke);
    }

    template <typename T>
    [[nodiscard]] dmq::ScopedConnection InternalSubscribe(const dmq::xstring& topic, dmq::UnicastDelegate<void(const T&)> typedFunc, dmq::IThread* thread, QoS qos) {
        SignalPtr<T> signal;

        ApplyRateLimit<T>(typedFunc, qos);

        T* cachedValPtr = nullptr;
        std::optional<T> cachedVal;
        dmq::ScopedConnection conn;

        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);

            // 1. Enable LVC if requested (persists for topic lifetime until ResetForTesting)
            if (qos.lastValueCache) {
                m_topicQos[topic].lastValueCache = true;
            }

            // 2. Get or create signal with type safety check (dmq::TypeKey)
            signal = GetOrCreateSignal<T>(topic);
        }

        if (!signal) {
            // Type mismatch: report through the error signal for diagnosability,
            // then hard fault (wrong type is an invariant violation).
            ReportBusError(topic, dmq::DelegateError::ERR_TYPE_MISMATCH);
            DMQ_ASSERT();
            return {};
        }

        // 3. Establish connection OUTSIDE the lock to prevent deadlock with Timer/Signal locks.
        // NOTE: There is a theoretical race where a publish happens between releasing the
        // DataBus lock and acquiring the Signal lock. However, both use RecursiveMutex
        // and InternalPublish also snapshots signals outside its lock, so this is
        // architecturally consistent with the "lock-free dispatch" pattern used elsewhere.
        using AsyncDelType = dmq::DelegateMemberAsync<detail::AsyncSubscriber<T>, void(const T&)>;
        std::optional<AsyncDelType> asyncDel;
        if (thread) {
            // No std::function here: see detail::AsyncSubscriber.
            asyncDel.emplace(detail::MakeAsyncSubscriber<T>(std::move(typedFunc), *thread));
            conn = signal->Connect(*asyncDel);
        } else {
            conn = signal->Connect(typedFunc);
        }

        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            // 4. Prepare LVC delivery if enabled and available
            if (qos.lastValueCache) {
                auto it = m_lastValues.find(topic);
                if (it != m_lastValues.end()) {
                    // Check lifespan: skip delivery if the cached value is too old
                    bool expired = false;
                    if (qos.lifespan.has_value()) {
                        auto age = dmq::Clock::now() - it->second.timestamp;
                        expired = (age > qos.lifespan.value());
                    }
                    if (!expired) {
                        cachedVal.emplace(*std::static_pointer_cast<T>(it->second.value));
                        cachedValPtr = &cachedVal.value();
                    }
                }
            }
        }

        // 5. Dispatch LVC outside the lock to prevent deadlocks.
        // IMPORTANT: Because this happens after releasing the lock, a high-frequency
        // publisher on another thread could have already sent a new value to the
        // connected signal. The subscriber might receive the fresh value FIRST,
        // followed by this stale LVC value — a "rewind" to an older state.
        //
        // Recommended mitigation: embed a monotonic sequence number in every message
        // (see MessageBase) and reject stale arrivals in the subscriber using
        // dmq::util::MonotonicGuard::IsNewer(). This is an application-level guard
        // and is the correct fix — resolving the race inside the DataBus lock would
        // require holding the lock across the async dispatch, which deadlocks.
        if (cachedValPtr) {
            if (asyncDel)
                asyncDel->AsyncInvoke(*cachedValPtr);
            else
                typedFunc(*cachedValPtr);
        }

        return conn;
    }

#if !defined(DMQ_THREAD_NONE)
    template <typename T>
    [[nodiscard]] dmq::ScopedConnection InternalSubscribeLatest(
        const dmq::xstring& topic,
        dmq::UnicastDelegate<void(const T&)> typedFunc,
        dmq::IThread& thread,
        QoS qos)
    {
        // minSeparation silently drops newer values inside its window, which
        // directly contradicts SubscribeLatest's latest-value guarantee.
        DMQ_ASSERT_TRUE(!qos.minSeparation.has_value());

        SignalPtr<T> signal;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (qos.lastValueCache) {
                m_topicQos[topic].lastValueCache = true;
            }
            signal = GetOrCreateSignal<T>(topic);
        }

        if (!signal) {
            ReportBusError(topic, dmq::DelegateError::ERR_TYPE_MISMATCH);
            DMQ_ASSERT();
            return {};
        }

        auto latestDel = dmq::xmake_shared<dmq::util::LatestDelegate<void(const T&)>>(
            std::move(typedFunc), thread);
        dmq::ScopedConnection conn = signal->Connect(
            dmq::DelegateMember<dmq::util::LatestDelegate<void(const T&)>, void(const T&)>(
                latestDel, &dmq::util::LatestDelegate<void(const T&)>::operator()));

        T* cachedValPtr = nullptr;
        std::optional<T> cachedVal;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (qos.lastValueCache) {
                auto it = m_lastValues.find(topic);
                if (it != m_lastValues.end()) {
                    bool expired = false;
                    if (qos.lifespan.has_value()) {
                        auto age = dmq::Clock::now() - it->second.timestamp;
                        expired = (age > qos.lifespan.value());
                    }
                    if (!expired) {
                        cachedVal.emplace(*std::static_pointer_cast<T>(it->second.value));
                        cachedValPtr = &cachedVal.value();
                    }
                }
            }
        }

        // Deliver cached LVC only if no live publish has already reached latestDel,
        // preventing a stale cached value from overwriting or rewinding a newer one.
        if (cachedValPtr) {
            latestDel->DeliverIfEmpty(*cachedValPtr);
        }

        return conn;
    }
#endif

    template <typename T>
    void InternalPublish(const dmq::xstring& topic, const T& data, bool localOnly) {
        // Capture timestamp before lock acquisition for maximum accuracy and 
        // monotonic ordering using dmq::Clock.
        auto now = dmq::Clock::now();
        uint64_t timestamp = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());

        std::shared_ptr<void> signalVoid;
        std::shared_ptr<void> serializerPtr;
        dmq::ISerializer<void(T)>* serializer = nullptr;
        std::array<std::shared_ptr<Participant>, dmq::MAX_PARTICIPANTS> participantsSnapshot;
        size_t participantSnapshotCount = 0;
        dmq::xstring strVal = "?";
        bool hasMonitor = false;
        std::shared_ptr<void> stringifier;  // called after m_mutex is released

        bool typeMismatch;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);

            // 1. Type safety: verify T matches the registered type for this topic.
            // Must be first — before any writes — so a mismatch never corrupts LVC.
            // Also establishes the topic's type on first use (mirrors GetOrCreateSignal
            // and the serializer registration paths). Without this, a topic that's
            // never been subscribed to or serializer-registered would let a later
            // Publish<U> with a different U reach the LVC reuse block below and
            // reinterpret a live T object as U.
            typeMismatch = CheckOrEstablishType(topic, dmq::TypeKeyOf<T>());

            if (!typeMismatch) {
                // 2. Update LVC ONLY if enabled for this topic to save memory.
                // NOTE: QoS lastValueCache is currently "sticky" per topic. Once enabled
                // by any subscriber, it remains active for that topic until ResetForTesting().
                if (IsLvcEnabledLocked(topic)) {
                    if (LvcEntry* entry = FindLvcEntryLocked(topic)) {
                        // Avoid hot-path allocation: reuse the existing memory block by
                        // destroying and copy-constructing in place, rather than
                        // copy-assigning. This only requires T to be copy-constructible
                        // (the same requirement as every other T published through
                        // DataBus) instead of also requiring T to be copy-assignable.
                        // The copy is built on the stack first so that if T's copy
                        // constructor throws, the cached slot is untouched rather than
                        // left destroyed with nothing reconstructed in its place.
                        T* cachedObj = static_cast<T*>(entry->value.get());
                        T replacement(data);
                        cachedObj->~T();
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
                        ::new (static_cast<void*>(cachedObj)) T(std::move(replacement));
#else
                        try {
                            ::new (static_cast<void*>(cachedObj)) T(std::move(replacement));
                        }
                        catch (...) {
                            // The move constructor threw, leaving cachedObj's memory
                            // destroyed with no live object in it -- but the shared_ptr
                            // from xmake_shared<T> still expects to destroy a live T at
                            // this address whenever the entry is later replaced or the
                            // topic is reset/torn down. Reconstruct a valid object in
                            // place from a fresh copy of `data` (T is already required
                            // to be copy-constructible for use with DataBus) so that
                            // invariant holds again, then propagate the original
                            // exception to the caller.
                            try {
                                ::new (static_cast<void*>(cachedObj)) T(data);
                            }
                            catch (...) {
                                // Recovery copy also failed: the slot cannot be safely
                                // restored to a valid state. This is an unrecoverable
                                // invariant violation, not a normal operational error.
                                DMQ_ASSERT();
                            }
                            throw;
                        }
#endif
                        entry->timestamp = now;
                    } else {
                        // First publish for this topic: perform the initial allocation
                        StoreLvcEntryLocked(topic, dmq::xmake_shared<T>(data), now);
                    }
                }

                // 3. Prepare monitor data
                hasMonitor = HasMonitorLocked();
                if (hasMonitor)
                    stringifier = FindStringifierLocked(topic);

                // 4. Get signal and remote info. Only create Signal if there is local interest.
                signalVoid = FindSignalLocked(topic);

                serializerPtr = FindSerializerLocked(topic);
                if (serializerPtr) {
                    serializer = static_cast<dmq::ISerializer<void(T)>*>(serializerPtr.get());
                }

                // 5. Snapshot participants while locked to ensure atomicity between
                // local and remote dispatch sets.
                participantSnapshotCount = SnapshotParticipantsLocked(participantsSnapshot);
            }
        }

        if (typeMismatch) {
            ReportBusError(topic, dmq::DelegateError::ERR_TYPE_MISMATCH);
            DMQ_ASSERT();
            return;
        }

        // 6. Dispatch Monitor outside lock to allow re-entry/prevent deadlocks
        if (hasMonitor) {
            // The application's stringifier, with no lock held: it may take its
            // own locks, or log through a handler that does
            if (stringifier) {
                auto func = static_cast<dmq::UnicastDelegate<dmq::xstring(const T&)>*>(stringifier.get());
                strVal = (*func)(data);
            }
            DispatchMonitor(topic, strVal, timestamp);
        }

        // 7. Local distribution
        bool handled = false;
        if (signalVoid) {
            auto signal = std::static_pointer_cast<dmq::Signal<void(const T&)>>(signalVoid);
            // A topic's Signal stays once created: handled only while it has
            // subscribers, so SubscribeUnhandled fires again after the last leaves
            handled = !signal->Empty();
            (*signal)(data);
        }

        // 8. Remote distribution using the snapshot
        if (!localOnly) {
            bool anyInterested = false;
            for (size_t i = 0; i < participantSnapshotCount; ++i) {
                if (participantsSnapshot[i]->DispatchIfInterested(topic, data, serializer, serializerPtr)) {
                    anyInterested = true;
                }
            }

            if (anyInterested) {
                if (!serializer) {
                    // Topic has remote interest but no serializer — fire once per topic
                    // on SubscribeError (and unlatched to dmq::SetErrorHandler).
                    ReportBusError(topic, dmq::DelegateError::ERR_NO_SERIALIZER);
                }
                handled = true;
            }
        }

        // 9. Notify if no one received the message
        if (!handled) {
            m_unhandledSignal(topic);
        }
    }

    void InternalRemoveParticipant(std::shared_ptr<Participant> participant) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        for (size_t i = 0; i < m_participantCount; ++i) {
            if (m_participants[i] == participant) {
                m_participantErrorConnections[i].Disconnect();
                for (size_t j = i; j < m_participantCount - 1; ++j) {
                    m_participants[j] = std::move(m_participants[j + 1]);
                    m_participantErrorConnections[j] = std::move(m_participantErrorConnections[j + 1]);
                }
                --m_participantCount;
                m_participants[m_participantCount].reset();
                break;
            }
        }
    }

    void InternalAddParticipant(std::shared_ptr<Participant> participant) {
        DMQ_ASSERT_TRUE(participant != nullptr);
        // Establish connection OUTSIDE the global DataBus lock to prevent
        // lock inversion deadlocks. Signal::Connect() is already thread-safe.
        auto conn = participant->SubscribeError(
            dmq::MakeDelegate(this, &DataBus::InternalReportLatchedError));

        bool capacityExceeded = false;
        bool alreadyAdded = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            for (size_t i = 0; i < m_participantCount; ++i)
                if (m_participants[i] == participant)
                    alreadyAdded = true;
            if (alreadyAdded) {
                // Once is enough: a second entry would send every publish twice
            } else if (m_participantCount >= dmq::MAX_PARTICIPANTS) {
                capacityExceeded = true;
            } else {
                m_participantErrorConnections[m_participantCount] = std::move(conn);
                participant->EnableContinuousErrors(m_continuousErrors);
                m_participants[m_participantCount++] = participant;
            }
        }
        if (capacityExceeded) {
            // Report outside m_mutex for diagnosability, then hard fault —
            // same "report, then fault" hybrid as the ERR_TYPE_MISMATCH sites.
            ReportBusError("<AddParticipant>", dmq::DelegateError::ERR_CAPACITY_EXCEEDED);
            DMQ_ASSERT();
            return;
        }
        if (alreadyAdded)
            DMQ_LOG_WRN("DataBus", "AddParticipant(): participant already added, ignored");
    }

    template <typename T>
    void InternalRegisterSerializer(const dmq::xstring& topic, std::shared_ptr<void> serializer) {
        bool typeMismatch;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            typeMismatch = CheckOrEstablishType(topic, dmq::TypeKeyOf<T>());
            if (!typeMismatch) {
                m_serializers[topic] = std::move(serializer);
            }
        }
        if (typeMismatch) {
            ReportBusError(topic, dmq::DelegateError::ERR_TYPE_MISMATCH);
            DMQ_ASSERT();
        }
    }

    template <typename T>
    void InternalRegisterStringifier(const dmq::xstring& topic, dmq::UnicastDelegate<dmq::xstring(const T&)> func) {
        bool typeMismatch;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            typeMismatch = CheckOrEstablishType(topic, dmq::TypeKeyOf<T>());
            if (!typeMismatch) {
                // Use shared_ptr with custom deleter and stl_allocator.
                // Allocate function object from fixed-block pool using xnew.
                using DelegateType = dmq::UnicastDelegate<dmq::xstring(const T&)>;
                DelegateType* stringifier = dmq::xnew<DelegateType>(std::move(func));
                if (stringifier == nullptr)
                    BAD_ALLOC();    // xnew returns nullptr when the pool is out of blocks
                m_stringifiers[topic] = std::shared_ptr<void>(
                    stringifier,
                    [](void* ptr) { dmq::xdelete(static_cast<DelegateType*>(ptr)); },
                    ::dmq::stl_allocator<void>()
                );
            }
        }
        if (typeMismatch) {
            ReportBusError(topic, dmq::DelegateError::ERR_TYPE_MISMATCH);
            DMQ_ASSERT();
        }
    }

    void InternalReset() {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_signals.clear();
        for (size_t i = 0; i < m_participantCount; ++i) {
            if (m_participants[i]) m_participants[i]->ResetErrors();
            m_participants[i].reset();
            m_participantErrorConnections[i].Disconnect();
        }
        m_participantCount = 0;
        m_serializers.clear();
        m_lastValues.clear();
        m_topicQos.clear();
        m_stringifiers.clear();
        m_typeIndices.clear();
        m_monitorSignal.Clear();
        m_unhandledSignal.Clear();
        m_errorSignal.Clear();
        m_reportedErrors.clear();
        m_continuousErrors = false;     // back to the default, latched
    }

    // Type-instantiated but non-templated-TYPE deleter: &DeleteSignal<T> decays to the
    // same void(*)(void*) regardless of T, so the shared_ptr<void> control block built
    // from it in GetOrCreateSignal below is not templated on T either. Same trick as
    // Participant::DeleteChannelBox<T>.
    template <typename T>
    static void DeleteSignal(void* p) {
        delete static_cast<dmq::Signal<void(const T&)>*>(p);
    }

    template <typename T>
    SignalPtr<T> GetOrCreateSignal(const dmq::xstring& topic) {
        // Assume lock is held by caller
        if (CheckOrEstablishType(topic, dmq::TypeKeyOf<T>()))
            return nullptr;

        if (auto sig = FindSignalLocked(topic)) {
            return std::static_pointer_cast<dmq::Signal<void(const T&)>>(sig);
        }

        // Erase to void* BEFORE constructing the shared_ptr (rather than
        // xmake_shared<dmq::Signal<void(const T&)>>) so the control block's deduced
        // pointer/deleter types are non-templated -- one control-block type is then
        // shared across every distinct topic message type instead of duplicated per
        // signature. Nothrow new, then BAD_ALLOC(): without DMQ_ALLOCATOR,
        // XALLOCATOR is empty and a plain `new` would throw past FaultHandler
        // in a DMQ_ASSERTS build (same as Participant::GetOrCreateChannelLocked).
        auto* raw = new(std::nothrow) dmq::Signal<void(const T&)>();
        if (raw == nullptr)
            BAD_ALLOC();
        std::shared_ptr<void> signalVoid(static_cast<void*>(raw), &DeleteSignal<T>, ::dmq::stl_allocator<void>());
        m_signals[topic] = signalVoid;
        return std::static_pointer_cast<dmq::Signal<void(const T&)>>(signalVoid);
    }

    struct LvcEntry {
        std::shared_ptr<void> value;
        dmq::TimePoint timestamp;
    };

    // --- Non-templated helpers shared by every InternalPublish<T>/InternalRegister*<T>/
    // GetOrCreateSignal<T> instantiation. None of this logic depends on the message
    // type -- it operates purely on the already type-erased xmap storage below -- so
    // living here as ordinary member functions means it's compiled once for the whole
    // program instead of once per distinct topic type. "*Locked" methods assume
    // m_mutex is already held by the caller.

    // Look up topic's registered type; if none yet, establish it as `expected`.
    // Returns true if topic was already registered with a DIFFERENT type -- a
    // programming-error type mismatch the caller must report/DMQ_ASSERT on.
    bool CheckOrEstablishType(const dmq::xstring& topic, dmq::TypeKey expected) {
        auto it = m_typeIndices.find(topic);
        if (it != m_typeIndices.end())
            return it->second != expected;
        m_typeIndices.emplace(topic, expected);
        return false;
    }

    bool IsLvcEnabledLocked(const dmq::xstring& topic) const {
        auto it = m_topicQos.find(topic);
        return it != m_topicQos.end() && it->second.lastValueCache;
    }

    // Returns a pointer to topic's existing LVC entry, or nullptr if none exists yet.
    // The returned pointer is only valid until the next m_lastValues mutation --
    // callers must use it within the same locked scope it was obtained in.
    LvcEntry* FindLvcEntryLocked(const dmq::xstring& topic) {
        auto it = m_lastValues.find(topic);
        return it != m_lastValues.end() ? &it->second : nullptr;
    }

    void StoreLvcEntryLocked(const dmq::xstring& topic, std::shared_ptr<void> value, dmq::TimePoint ts) {
        m_lastValues[topic] = LvcEntry{ std::move(value), ts };
    }

    bool HasMonitorLocked() const { return !m_monitorSignal.Empty(); }

    std::shared_ptr<void> FindStringifierLocked(const dmq::xstring& topic) const {
        auto it = m_stringifiers.find(topic);
        return it != m_stringifiers.end() ? it->second : nullptr;
    }

    std::shared_ptr<void> FindSignalLocked(const dmq::xstring& topic) const {
        auto it = m_signals.find(topic);
        return it != m_signals.end() ? it->second : nullptr;
    }

    std::shared_ptr<void> FindSerializerLocked(const dmq::xstring& topic) const {
        auto it = m_serializers.find(topic);
        return it != m_serializers.end() ? it->second : nullptr;
    }

    // Copies the live participant list into `out`, up to m_participantCount entries.
    // Called while locked to keep the snapshot atomic with the rest of a publish.
    size_t SnapshotParticipantsLocked(std::array<std::shared_ptr<Participant>, dmq::MAX_PARTICIPANTS>& out) const {
        for (size_t i = 0; i < m_participantCount; ++i)
            out[i] = m_participants[i];
        return m_participantCount;
    }

    // Fires the monitor signal with a freshly-built SpyPacket. Called outside the
    // lock, same as the code it replaces.
    void DispatchMonitor(const dmq::xstring& topic, const dmq::xstring& strVal, uint64_t timestamp) {
        SpyPacket packet{ topic, strVal, timestamp };
        m_monitorSignal(packet);
    }

    bool m_continuousErrors = false;
    dmq::RecursiveMutex m_mutex;
    dmq::xmap<dmq::xstring, uint16_t> m_reportedErrors;
    dmq::xmap<dmq::xstring, std::shared_ptr<void>> m_signals;
    dmq::xmap<dmq::xstring, dmq::TypeKey> m_typeIndices;
    std::array<std::shared_ptr<Participant>, dmq::MAX_PARTICIPANTS> m_participants{};
    size_t m_participantCount = 0;
    dmq::xmap<dmq::xstring, std::shared_ptr<void>> m_serializers;
    dmq::xmap<dmq::xstring, LvcEntry> m_lastValues;
    dmq::xmap<dmq::xstring, QoS> m_topicQos;
    dmq::xmap<dmq::xstring, std::shared_ptr<void>> m_stringifiers;
    dmq::Signal<void(const SpyPacket&)> m_monitorSignal;
    dmq::Signal<void(const dmq::xstring& topic)> m_unhandledSignal;
    dmq::Signal<void(const dmq::xstring& topic, dmq::DelegateError error)> m_errorSignal;
    std::array<dmq::ScopedConnection, dmq::MAX_PARTICIPANTS> m_participantErrorConnections;
};

} // namespace dmq::databus


#endif // DMQ_DATABUS_H
