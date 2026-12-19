#ifndef DMQ_SPSC_RING_H
#define DMQ_SPSC_RING_H

/// @file SpscRing.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief A lock-free single-producer, single-consumer ring of N values of T:
/// bulk data from an interrupt (DMA, ADC, CAN, audio) to a thread, or between
/// two threads, with no lock, no OS call and no heap.
///
/// @code
/// dmq::util::SpscRing<int16_t, 1024> g_samples;     // N a power of 2
/// dmq::Semaphore g_dataReady;
///
/// void ADC_DMA_IRQHandler() {                        // the one producer
///     g_samples.PushN(dmaHalf, 256);                 // what doesn't fit is dropped, counted
///     g_dataReady.Signal();                          // ISR-safe on the RTOS ports
/// }
///
/// void Worker() {                                    // the one consumer
///     int16_t block[256];
///     for (;;) {
///         g_dataReady.Wait(dmq::Duration::max());
///         while (size_t n = g_samples.PopN(block, 256))
///             Process(block, n);
///     }
/// }
/// @endcode
///
/// - **One producer, one consumer.** Push*() from one context only (an ISR, or
///   one thread), Pop*() from one other. Each index has one writer; release
///   stores and acquire loads publish the values. A second producer or
///   consumer needs a lock of its own (or use IsrDelegate, which has one).
///   Both contexts on one core, or on cores that share coherent memory: across
///   cores with their own caches (e.g. the Cortex-M7 and M4 of an STM32H755,
///   where the M7's D-cache isn't coherent) place the ring in uncached memory.
/// - **No read-modify-write atomics**: plain 32-bit loads and stores only, so it
///   links and runs on every port, Cortex-M0 included (no LDREX/STREX), and is
///   safe in an interrupt.
/// - **A full ring drops, never blocks**: Push() returns false, PushN() returns
///   how many it took; the rest are counted (GetDroppedCount()). Size N for the
///   longest burst the consumer can fall behind by.
/// - **T is trivially copyable** (static_assert): copying it in an interrupt
///   can't allocate or run code, and PushN()/PopN() copy blocks with memcpy.
/// - **Waking the consumer** is separate, so it can be whatever fits: a
///   dmq::Semaphore (Signal() is ISR-safe on the RTOS ports), an
///   IsrDelegate<void()> post, a task notification, or polling.
/// - Indices are free-running 32-bit counts: `head - tail` is the fill level,
///   wrap-safe. N must be a power of 2.
/// - Header-only, every port (bare metal included), no OS or DelegateOpt.h
///   dependency (uses only delegate/AtomicTraits.h and the standard library).

#include "delegate-mq/delegate/AtomicTraits.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace dmq::util {

/// Alignment of the producer's fields, the consumer's index and the buffer, so
/// the two sides' writes don't share a cache line on cores that have one.
/// Cortex-M has no data cache shared between producer and consumer, so no
/// padding there; elsewhere (Cortex-A included) a 64-byte line. A layout
/// detail, not a tuning knob.
#if defined(__ARM_ARCH_PROFILE) && (__ARM_ARCH_PROFILE == 'M')
inline constexpr size_t SPSC_INDEX_ALIGN = alignof(std::atomic<uint32_t>);
#else
inline constexpr size_t SPSC_INDEX_ALIGN = 64;
#endif

template <class T, size_t N>
class SpscRing
{
    static_assert(N >= 2 && (N & (N - 1)) == 0, "SpscRing: N must be a power of 2, at least 2");
    static_assert(N <= 0x80000000u, "SpscRing: N too large for 32-bit indices");
    static_assert(std::is_trivially_copyable_v<T>,
        "SpscRing: T must be trivially copyable (copied in interrupts, and in blocks with memcpy)");
    static_assert(dmq::detail::ATOMIC_32_LOAD_STORE_LOCK_FREE,
        "SpscRing needs lock-free 32-bit atomic loads and stores");

public:
    SpscRing() = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    /// @brief How many values it holds.
    static constexpr size_t Capacity() { return N; }

    // --- Producer side -------------------------------------------------------

    /// @brief Add one value. Producer only.
    /// @return false if the ring was full: the value is dropped and counted.
    bool Push(const T& value)
    {
        const uint32_t head = m_head.load(std::memory_order_relaxed);
        const uint32_t tail = m_tail.load(std::memory_order_acquire);
        if (head - tail == N) {
            CountDropped(1);
            return false;
        }
        m_buf[head & MASK] = value;
        m_head.store(head + 1, std::memory_order_release);    // publishes the value
        return true;
    }

    /// @brief Add up to count values, as many as fit. Producer only.
    /// @return how many were added; the rest are dropped and counted.
    size_t PushN(const T* values, size_t count)
    {
        const uint32_t head = m_head.load(std::memory_order_relaxed);
        const uint32_t tail = m_tail.load(std::memory_order_acquire);
        const size_t room = N - static_cast<size_t>(head - tail);
        const size_t n = count < room ? count : room;
        if (n > 0) {
            CopyIn(head, values, n);
            m_head.store(head + static_cast<uint32_t>(n), std::memory_order_release);
        }
        if (n < count)
            CountDropped(count - n);
        return n;
    }

