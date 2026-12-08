#ifndef CODE_SIZE_CONTROLLER_H
#define CODE_SIZE_CONTROLLER_H

/// @file
/// @brief The application object both versions call. Not counted: it is the
/// same in both. It records each call and the thread it ran on, so the
/// harness can check that every call arrived exactly once, with the right
/// arguments, on a worker thread.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

class Controller
{
public:
    void SetSpeed(int rpm) { Record("SetSpeed " + std::to_string(rpm)); }

    void SetMode(std::string name, int level) { Record("SetMode " + name + " " + std::to_string(level)); }

    void Calibrate(float gain, float offset)
    {
        char text[64];
        snprintf(text, sizeof(text), "Calibrate %.2f %.2f", static_cast<double>(gain), static_cast<double>(offset));
        Record(text);
    }

    // ---- Harness ----

    bool WaitForCalls(size_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, timeout, [&] { return m_calls.size() >= count; });
    }

    /// Exactly the expected calls (in any order: a retried message arrives
    /// late), all on one thread that isn't `caller`.
    bool Check(std::vector<std::string> expected, std::thread::id caller)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<std::string> got = m_calls;
        std::sort(got.begin(), got.end());
        std::sort(expected.begin(), expected.end());
        if (got != expected) {
            printf("FAIL: calls received:\n");
            for (const auto& c : m_calls)
                printf("    %s\n", c.c_str());
            return false;
        }
        if (m_threads.size() != 1 || *m_threads.begin() == caller) {
            printf("FAIL: the calls didn't all run on one worker thread\n");
            return false;
        }
        return true;
    }

private:
    void Record(const std::string& call)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_calls.push_back(call);
            m_threads.insert(std::this_thread::get_id());
        }
        m_cv.notify_all();
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<std::string> m_calls;
    std::set<std::thread::id> m_threads;
};

#endif
