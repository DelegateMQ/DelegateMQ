#ifndef DMQ_ISR_DELEGATE_H
#define DMQ_ISR_DELEGATE_H

/// @file IsrDelegate.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Calls a delegate from an interrupt, safely.
///
/// A delegate can't be called directly from an ISR when what it calls isn't
/// ISR-safe, and an async delegate can't be invoked from one at all: it
/// allocates its message and takes the thread's mutex. An IsrDelegate splits
/// the call in two:
///
/// 1. Post() in the ISR only copies the arguments into a fixed ring slot,
///    under dmq::CriticalSection. No heap, no mutex, no blocking.
/// 2. IsrDelegates::ProcessAll(), called from task context (or the bare-metal
///    main loop), takes each queued post and calls the target there. With an
///    async target (MakeDelegate(obj, &Class::Func, thread)), that sends it
///    to the thread like any other async call, so the thread's FullPolicy,
///    priority lanes and statistics apply.
///
/// @code
/// // Once, in task context: the target runs on controllerThread
/// dmq::util::IsrDelegate<void(uint32_t)> onButton(
///     dmq::MakeDelegate(&controller, &Controller::OnButton, controllerThread));
///
/// // The interrupt handler
/// void EXTI0_IRQHandler() {
///     ClearInterruptFlag();
///     onButton.Post(GPIOA->IDR);
/// }
///
/// // A task, the main loop, or alongside Timer::ProcessTimers() in an RTOS task
/// dmq::util::IsrDelegates::ProcessAll();
/// @endcode
///
/// - Latency: a post waits for the next ProcessAll(). To run it at once, set
///   IsrDelegates::SetPostHandler() to an ISR-safe function that wakes the
///   task calling ProcessAll(), e.g. one that gives its semaphore with
///   xSemaphoreGiveFromISR() (FreeRTOS), tx_semaphore_put() (ThreadX),
///   k_sem_give() (Zephyr) or osSemaphoreRelease() (CMSIS-RTOS2).
/// - Measured latency, ISR to target running, on an STM32F407 (Cortex-M4,
///   168 MHz, FreeRTOS), timer interrupt at 1 kHz, DWT cycle counter:
///     post handler wakes a drain task, synchronous target:   8.5 us
///     post handler wakes a drain task, async target thread:   29 us (33 max)
///     no post handler, drain task polls every 1 ms tick:     ~0.4-1 ms
///   The async target adds a heap allocation and a second context switch.
///   For the lowest latency, make the drain task the consumer: a synchronous
///   target, run by the task the post handler wakes.
/// - A full ring drops the post: Post() returns false and GetDroppedCount()
///   counts it. The next ProcessAll() reports the drops to the error hook
///   (`THREAD/ISR_POST_DROPPED`, aux = how many, name = SetName()). Size it (N, DMQ_ISR_DELEGATE_QUEUE_SIZE by default) for the
///   most posts that can arrive between two ProcessAll() calls.
/// - Arguments are copied by value, so each must be trivially copyable (no
///   pointers to the ISR's stack, no std::string). The target returns void.
/// - With an async target, ProcessAll() can send a burst faster than the
///   thread runs it, so the thread's FullPolicy applies: give a thread fed
///   from an interrupt FullPolicy::DROP (and a dropped handler to count), not
///   FAULT (the default) or TIMEOUT (blocks ProcessAll()).
/// - Posts to one IsrDelegate are called in order. Post() works from task
///   context too.
/// - Not from an ISR: ProcessAll(), and creating or destroying an IsrDelegate.
///   Stop the interrupt before destroying the IsrDelegate it posts to. Don't
///   destroy an IsrDelegate from its own target (it faults); destroying or
///   creating another one there is fine.
/// - Works on every port: it needs only dmq::CriticalSection, which bare metal
///   (DMQ_THREAD_NONE) has too. Don't call ProcessAll() from an ISR there
///   (e.g. from the SysTick handler with Timer::ProcessTimers()): it would
///   call the targets in interrupt context again.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <new>
#include <tuple>
#include <type_traits>