    /// @brief Reserve the next free slot for in-place writing (avoids a stack
    /// copy for large `T`, e.g. packet buffers in an ISR). Producer only.
    /// Follow every non-null return with `CommitPush()`.
    /// @return pointer to the writable slot, or `nullptr` if full. Each
    /// `nullptr` return counts one drop, so a producer that retries counts
    /// every failed try.
    T* TryAcquirePush()
    {
        const uint32_t head = m_head.load(std::memory_order_relaxed);
        const uint32_t tail = m_tail.load(std::memory_order_acquire);
        if (head - tail == N) {
            CountDropped(1);
            return nullptr;
        }
        return &m_buf[head & MASK];
    }

    /// @brief Publish the slot returned by `TryAcquirePush()`. Producer only.
    void CommitPush()
    {
        const uint32_t head = m_head.load(std::memory_order_relaxed);
        m_head.store(head + 1, std::memory_order_release);
    }

    /// @brief Values dropped because the ring was full. Read from either side.
    uint32_t GetDroppedCount() const { return m_dropped.load(std::memory_order_relaxed); }

    // --- Consumer side -------------------------------------------------------

    /// @brief Peek the oldest value in place without copying. Consumer only.
    /// Follow a non-null return with `CommitPop()` once done reading.
    /// @return pointer to the oldest slot, or `nullptr` if empty.
    const T* TryPeekPop() const
    {
        const uint32_t tail = m_tail.load(std::memory_order_relaxed);
        const uint32_t head = m_head.load(std::memory_order_acquire);
        if (head == tail)
            return nullptr;
        return &m_buf[tail & MASK];
    }

    /// @brief Release the slot returned by `TryPeekPop()`. Consumer only.
    void CommitPop()
    {
        const uint32_t tail = m_tail.load(std::memory_order_relaxed);
        m_tail.store(tail + 1, std::memory_order_release);
    }

    /// @brief Take the oldest value. Consumer only.
    /// @return false if the ring was empty (value unchanged).
    bool Pop(T& value)
    {
        const uint32_t tail = m_tail.load(std::memory_order_relaxed);
        const uint32_t head = m_head.load(std::memory_order_acquire);
        if (head == tail)
            return false;
        value = m_buf[tail & MASK];
        m_tail.store(tail + 1, std::memory_order_release);    // frees the slot
        return true;
    }

    /// @brief Take up to maxCount values, oldest first. Consumer only.
    /// @return how many were taken (0: empty).
    size_t PopN(T* values, size_t maxCount)
    {
        const uint32_t tail = m_tail.load(std::memory_order_relaxed);
        const uint32_t head = m_head.load(std::memory_order_acquire);
        const size_t avail = static_cast<size_t>(head - tail);
        const size_t n = maxCount < avail ? maxCount : avail;
        if (n > 0) {    // an empty poll writes nothing
            CopyOut(tail, values, n);
            m_tail.store(tail + static_cast<uint32_t>(n), std::memory_order_release);
        }
        return n;
    }

    // --- Either side ---------------------------------------------------------

    /// @brief Values waiting. A snapshot: the other side may change it at once.
    /// From a third thread, both sides can move between the two loads, so it
    /// is clamped to N.
    size_t Size() const
    {
        const uint32_t tail = m_tail.load(std::memory_order_acquire);
        const uint32_t head = m_head.load(std::memory_order_acquire);
        const size_t n = static_cast<size_t>(head - tail);
        return n > N ? N : n;
    }

    bool Empty() const { return Size() == 0; }
    bool Full() const { return Size() == N; }

    /// @brief Empty the ring and zero the drop count. Only while neither side
    /// is using it (e.g. before the interrupt is enabled).
    void Reset()
    {
        m_head.store(0, std::memory_order_relaxed);
        m_tail.store(0, std::memory_order_relaxed);
        m_dropped.store(0, std::memory_order_relaxed);
    }

private:
    static constexpr uint32_t MASK = static_cast<uint32_t>(N - 1);

    // The producer is the only writer of m_dropped: a load and a store, no
    // read-modify-write (Cortex-M0 has none)
    void CountDropped(size_t n)
    {
        m_dropped.store(m_dropped.load(std::memory_order_relaxed) + static_cast<uint32_t>(n),
                        std::memory_order_relaxed);
    }

    // n values from index on, in at most two pieces (the end, then the start)
    void CopyIn(uint32_t index, const T* src, size_t n)
    {
        const size_t at = index & MASK;
        const size_t first = (n < N - at) ? n : N - at;
        if (first) std::memcpy(&m_buf[at], src, first * sizeof(T));
        if (n > first) std::memcpy(&m_buf[0], src + first, (n - first) * sizeof(T));
    }

    void CopyOut(uint32_t index, T* dst, size_t n) const
    {
        const size_t at = index & MASK;
        const size_t first = (n < N - at) ? n : N - at;
        if (first) std::memcpy(dst, &m_buf[at], first * sizeof(T));
        if (n > first) std::memcpy(dst + first, &m_buf[0], (n - first) * sizeof(T));
    }

    // Producer fields, consumer index and buffer each start a cache line
    alignas(SPSC_INDEX_ALIGN) std::atomic<uint32_t> m_head{ 0 };   // next slot to write; producer only
    std::atomic<uint32_t> m_dropped{ 0 };                           // written by the producer only
    alignas(SPSC_INDEX_ALIGN) std::atomic<uint32_t> m_tail{ 0 };   // next slot to read; consumer only
    alignas(SPSC_INDEX_ALIGN) alignas(T) T m_buf[N] = {};      // the stricter of the two applies
};

} // namespace dmq::util

#endif // DMQ_SPSC_RING_H
