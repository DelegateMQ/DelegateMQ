/// @file
/// @brief Implement the consumer-producer pattern using asynchronous delegates.
///
/// Producers on any thread call Consumer::Process(); the call is re-invoked on
/// the consumer's own thread, so Process() never needs a lock. The consumer
/// owns its thread and exits it in Stop(), after the producers are done.

#include "ProducerConsumer.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    /// @brief Consume data from one or more producers
    class Consumer
    {
    public:
        Consumer() : m_thread("Consumer") {}
        ~Consumer() { Stop(); }

        void Start() { m_thread.CreateThread(); }

        /// Run whatever is still queued, then end the thread
        void Stop() { m_thread.ExitThread(); }

        /// Process data from any producer
        void Process(int producerId, int data) {
            // Is the producer executing on m_thread?
            if (!m_thread.IsCurrentThread()) {
                // Reinvoke Process() on m_thread; non-blocking call (caller does not wait)
                MakeDelegate(this, &Consumer::Process, m_thread).AsyncInvoke(producerId, data);
                return;
            }
            m_count++;      // only ever touched on m_thread: no lock
            cout << "Process: producer " << producerId << " data " << data << "\n";
        }

        /// Items processed. Call after Stop(): m_count is only safe to read
        /// once m_thread, its only writer, has exited.
        int Count() const { return m_count; }

    private:
        /// Consumer worker thread
        Thread m_thread;
        int m_count = 0;
    };

    /// @brief Produce data for the consumer
    class Producer
    {
    public:
        Producer(int id, Consumer& consumer) : m_id(id), m_consumer(consumer) {}

        // Send data to the consumer
        void Produce() { m_consumer.Process(m_id, ++m_data); }

    private:
        int m_id;
        Consumer& m_consumer;
        int m_data = 0;
    };

    void ProducerConsumerExample()
    {
        Consumer consumer;
        consumer.Start();

        // Two producers, each on its own thread
        auto produce = [&consumer](int id) {
            Producer producer(id, consumer);
            for (int i = 0; i < 5; i++)
                producer.Produce();
        };
        std::thread p1(produce, 1);
        std::thread p2(produce, 2);
        p1.join();
        p2.join();

        // Producers are done: drain the consumer, then read its count
        consumer.Stop();
        cout << "Consumer processed " << consumer.Count() << " items (expected 10)" << endl;
    }
}