namespace dmq::util {

/// @brief Every IsrDelegate, and the call that runs their posts.
class IsrDelegates
{
public:
    /// Task context: call the target of every queued post, oldest first for
    /// each IsrDelegate. Returns the number of posts called. Each IsrDelegate
    /// runs the posts queued when its turn comes; later ones wait for the next
    /// call, so a fast interrupt can't keep this call from returning.
    ///
    /// The targets and the drop reports run without the list lock, so a target
    /// may create or destroy other IsrDelegates, and a thread holding a lock a
    /// target needs can still create or destroy IsrDelegates. Destroying the
    /// one being processed waits for its target (from another thread) or
    /// faults (from that target itself).
    static size_t ProcessAll()
    {
        size_t called = 0;
        // Held for the whole pass: Unlink() of a busy IsrDelegate waits on it
        const dmq::LockGuard<dmq::RecursiveMutex> invokeLock(GetInvokeLock());

        // Marks the IsrDelegate being processed busy, so Unlink() waits for it,
        // and moves to the next one under the list lock (another one may have
        // been unlinked meanwhile). Also on a throwing target.
        struct Cursor {
            Node* node = nullptr;
            Cursor()
            {
                const dmq::LockGuard<dmq::RecursiveMutex> lock(GetListLock());
                node = GetHead();
                if (node)
                    node->m_busy = node->m_busy + 1;
            }
            void Next()
            {
                const dmq::LockGuard<dmq::RecursiveMutex> lock(GetListLock());
                Node* const next = node->m_next;
                node->m_busy = node->m_busy - 1;
                node = next;
                if (node)
                    node->m_busy = node->m_busy + 1;
            }
            ~Cursor()
            {
                if (node) {
                    const dmq::LockGuard<dmq::RecursiveMutex> lock(GetListLock());
                    node->m_busy = node->m_busy - 1;
                }
            }
        } cursor;

        for (; cursor.node != nullptr; cursor.Next())
            called += cursor.node->Process();
        return called;
    }

    /// Optional: called by every successful Post(), in its context (usually an
    /// ISR), to wake the task that calls ProcessAll(). Must be ISR-safe.
    /// nullptr (the default) for none. May be changed while interrupts post.
    static void SetPostHandler(void (*handler)()) { GetPostHandler().store(handler); }

    /// Eagerly construct IsrDelegates' internal locks (called by dmq::Init()).
    static void Init()
    {
        (void)GetListLock();
        (void)GetInvokeLock();
    }

    /// One IsrDelegate in the list (base of IsrDelegate<>)
    class Node
    {
    public:
        Node(const Node&) = delete;
        Node& operator=(const Node&) = delete;

    protected:
        Node() = default;
        virtual ~Node() = default;

        /// Add to the list. The derived class calls it last in its
        /// constructor, so ProcessAll() never sees it half built.
        void Link()
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(GetListLock());
            m_next = GetHead();
            GetHead() = this;
        }

        /// Remove from the list. The derived class calls it first in its
        /// destructor, before its members go. If a ProcessAll() on another
        /// thread is calling this one, waits for that whole ProcessAll() pass;
        /// otherwise it doesn't wait for one.
        void Unlink()
        {
            {
                const dmq::LockGuard<dmq::RecursiveMutex> lock(GetListLock());
                if (m_busy == 0) {
                    UnlinkLocked();
                    return;
                }
            }
            // Busy: wait for the ProcessAll() calling it. Recursive, so on
            // the thread that is calling it this doesn't wait, and the
            // check below finds it still busy.
            const dmq::LockGuard<dmq::RecursiveMutex> invokeLock(GetInvokeLock());
            const dmq::LockGuard<dmq::RecursiveMutex> lock(GetListLock());
            // Still busy while this thread holds the invoke lock: destroyed
            // from its own target (or from a nested ProcessAll() in it)
            DMQ_ASSERT_TRUE(m_busy == 0);
            // Removed under both locks: no ProcessAll() can mark it busy again
            UnlinkLocked();
        }

        /// Caller holds GetListLock()
        void UnlinkLocked()
        {
            for (Node** p = &GetHead(); *p != nullptr; p = &(*p)->m_next) {
                if (*p == this) {
                    *p = m_next;
                    break;
                }
            }
        }

        /// Call the target for each queued post; returns how many
        virtual size_t Process() = 0;

        static void NotifyPost()
        {
            if (auto handler = GetPostHandler().load())
                handler();
        }

    private:
        friend class IsrDelegates;
        Node* m_next = nullptr;
        size_t m_busy = 0;      // ProcessAll() calls processing it (under the list lock)
    };

private:
    // Immortal, like Timer's locks: never destroyed, so an IsrDelegate with
    // static storage may still unlink itself at shutdown
    static Node*& GetHead()
    {
        static Node* head = nullptr;
        return head;
    }

    // Guards the list and each node's m_busy; never held while a target runs
    static dmq::RecursiveMutex& GetListLock()
    {
        static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
        return s_lock.Get();
    }

