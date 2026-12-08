#ifndef CODE_SIZE_HAND_WORKER_H
#define CODE_SIZE_HAND_WORKER_H

// A thread with a queue of calls to run on it.

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

class Worker
{
public:
    Worker() : m_thread([this] { Run(); }) {}

    ~Worker()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_one();
        m_thread.join();
    }

    void Post(std::function<void()> call)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_queue.push_back(std::move(call));
        }
        m_cv.notify_one();
    }

private:
    void Run()
    {
        for (;;) {
            std::function<void()> call;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this] { return m_stop || !m_queue.empty(); });
                if (m_queue.empty())
                    return;
                call = std::move(m_queue.front());
                m_queue.pop_front();
            }
            call();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::function<void()>> m_queue;
    bool m_stop = false;
    std::thread m_thread;   // last: it starts running Run() at construction
};

#endif
