/// @file
/// @brief The embedded "interrupt to task" pattern: an interrupt hands work to
/// a thread without a lock, an allocation or a blocking call on its side.
///
/// - **Single events: dmq::util::IsrDelegate.** Post() in the ISR only copies
///   the arguments into a fixed ring slot. IsrDelegates::ProcessAll(), called
///   from a task, makes the call; with an async target it runs on the worker
///   thread. A post handler wakes the task that calls ProcessAll() as soon as
///   something is posted. A full ring drops the post: Post() returns false,
///   GetDroppedCount() counts it, and the next ProcessAll() reports it to the
///   error handler (THREAD/ISR_POST_DROPPED).
/// - **Bulk data: dmq::util::SpscRing.** One post per ADC sample is too slow,
///   so the ISR pushes whole blocks with PushN() and signals a dmq::Semaphore;
///   the consumer task waits on it and drains the ring with PopN(). No lock,
///   no read-modify-write atomics. One producer, one consumer. A full ring
///   drops what doesn't fit and counts it (GetDroppedCount()).
///
/// On the desktop a std::thread stands in for the interrupt, and this
/// function's own thread plays the task that calls ProcessAll() and drains the
/// ring. On an MCU the same code runs from a real interrupt handler.

#include "IsrToThread.h"
#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;
using namespace std::chrono_literals;

namespace Example
{
#if defined(DMQ_HAS_THREADING) && defined(DMQ_HAS_SEMAPHORE)
    // -------------------------------------------------------------------------
    // (a) Single events: IsrDelegate from the interrupt to a worker thread
    // -------------------------------------------------------------------------

    // Wakes the task that calls IsrDelegates::ProcessAll(). Set before the
    // interrupt is enabled, cleared after it is stopped.
    static Semaphore* s_drainWake = nullptr;

    // The post handler: runs in the interrupt, after every successful Post().
    // On an RTOS port dmq::Semaphore::Signal() is ISR-safe (FreeRTOS:
    // xSemaphoreGiveFromISR); here the generic desktop semaphore stands in.
    static void WakeDrainTask()
    {
        s_drainWake->Signal();      // binary: a burst of posts is one wake
    }

    class IsrWorker
    {
    public:
        static constexpr size_t RING = 32;     // the most posts between two ProcessAll() calls

        // A thread fed from an interrupt gets FullPolicy::DROP: a burst must
        // not fault (FAULT, the default) or block ProcessAll() (TIMEOUT)
        IsrWorker()
            : m_thread("IsrWorker", 0, FullPolicy::DROP),
              m_onEvent(MakeDelegate(this, &IsrWorker::OnEvent, m_thread))
        {
            m_onEvent.SetName("IsrToThread");   // names its drop reports
        }
        ~IsrWorker() { Stop(); }

        void Start()
        {
            m_thread.SetDroppedHandler(MakeDelegate(this, &IsrWorker::OnQueueDropped));
            m_thread.CreateThread();
        }

        /// Run what is still queued, then end the thread
        void Stop() { m_thread.ExitThread(); }

        /// The interrupt handler. Only copies two integers into a ring slot:
        /// no heap, no mutex, no blocking. Never call an async delegate, a
        /// Signal or the DataBus from here: they allocate and take mutexes.
        void OnInterrupt(uint32_t seq, uint16_t value) { m_onEvent.Post(seq, value); }

        // Read after Stop()
        size_t Received() const { return m_received; }
        size_t OutOfOrder() const { return m_outOfOrder; }
        size_t WrongThread() const { return m_wrongThread; }
        size_t RingDropped() const { return m_onEvent.GetDroppedCount(); }
        size_t QueueDropped() const { return m_queueDropped; }

    private:
        /// The handler: on m_thread, called through ProcessAll(). It may do
        /// anything a thread can: log, allocate, take a lock.
        void OnEvent(uint32_t seq, uint16_t value)
        {
            (void)value;
            if (!m_thread.IsCurrentThread())
                m_wrongThread++;
            if (m_received > 0 && seq <= m_lastSeq)
                m_outOfOrder++;     // posts to one IsrDelegate arrive in order
            m_lastSeq = seq;
            m_received++;
        }

        /// m_thread's queue was full (FullPolicy::DROP). Runs on the posting
        /// thread: here, the one calling ProcessAll()
        void OnQueueDropped(size_t /*depth*/) { m_queueDropped++; }

        Thread m_thread;
        IsrDelegate<void(uint32_t, uint16_t), RING> m_onEvent;     // after m_thread: destroyed before it
        uint32_t m_lastSeq = 0;
        size_t m_received = 0;          // these three: m_thread only
        size_t m_outOfOrder = 0;
        size_t m_wrongThread = 0;
        size_t m_queueDropped = 0;      // the ProcessAll() thread only
    };

