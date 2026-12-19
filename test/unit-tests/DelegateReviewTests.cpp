// Regression tests for the fixes from the full review of src/delegate-mq/delegate/
// (issue #33). Each block names the finding it covers.

#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace dmq;
using namespace dmq::os;

namespace {

// Error events captured while a test block runs
struct Captured {
    dmq::ErrorSource source;
    int code;
    int aux;
};

std::mutex g_captureMutex;
std::vector<Captured> g_captured;

void Capture(const dmq::ErrorEvent& e) {
    std::lock_guard<std::mutex> lock(g_captureMutex);
    g_captured.push_back(Captured{ e.source, e.code, e.aux });
}

void ResetCapture() {
    std::lock_guard<std::mutex> lock(g_captureMutex);
    g_captured.clear();
}

size_t CountCaptured(dmq::ErrorSource source, int code) {
    std::lock_guard<std::mutex> lock(g_captureMutex);
    size_t n = 0;
    for (const auto& c : g_captured) {
        if (c.source == source && c.code == code)
            ++n;
    }
    return n;
}

class FailingTransport : public dmq::transport::ITransport {
public:
    int Send(const dmq::ByteWriter&, const dmq::transport::DmqHeader&) override { return -9; }
    int Receive(dmq::ByteReader&, dmq::transport::DmqHeader&) override { return RECEIVE_NO_DATA; }
};

class FailingDispatcher : public dmq::IDispatcher {
public:
    int Dispatch(dmq::ByteWriter&, dmq::DelegateRemoteId, uint16_t* = nullptr) override { return -9; }
};

void ReceiverFunc(int) {}

class Target {
public:
    int Get() { ++calls; return 42; }
    void Set(int) { ++calls; }
    std::atomic<int> calls{ 0 };
};

int g_syncCalls = 0;
std::atomic<int> g_asyncCalls{ 0 };

class Counter {
public:
    void OnSync(int) { ++g_syncCalls; }
    void OnAsync(int) { ++g_asyncCalls; }
};

int g_ptrPtrSeen = 0;
void ReadConstPtrPtr(int* const* pp) { g_ptrPtrSeen = (pp && *pp) ? **pp : -1; }

// Blocks the worker thread until released, so a following message stays queued
std::atomic<bool> g_release{ false };
std::atomic<bool> g_blocked{ false };
void BlockWorker() {
    g_blocked = true;
    while (!g_release.load())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    g_blocked = false;
}

// Polls cond for up to 5 s
template <class F>
bool WaitFor(F cond) {
    for (int i = 0; i < 5000; i++) {
        if (cond())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void Noop() {}

// A3: the target replaces the inner pointer with one the library didn't allocate
int g_staticInt = 99;
std::atomic<int> g_overwriteSeen{ 0 };
void OverwritePtrPtr(int** pp) {
    g_overwriteSeen = **pp;
    *pp = &g_staticInt;
}

// M6: a move-only argument forwarded through unicast and multicast delegates
int g_moveOnlySeen = 0;
void TakeMoveOnly(std::unique_ptr<int> p) { g_moveOnlySeen = p ? *p : -1; }

// B4: a serializer whose Read() always fails, as on bad wire data
class FailingReadSerializer : public dmq::ISerializer<void(int)> {
public:
    dmq::ByteWriter& Write(dmq::ByteWriter& os, const int&) override { return os; }
    dmq::ByteReader& Read(dmq::ByteReader& is, int&) override { is.setfail(); return is; }
};

std::atomic<int> g_receiverCalls{ 0 };
void CountingReceiver(int) { ++g_receiverCalls; }

} // namespace

void DelegateReviewTests()
{
    const dmq::ErrorHandler saved = dmq::GetErrorHandler();
    dmq::SetErrorHandler(&Capture);

    Thread worker("DelegateReviewTests");
    worker.CreateThread();

    // B1: a remote error handler that sends again on the same channel. The
    // handler used to run under the channel's send mutex: a self-deadlock.
    {
        ResetCapture();
        FailingTransport transport;
        dmq::serialization::serializer::Serializer<void(int)> ser;
        dmq::RemoteChannel<void(int)> ch(transport, ser, 401);
        int handlerCalls = 0;
        ch.SetErrorHandler(dmq::MakeDelegate(std::function<void(dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux)>(
            [&](dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux) {
                if (++handlerCalls == 1)
                    ch(2);      // resend once from inside the handler
            })));
        ch(1);
        DMQ_ASSERT_TRUE(handlerCalls == 2);
        DMQ_ASSERT_TRUE(CountCaptured(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_DISPATCH)) == 2);
    }

#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)
    // B2: with no handler, a dispatch error throws once and is reported once,
    // with its aux code (it was caught by the dispatch try and reported again)
    {
        ResetCapture();
        FailingDispatcher dispatcher;
        dmq::serialization::serializer::Serializer<void(int)> ser;
        dmq::ByteWriter stream;
        DelegateFreeRemote<void(int)> remote(402);
        remote.SetDispatcher(&dispatcher);
        remote.SetSerializer(&ser);
        remote.SetStream(&stream);
        int throws = 0;
        try { remote(1); }
        catch (const std::runtime_error&) { ++throws; }
        DMQ_ASSERT_TRUE(throws == 1);
        std::lock_guard<std::mutex> lock(g_captureMutex);
        DMQ_ASSERT_TRUE(g_captured.size() == 1);
        DMQ_ASSERT_TRUE(g_captured[0].code == static_cast<int>(dmq::DelegateError::ERR_DISPATCH));
        DMQ_ASSERT_TRUE(g_captured[0].aux == -9);
    }
#endif

    // B3: a UnicastDelegate target that clears its own container keeps running
    // on a live callable (its captures were freed mid-call before)
    {
        UnicastDelegate<void()> uni;
        auto text = std::make_shared<std::string>("still alive after Clear()");
        size_t seen = 0;
        uni = MakeDelegate(std::function<void()>([&uni, text, &seen]() {
            uni.Clear();
            seen = text->size();    // reads a capture after the clear
        }));
        uni();
        DMQ_ASSERT_TRUE(uni.Empty());
        DMQ_ASSERT_TRUE(seen == text->size());
    }

    // B4: a receiver with no target reports ERR_NO_TARGET and Invoke() returns false
    {
        ResetCapture();
        dmq::serialization::serializer::Serializer<void(int)> ser;
        DelegateFreeRemote<void(int)> receiver(403);    // sender-side: nothing bound
        receiver.SetSerializer(&ser);
        receiver.SetErrorHandler(MakeDelegate(std::function<void(dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux)>(
            [](dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux) {})));
        const char bytes[4] = { 0, 0, 0, 1 };
        dmq::ByteReader is(bytes, sizeof(bytes));
        DMQ_ASSERT_TRUE(!receiver.Invoke(is));
        DMQ_ASSERT_TRUE(CountCaptured(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_NO_TARGET)) == 1);
    }

