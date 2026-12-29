/// @file
/// @brief Implement an asynchronous API using template helper function.
/// Includes an async timeout example showing finite-wait delegate invocation.

#include "AsyncAPI.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <future>
#include <chrono>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    // -------------------------------------------------------------------------
    // Encapsulate helpers to avoid static globals
    // -------------------------------------------------------------------------
    class AsyncApiHelpers {
    public:
        static bool _mode;

        static size_t send_data_private(const std::string& data) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            cout << data << endl;
            return data.size();
        }

        static void set_mode_private(bool mode) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            _mode = mode;
        }

        static bool get_mode_private() { return _mode; }
    };
    bool AsyncApiHelpers::_mode = false;

    // -------------------------------------------------------------------------
    // Communication Class
    // -------------------------------------------------------------------------
    /// @brief A class demonstrating asynchronous member function calls.
    ///
    /// This class inherits from `std::enable_shared_from_this` to safely
    /// pass shared pointers of itself to asynchronous delegates, ensuring
    /// the object remains alive during the async call execution.
    class Communication : public std::enable_shared_from_this<Communication>
    {
    public:
        /// @brief Constructor.
        /// @param t Reference to the worker thread where tasks will execute.
        Communication(Thread& t) : m_thread(t) {}

        /// @brief Asynchronously sends data using `AsyncInvoke` on member function.
        ///
        /// This method marshals a call to `SendDataPrivate` onto `m_thread`.
        /// It waits for the result (synchronous wait on async result) due to WAIT_INFINITE.
        /// @param data The data string.
        /// @return Size of data sent, 0 if the call didn't run.
        size_t SendData(const std::string& data) {
            // std::optional<size_t>: empty if the call didn't run (thread stopped)
            return AsyncInvoke(shared_from_this(), &Communication::SendDataPrivate, m_thread, WAIT_INFINITE, data).value_or(0);
        }

        /// @brief Asynchronously sends data using `MakeDelegate` manually.
        ///
        /// This version checks if the caller is already on the target thread.
        /// If not, it creates a delegate to `SendDataV2` on `m_thread` and invokes it.
        /// If already on the thread, it executes the logic directly.
        /// @param data The data string.
        /// @return Size of data sent.
        size_t SendDataV2(const std::string& data) {
            if (!m_thread.IsCurrentThread())
                return MakeDelegate(shared_from_this(), &Communication::SendDataV2, m_thread, WAIT_INFINITE)(data);
            cout << data << endl;
            return data.size();
        }

        /// @brief Asynchronously sends data using a lambda.
        ///
        /// WAIT_INFINITE blocks until the lambda returns, so the object outlives the
        /// call without capturing `shared_from_this()` (only a non-blocking call needs it).
        /// @param data The data string.
        /// @return Size of data sent.
        size_t SendDataV3(const std::string& data) {
            auto sendDataLambda = [](const std::string& data) -> size_t {
                cout << data << endl;
                return data.size();
                };
            return AsyncInvoke(sendDataLambda, m_thread, WAIT_INFINITE, data).value_or(0);
        }

        /// @brief Sets the internal mode asynchronously.
        /// @param mode The new mode.
        void SetMode(bool mode) {
            // void target: AsyncInvoke() returns true if it ran
            if (!AsyncInvoke(shared_from_this(), &Communication::SetModePrivate, m_thread, WAIT_INFINITE, mode))
                cout << "SetMode: not run" << endl;
        }

        /// @brief Gets the internal mode asynchronously.
        /// @return The current mode.
        bool GetMode() {
            return AsyncInvoke(shared_from_this(), &Communication::GetModePrivate, m_thread, WAIT_INFINITE).value_or(false);
        }

    private:
        /// @brief Private implementation of SendData logic.
        /// Executed on the worker thread.
        size_t SendDataPrivate(const std::string& data) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            cout << data << endl;
            return data.size();
        }
        void SetModePrivate(bool mode) { m_mode = mode; }
        bool GetModePrivate() { return m_mode; }

        bool m_mode = false;
        Thread& m_thread;   ///< The target thread for async execution.
    };

    // -------------------------------------------------------------------------
    // Timeout helpers
    // fast_op completes well within the timeout; slow_op deliberately exceeds it.
    // busy_op keeps the worker busy so a timed call is still queued at the timeout.
    // -------------------------------------------------------------------------
    static size_t fast_op(const std::string& data) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return data.size();
    }

    static size_t slow_op(const std::string& data) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        return data.size();
    }

    static void busy_op() {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    // -------------------------------------------------------------------------
    // Main Example
    // -------------------------------------------------------------------------
    void AsyncAPIExample()
    {
        // Thread is local. Safe for loops.
        Thread comm_thread("CommunicationThread");
        comm_thread.CreateThread();

        // Create the communication object associated with the thread.
        auto comm = xmake_shared<Communication>(comm_thread);

        // Test member functions
        // These calls originate on the main thread but execute on 'comm_thread'.
        comm->SetMode(true);
        const bool mode = comm->GetMode();
        comm->SendData("SendData message");
        comm->SendDataV2("SendDataV2 message");
        comm->SendDataV3("SendDataV3 message");

        // Test free functions (using AsyncInvoke helper)
        // Invoking static methods of AsyncApiHelpers on 'comm_thread'.
        (void)AsyncInvoke(&AsyncApiHelpers::set_mode_private, comm_thread, WAIT_INFINITE, true);
        bool mode2 = AsyncInvoke(&AsyncApiHelpers::get_mode_private, comm_thread, WAIT_INFINITE).value_or(false);
        size_t sent = AsyncInvoke(&AsyncApiHelpers::send_data_private, comm_thread, WAIT_INFINITE, std::string("send_data message")).value_or(0);
        cout << "mode=" << mode << " mode2=" << mode2 << " sent=" << sent << endl;

        comm_thread.ExitThread();

        // -------------------------------------------------------------------------
        // Async Timeout
        //
        // WAIT_INFINITE blocks until the target thread responds. A finite timeout
        // lets the caller detect a hung or overloaded thread and act on it.
        //
        // Two ways to check whether the call succeeded or timed out:
        //
        //   1. AsyncInvoke() returns std::optional — empty on timeout.
        //      Preferred when you need the return value: has_value() is unambiguous
        //      even when the real return value could be 0 or false.
        //
        //   2. operator()() + IsSuccess() — returns default Ret{} on timeout.
        //      Useful when the delegate is stored and reused across multiple calls.
        //
        // A call already running when the timeout expires is waited for and counts
        // as success; only a call still queued is abandoned (it never runs).
        // -------------------------------------------------------------------------
        Thread work_thread("WorkThread");
        work_thread.CreateThread();

        constexpr auto kTimeout = std::chrono::milliseconds(50);

        // Fire-and-forget: keeps work_thread busy for 200ms
        auto busy = MakeDelegate(&busy_op, work_thread);

        // Blocks until work_thread has run everything queued before it
        auto drain = [&work_thread]() { (void)AsyncInvoke([]() {}, work_thread, WAIT_INFINITE); };

        // -- Pattern 1: AsyncInvoke() -> std::optional ---------------------------
        auto delegate = MakeDelegate(&slow_op, work_thread, kTimeout);

        // Worker busy -> slow_op is still queued at 50ms -> times out, never runs
        busy.AsyncInvoke();
        auto result = delegate.AsyncInvoke(std::string("hello"));
        if (result.has_value())
            cout << "AsyncInvoke slow_op: success, bytes=" << result.value() << "\n";
        else
            cout << "AsyncInvoke slow_op: timed out after 50ms (not run)\n";
        drain();

        // Worker idle; fast_op sleeps 10ms; timeout is 50ms -> succeeds
        auto delegate2 = MakeDelegate(&fast_op, work_thread, kTimeout);
        auto result2 = delegate2.AsyncInvoke(std::string("hello"));
        if (result2.has_value())
            cout << "AsyncInvoke fast_op: success, bytes=" << result2.value() << "\n";
        else
            cout << "AsyncInvoke fast_op: timed out (unexpected)\n";

        // -- Pattern 2: operator()() + IsSuccess() -------------------------------
        auto delegate3 = MakeDelegate(&slow_op, work_thread, kTimeout);

        // Worker busy -> times out, returns size_t{} (0)
        busy.AsyncInvoke();
        size_t rv = delegate3(std::string("hello"));
        if (delegate3.IsSuccess())
            cout << "operator() slow_op: success, bytes=" << rv << "\n";
        else
            cout << "operator() slow_op: timed out, default return=" << rv << "\n";
        drain();

        work_thread.ExitThread();

        // -- Stopped thread ------------------------------------------------------
        // Posting to a thread that isn't running fails at once (no wait): the call
        // never runs, AsyncInvoke() returns an empty std::optional, and the thread
        // reports THREAD/NOT_RUNNING through dmq::ReportError (the error handler).
        auto result4 = delegate2.AsyncInvoke(std::string("hello"));
        if (result4.has_value())
            cout << "AsyncInvoke on stopped thread: success (unexpected)\n";
        else
            cout << "AsyncInvoke on stopped thread: not run\n";
    }
}