    // Held by ProcessAll() for its whole pass; Unlink() of a busy node waits on
    // it. Lock order: this, then the list lock.
    static dmq::RecursiveMutex& GetInvokeLock()
    {
        static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
        return s_lock.Get();
    }

    // Read in the interrupt: an atomic pointer (plain load/store, no
    // read-modify-write), constant-initialized so no guard runs there
    static std::atomic<void (*)()>& GetPostHandler()
    {
        static std::atomic<void (*)()> handler{nullptr};
        return handler;
    }
};

template <class Sig, size_t N = dmq::ISR_DELEGATE_QUEUE_SIZE>
class IsrDelegate;

/// @brief A delegate whose calls are posted from an ISR and run by
/// IsrDelegates::ProcessAll() (see the file comment).
/// @tparam Args The target's parameters (copied by value into the ring)
/// @tparam N Posts it holds until ProcessAll() takes them
template <class... Args, size_t N>
class IsrDelegate<void(Args...), N> : public IsrDelegates::Node
{
    static_assert(N > 0, "IsrDelegate: the ring needs at least one slot");
    static_assert((std::is_trivially_copyable_v<std::decay_t<Args>> && ...),
        "IsrDelegate: arguments are copied in an interrupt, so each must be trivially copyable");
    static_assert((std::is_default_constructible_v<std::decay_t<Args>> && ...),
        "IsrDelegate: each argument type must be default constructible (ring slots)");

    using Slot = std::tuple<std::decay_t<Args>...>;

public:
    /// Task context. The target may be synchronous (called by ProcessAll()
    /// itself) or async (sent to its thread).
    explicit IsrDelegate(const dmq::UnicastDelegate<void(Args...)>& target)
        : m_target(target)
    {
        // Also catches an empty delegate wrapped in the UnicastDelegate, which
        // UnicastDelegate::Empty() alone doesn't
        DMQ_ASSERT_TRUE(!m_target.Empty() && !(*m_target.GetDelegate() == nullptr));
        Link();
    }

    /// Task context, with the interrupt stopped.
    ~IsrDelegate() override { Unlink(); }

    /// From an ISR or a task: queue a call to the target.
    /// @return false if the ring was full and the post dropped.
    bool Post(Args... args)
    {
        {
            dmq::LockGuard<dmq::CriticalSection> lock(m_lock);
            if (m_count == N) {
                m_dropped = m_dropped + 1;
                return false;
            }
            m_ring[(m_head + m_count) % N] = Slot(args...);
            m_count = m_count + 1;
        }
        NotifyPost();
        return true;
    }

    /// Posts dropped because the ring was full.
    size_t GetDroppedCount() const
    {
        dmq::LockGuard<dmq::CriticalSection> lock(m_lock);
        return m_dropped;
    }

    /// Optional name for its drop reports (`ErrorEvent::name`). Not copied:
    /// pass a string literal or one that outlives this IsrDelegate. Task
    /// context, before the interrupt posts.
    void SetName(const char* name) { m_name = name; }

private:
    size_t Process() override
    {
        // Drops since the last pass, reported here in task context: Post()
        // runs in the interrupt, where the error hook can't be called
        size_t newDrops = 0;
        size_t budget = 0;      // posts queued now; later ones wait for the next pass
        {
            dmq::LockGuard<dmq::CriticalSection> lock(m_lock);
            newDrops = m_dropped - m_droppedReported;
            m_droppedReported = m_dropped;
            budget = m_count;
        }
        if (newDrops != 0) {
            dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::ISR_POST_DROPPED),
                             static_cast<int>(newDrops), 0, 0, m_name);
        }

        size_t called = 0;
        while (called < budget) {
            Slot slot;
            {
                // Only taking the slot is in the critical section, not the call
                dmq::LockGuard<dmq::CriticalSection> lock(m_lock);
                if (m_count == 0)
                    return called;
                slot = m_ring[m_head];
                m_head = (m_head + 1) % N;
                m_count = m_count - 1;
            }
            std::apply([this](auto&... a) { m_target(a...); }, slot);
            called++;
        }
        return called;
    }

    dmq::UnicastDelegate<void(Args...)> m_target;
    mutable dmq::CriticalSection m_lock;    // guards the ring and m_dropped: taken in ISR and task context
    std::array<Slot, N> m_ring{};
    size_t m_head = 0;
    size_t m_count = 0;
    size_t m_dropped = 0;
    size_t m_droppedReported = 0;           // m_dropped at the last report (task context only, under m_lock)
    const char* m_name = nullptr;
};

} // namespace dmq::util

#endif // DMQ_ISR_DELEGATE_H