    // B5: a serializer but no stream is ERR_BUFFER, not ERR_NO_SERIALIZER
    {
        ResetCapture();
        dmq::serialization::serializer::Serializer<void(int)> ser;
        DelegateFreeRemote<void(int)> remote(ReceiverFunc, 404);
        remote.SetSerializer(&ser);
        remote.SetErrorHandler(MakeDelegate(std::function<void(dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux)>(
            [](dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux) {})));
        remote(1);
        DMQ_ASSERT_TRUE(CountCaptured(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_BUFFER)) == 1);
        DMQ_ASSERT_TRUE(remote.GetError() == dmq::DelegateError::ERR_BUFFER);
        DMQ_ASSERT_TRUE(remote.GetError() == dmq::DelegateError::SUCCESS);
    }

    // A1: an async-wait call bound to a shared_ptr whose object dies while the
    // call is queued fails; it reported success with a default value before
    {
        g_release = false;
        auto block = MakeDelegate(&BlockWorker, worker);
        block();
        DMQ_ASSERT_TRUE(WaitFor([]() { return g_blocked.load(); }));
        auto obj = std::make_shared<Target>();
        DelegateMemberAsyncWaitSp<Target, int()> waitDel(obj, &Target::Get, worker, WAIT_INFINITE);
        std::optional<int> result = 7;
        std::thread caller([&]() { result = waitDel.AsyncInvoke(); });
        // The call must be in the worker's queue before the object dies, or it
        // fails at the caller's Empty() check without testing the fix
        DMQ_ASSERT_TRUE(WaitFor([&]() { return worker.GetQueueSize() > 0; }));
        std::weak_ptr<Target> watch = obj;
        obj.reset();
        DMQ_ASSERT_TRUE(watch.expired());
        g_release = true;
        caller.join();
        DMQ_ASSERT_TRUE(!result.has_value());
        DMQ_ASSERT_TRUE(!waitDel.IsSuccess());
    }

    // M1: a DelegateMemberSp bound to a live object with a null function is
    // Empty() and calling it does nothing (it called through a null pointer)
    {
        auto obj = std::make_shared<Target>();
        DelegateMemberSp<Target, int()> d(obj, static_cast<int (Target::*)()>(nullptr));
        DMQ_ASSERT_TRUE(d.Empty());
        DMQ_ASSERT_TRUE(d() == 0);
        DMQ_ASSERT_TRUE(obj->calls == 0);
    }

    // A11: two expired DelegateMemberSp bound to different objects aren't equal
    {
        auto a = std::make_shared<Target>();
        auto b = std::make_shared<Target>();
        DelegateMemberSp<Target, int()> da(a, &Target::Get);
        DelegateMemberSp<Target, int()> db(b, &Target::Get);
        DelegateMemberSp<Target, int()> da2(a, &Target::Get);
        a.reset();
        b.reset();
        DMQ_ASSERT_TRUE(!(da == db));
        DMQ_ASSERT_TRUE(da == da2);
    }

    // A2: Equal() compares the exact delegate class, so removing the async
    // delegate removes it, not the sync delegate for the same target
    {
        Counter counter;
        g_syncCalls = 0;
        g_asyncCalls = 0;
        auto syncDel = MakeDelegate(&counter, &Counter::OnSync);
        auto asyncDel = MakeDelegate(&counter, &Counter::OnSync, worker);
        DMQ_ASSERT_TRUE(!(syncDel == asyncDel));
        DMQ_ASSERT_TRUE(!(static_cast<const DelegateBase&>(syncDel) == asyncDel));
        DMQ_ASSERT_TRUE(!(static_cast<const DelegateBase&>(asyncDel) == syncDel));

        MulticastDelegate<void(int)> multi;
        multi += syncDel;
        multi += asyncDel;
        multi -= asyncDel;
        DMQ_ASSERT_TRUE(multi.Size() == 1);
        multi(1);
        DMQ_ASSERT_TRUE(g_syncCalls == 1);     // the sync one is the one left
        MakeDelegate(&Noop, worker, WAIT_INFINITE)();  // drain the worker
        DMQ_ASSERT_TRUE(g_syncCalls == 1);
    }

    // B10: Size()/Empty() during a broadcast don't count a removed delegate
    {
        MulticastDelegate<void()> multi;
        size_t sizeInside = 99;
        bool emptyInside = false;
        // A free-function target removes itself, then checks the size
        static MulticastDelegate<void()>* s_multi = nullptr;
        static size_t* s_size = nullptr;
        static bool* s_empty = nullptr;
        struct Self {
            static void Run() {
                *s_multi -= MakeDelegate(&Self::Run);
                *s_size = s_multi->Size();
                *s_empty = s_multi->Empty();
            }
        };
        s_multi = &multi;
        s_size = &sizeInside;
        s_empty = &emptyInside;
        multi += MakeDelegate(&Self::Run);
        multi();
        DMQ_ASSERT_TRUE(sizeInside == 0);
        DMQ_ASSERT_TRUE(emptyInside);
        DMQ_ASSERT_TRUE(multi.Empty());
    }

    // A10: an async-wait call on its own target thread fails at once with
    // THREAD/WOULD_DEADLOCK, instead of blocking until the timeout
    {
        ResetCapture();
        auto obj = std::make_shared<Target>();
        auto inner = MakeDelegate(obj.get(), &Target::Get, worker, WAIT_INFINITE);
        bool innerSuccess = true;
        auto outer = MakeDelegate(std::function<void()>([&]() {
            (void)inner();
            innerSuccess = inner.IsSuccess();
        }), worker, std::chrono::seconds(5));
        outer();
        DMQ_ASSERT_TRUE(outer.IsSuccess());
        DMQ_ASSERT_TRUE(!innerSuccess);
        DMQ_ASSERT_TRUE(obj->calls == 0);
        DMQ_ASSERT_TRUE(CountCaptured(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::WOULD_DEADLOCK)) == 1);
    }

    // A7 and M11: GetRetVal() after a failed call returns a default value (it
    // asserted under DMQ_ASSERTS), and Clear() resets IsSuccess()
    {
        auto obj = std::make_shared<Target>();
        auto getter = MakeDelegate(obj.get(), &Target::Get, worker, WAIT_INFINITE);
        DMQ_ASSERT_TRUE(getter() == 42);
        DMQ_ASSERT_TRUE(getter.IsSuccess());
        getter.Clear();
        DMQ_ASSERT_TRUE(!getter.IsSuccess());
        DMQ_ASSERT_TRUE(getter.GetRetVal() == 0);
    }

    // M2: an int* const* argument to a non-blocking async call is copied two
    // levels deep; only the inner pointer (to the caller's stack) was copied
    {
        g_ptrPtrSeen = 0;
        g_release = false;
        MakeDelegate(&BlockWorker, worker)();
        {
            int value = 1234;
            int* inner = &value;
            int* const* pp = &inner;
            MakeDelegate(&ReadConstPtrPtr, worker)(pp);
            value = -5;         // the caller's data changes before the call runs
            inner = nullptr;
        }
        g_release = true;
        MakeDelegate(&Noop, worker, WAIT_INFINITE)();
        DMQ_ASSERT_TRUE(g_ptrPtrSeen == 1234);
    }

    // M8: MakeDelegate() takes a noexcept lambda
    {
        int hits = 0;
        auto lambda = [&hits](int i) noexcept { hits += i; };
        auto d = MakeDelegate(lambda);
        d(3);
        auto da = MakeDelegate(lambda, worker, WAIT_INFINITE);
        da(4);
        DMQ_ASSERT_TRUE(hits == 7);
    }

    // A8: a one-shot semaphore destroyed as soon as the wait returns, while
    // the signalling thread may still be in Signal(): it notified after
    // releasing its lock, so the notify could touch the destroyed semaphore
    for (int i = 0; i < 200; i++) {
        auto sema = std::make_unique<dmq::Semaphore>();
        std::thread signaller([s = sema.get()]() { s->Signal(); });
        DMQ_ASSERT_TRUE(sema->Wait(std::chrono::seconds(5)));
        sema.reset();
        signaller.join();
    }

    // A3: a non-blocking T** call whose target points the inner pointer at a
    // static: the library frees only its own copy (it freed the static)
    {
        g_overwriteSeen = 0;
        int value = 55;
        int* inner = &value;
        MakeDelegate(&OverwritePtrPtr, worker)(&inner);
        MakeDelegate(&Noop, worker, WAIT_INFINITE)();
        DMQ_ASSERT_TRUE(g_overwriteSeen == 55);
        DMQ_ASSERT_TRUE(inner == &value);       // the caller's pointer is its own
        DMQ_ASSERT_TRUE(g_staticInt == 99);
    }

    // A4: an async or blocking delegate with no thread (bound through its sync
    // base class) reports THREAD/NOT_RUNNING and doesn't call the target
    {
        ResetCapture();
        g_receiverCalls = 0;
        DelegateFreeAsync<void(int)> async;
        static_cast<DelegateFree<void(int)>&>(async).Bind(&CountingReceiver);
        DMQ_ASSERT_TRUE(!async.Empty());
        async(1);
        DelegateFreeAsyncWait<void(int)> wait;
        static_cast<DelegateFree<void(int)>&>(wait).Bind(&CountingReceiver);
        wait(2);
        DMQ_ASSERT_TRUE(!wait.IsSuccess());
        DMQ_ASSERT_TRUE(g_receiverCalls == 0);
        DMQ_ASSERT_TRUE(CountCaptured(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::NOT_RUNNING)) == 2);
    }

    // B4: a receiver whose arguments fail to deserialize reports ERR_DESERIALIZE,
    // doesn't call the target, and Invoke() returns false (it returned true)
    {
        ResetCapture();
        g_receiverCalls = 0;
        FailingReadSerializer ser;
        DelegateFreeRemote<void(int)> receiver(CountingReceiver, 405);
        receiver.SetSerializer(&ser);
        receiver.SetErrorHandler(MakeDelegate(std::function<void(dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux)>(
            [](dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux) {})));
        const char bytes[4] = { 0, 0, 0, 1 };
        dmq::ByteReader is(bytes, sizeof(bytes));
        DMQ_ASSERT_TRUE(!receiver.Invoke(is));
        DMQ_ASSERT_TRUE(g_receiverCalls == 0);
        DMQ_ASSERT_TRUE(CountCaptured(dmq::ErrorSource::REMOTE, static_cast<int>(dmq::DelegateError::ERR_DESERIALIZE)) == 1);
    }

    // M5: Signal::Connect() of a UnicastDelegateSafe takes a copy under its lock
    // (GetDelegateShared()), and an empty one connects nothing
    {
        g_receiverCalls = 0;
        UnicastDelegateSafe<void(int)> safe;
        DMQ_ASSERT_TRUE(!safe.GetDelegateShared());
        safe = MakeDelegate(&CountingReceiver);
        auto shared = safe.GetDelegateShared();
        DMQ_ASSERT_TRUE(shared != nullptr);

        Signal<void(int)> signal;
        dmq::ScopedConnection conn = signal.Connect(safe);
        DMQ_ASSERT_TRUE(conn.IsConnected());
        safe.Clear();                           // the signal holds its own copy
        signal(1);
        DMQ_ASSERT_TRUE(g_receiverCalls == 1);

        dmq::ScopedConnection none = signal.Connect(safe);
        DMQ_ASSERT_TRUE(!none.IsConnected());
    }

    // M6: a move-only argument is forwarded through UnicastDelegate,
    // UnicastDelegateSafe and Broadcast() (copied before, which didn't compile)
    {
        UnicastDelegate<void(std::unique_ptr<int>)> uni;
        uni = MakeDelegate(&TakeMoveOnly);
        g_moveOnlySeen = 0;
        uni(std::make_unique<int>(11));
        DMQ_ASSERT_TRUE(g_moveOnlySeen == 11);
        uni.Broadcast(std::make_unique<int>(12));
        DMQ_ASSERT_TRUE(g_moveOnlySeen == 12);

        UnicastDelegateSafe<void(std::unique_ptr<int>)> safe;
        safe = MakeDelegate(&TakeMoveOnly);
        safe(std::make_unique<int>(13));
        DMQ_ASSERT_TRUE(g_moveOnlySeen == 13);
        safe.Broadcast(std::make_unique<int>(14));
        DMQ_ASSERT_TRUE(g_moveOnlySeen == 14);
    }

    // M12.2: async and remote free delegates for the same function but another
    // thread, timeout or remote ID are different std::set keys, as == says
    {
        Thread other("DelegateReviewTestsOther");
        other.CreateThread();
        std::set<DelegateFreeAsync<void(int)>> asyncSet;
        asyncSet.insert(DelegateFreeAsync<void(int)>(&CountingReceiver, worker));
        asyncSet.insert(DelegateFreeAsync<void(int)>(&CountingReceiver, other));
        asyncSet.insert(DelegateFreeAsync<void(int)>(&CountingReceiver, worker));
        DMQ_ASSERT_TRUE(asyncSet.size() == 2);

        std::set<DelegateFreeAsyncWait<void(int)>> waitSet;
        waitSet.insert(DelegateFreeAsyncWait<void(int)>(&CountingReceiver, worker, std::chrono::milliseconds(10)));
        waitSet.insert(DelegateFreeAsyncWait<void(int)>(&CountingReceiver, worker, std::chrono::milliseconds(20)));
        waitSet.insert(DelegateFreeAsyncWait<void(int)>(&CountingReceiver, other, std::chrono::milliseconds(10)));
        DMQ_ASSERT_TRUE(waitSet.size() == 3);

        std::set<DelegateFreeRemote<void(int)>> remoteSet;
        remoteSet.insert(DelegateFreeRemote<void(int)>(406));
        remoteSet.insert(DelegateFreeRemote<void(int)>(407));
        remoteSet.insert(DelegateFreeRemote<void(int)>(CountingReceiver, 406));
        DMQ_ASSERT_TRUE(remoteSet.size() == 3);
        other.ExitThread();
    }

    // A11.3: a const member function binds to an async-wait delegate without a
    // timeout (WAIT_INFINITE), like a non-const one
    {
        struct ConstTarget { int Get() const { return 5; } };
        ConstTarget target;
        DelegateMemberAsyncWait<ConstTarget, int()> d(&target, &ConstTarget::Get, worker);
        DMQ_ASSERT_TRUE(d == (DelegateMemberAsyncWait<ConstTarget, int()>(&target, &ConstTarget::Get, worker, WAIT_INFINITE)));
        DMQ_ASSERT_TRUE(d() == 5);
    }

    worker.ExitThread();
    dmq::SetErrorHandler(saved);
    std::cout << "DelegateReviewTests PASSED!" << std::endl;
}
