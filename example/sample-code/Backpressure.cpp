/// @file
/// @brief Backpressure: what a thread does when its queue is full
/// (dmq::FullPolicy), with a fast producer and a slow consumer.
///
/// - **FAULT** (the default): a full queue is a bug, and the program halts.
///   Right for queues sized for their worst case.
/// - **DROP:** the message is discarded at once and the producer carries on.
///   For a source that must never block (a sensor stream, a UI update, an
///   ISR's drain thread), where the next value replaces the lost one.
/// - **TIMEOUT:** the producer waits up to a dispatch timeout for room, then
///   discards. Smooths short bursts; the producer can stall that long.
///
/// A dropped message is never silent: SetDroppedHandler() is called on the
/// producer's thread for each one. Choose the policy per queue, on purpose.

#include "Backpressure.h"
#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace std;
using namespace std::chrono_literals;

namespace Example
{
    namespace
    {
        std::atomic<int> s_processed{ 0 };
        std::atomic<int> s_dropped{ 0 };

        void Process(int /*value*/)             // the slow consumer: 2 ms per item
        {
            // Busy for 2 ms (a sleep_for(2ms) can take 15 ms on Windows)
            const auto end = std::chrono::steady_clock::now() + 2ms;
            while (std::chrono::steady_clock::now() < end) {}
            s_processed++;
        }

        void OnDropped(size_t /*queueDepth*/)   // on the producer's thread
        {
            s_dropped++;
        }

        // 100 items as fast as possible into an 8-deep queue
        void Run(const char* name, FullPolicy policy, dmq::Duration dispatchTimeout)
        {
            s_processed = 0;
            s_dropped = 0;

            Thread consumer(name, 8, policy, dispatchTimeout);
            consumer.SetDroppedHandler(MakeDelegate(&OnDropped));
            consumer.CreateThread();

            auto start = std::chrono::steady_clock::now();
            auto process = MakeDelegate(&Process, consumer);
            for (int i = 0; i < 100; i++)
                process(i);
            auto producerMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();

            consumer.ExitThread();              // runs what was queued
            cout << "[" << name << "] producer took " << producerMs << " ms; "
                 << s_processed << " processed, " << s_dropped << " dropped (sum 100)\n";
        }
    }

    void BackpressureExample()
    {
        // DROP: the producer never waits; most of the burst is dropped
        Run("DropConsumer", FullPolicy::DROP, dmq::DEFAULT_DISPATCH_TIMEOUT);

        // TIMEOUT: the producer waits up to 5 ms for room each time; the queue
        // drains 2 ms per item, so far fewer are dropped, at the producer's cost
        Run("TimeoutConsumer", FullPolicy::TIMEOUT, std::chrono::milliseconds(5));
    }
}