    static bool SingleEvents()
    {
        constexpr uint32_t SENT = 20;

        IsrWorker worker;
        worker.Start();

        Semaphore wake;
        s_drainWake = &wake;
        IsrDelegates::SetPostHandler(&WakeDrainTask);

        // The "interrupt": a std::thread posting 20 events, e.g. a pin
        // change with its timestamp or an ADC reading
        atomic<bool> isrDone{ false };
        thread isr([&]() {
            for (uint32_t seq = 1; seq <= SENT; seq++) {
                worker.OnInterrupt(seq, static_cast<uint16_t>(seq * 100));
                std::this_thread::yield();
            }
            isrDone.store(true);
        });

        // The drain task: woken by the post handler (or a timeout, in case the
        // wake was missed), it runs every queued post. In an RTOS this is a
        // task's loop, or the bare-metal main loop. Never from an ISR.
        while (!isrDone.load()) {
            wake.Wait(20ms);
            IsrDelegates::ProcessAll();
        }
        isr.join();                     // the interrupt is stopped...
        IsrDelegates::ProcessAll();     // ...and its last posts run
        IsrDelegates::SetPostHandler(nullptr);
        s_drainWake = nullptr;

        worker.Stop();              // runs every call ProcessAll() sent to the thread

        const size_t received = worker.Received();
        const size_t dropped = worker.RingDropped() + worker.QueueDropped();
        cout << "[IsrToThread] IsrDelegate: " << SENT << " posted, " << received << " handled on the worker, "
             << worker.RingDropped() << " dropped (ring full), " << worker.QueueDropped()
             << " dropped (queue full)" << endl;

        return received + dropped == SENT && worker.OutOfOrder() == 0 && worker.WrongThread() == 0;
    }

    // -------------------------------------------------------------------------
    // (b) Bulk data: SpscRing from the interrupt, woken by a Semaphore
    // -------------------------------------------------------------------------

    static bool BlockStream()
    {
        static constexpr size_t BLOCK = 64;            // e.g. one DMA half-buffer
        static constexpr size_t BURST_BLOCKS = 5;      // more than the ring holds
        static constexpr size_t STREAM_BLOCKS = 16;

        // N a power of 2, sized for the longest the consumer can fall behind.
        // One producer (the interrupt), one consumer (this task)
        SpscRing<int16_t, 256> samples;
        Semaphore dataReady;

        // Each "ADC sample" is its sequence number, so order can be checked
        int16_t nextSample = 0;
        size_t sent = 0;
        auto pushBlock = [&]() {        // interrupt context
            int16_t block[BLOCK];
            for (size_t i = 0; i < BLOCK; i++)
                block[i] = nextSample++;
            samples.PushN(block, BLOCK);    // what doesn't fit is dropped and counted
            sent += BLOCK;
            dataReady.Signal();             // ISR-safe on the RTOS ports
        };

        // 1. A burst while the consumer is held off (a higher-priority task
        //    running, say): 5 blocks into a ring of 256, so the last 64 drop
        thread burst([&]() {
            for (size_t b = 0; b < BURST_BLOCKS; b++)
                pushBlock();
        });
        burst.join();
        const uint32_t burstDropped = samples.GetDroppedCount();

        // The consumer's drain: take everything there is, in blocks
        size_t received = 0;
        size_t outOfOrder = 0;
        int last = -1;
        int16_t block[BLOCK];
        auto drain = [&]() {
            while (size_t n = samples.PopN(block, BLOCK)) {
                for (size_t i = 0; i < n; i++) {
                    if (block[i] <= last)
                        outOfOrder++;
                    last = block[i];
                }
                received += n;
            }
        };
        drain();                            // the consumer catches up

        // 2. A steady stream, the consumer draining as it arrives. The
        //    interrupt is the same single producer, just started again, now
        //    paced like a DMA half-buffer: one block a millisecond. The ring
        //    holds 4 blocks, so the consumer may fall up to 3 behind before
        //    anything drops
        atomic<bool> streamDone{ false };
        thread stream([&]() {
            for (size_t b = 0; b < STREAM_BLOCKS; b++) {
                pushBlock();
                std::this_thread::sleep_for(1ms);
            }
            streamDone.store(true);
            dataReady.Signal();
        });

        // The consumer task: wait for data, then take everything there is
        for (;;) {
            dataReady.Wait(20ms);
            // Read before draining: whatever was pushed before the flag was
            // set is in the ring now, so this pass takes the last of it
            const bool done = streamDone.load();
            drain();
            if (done)
                break;
        }
        stream.join();

        // A drop in the stream means the consumer fell 4 blocks behind (a
        // heavily loaded machine): counted, not a failure of the pattern
        const uint32_t dropped = samples.GetDroppedCount();
        cout << "[IsrToThread] SpscRing: " << sent << " samples pushed, " << received << " popped, "
             << dropped << " dropped (" << burstDropped << " in the burst, "
             << (dropped - burstDropped) << " in the stream)" << endl;

        return burstDropped == BLOCK && received + dropped == sent && outOfOrder == 0;
    }

    bool IsrToThreadExample()
    {
        const bool events = SingleEvents();
        const bool stream = BlockStream();
        const bool ok = events && stream;
        if (!ok)
            cout << "[IsrToThread] ERROR: an event or sample was lost or out of order" << endl;
        return ok;
    }
#else
    bool IsrToThreadExample()
    {
        // Needs a thread port with dmq::Semaphore (not bare metal)
        return true;
    }
#endif
}
