/**
 * @file SignalSlotNoHeap.cpp
 * @brief Signal use on embedded targets: where Signal touches the heap, and
 * how to keep it off the hot path (or off the system heap entirely).
 *
 * @details
 * Where a Signal allocates:
 * - **Construction:** one small state block (the subscriber list).
 * - **Connect():** a copy of the delegate and a list node. Connect at startup,
 *   not per event.
 * - **Emit (operator()):** nothing for up to `DMQ_SIGNAL_SBO_COUNT` (default 8)
 *   subscribers: the emit copies the subscriber list into a fixed array, so it
 *   can call them without holding the lock. More subscribers than that
 *   allocate on every emit.
 * - **The target:** a free function, static function or member function
 *   delegate is fixed-size; a lambda with a large capture is wrapped in a
 *   std::function, which may allocate.
 *
 * So with connections made at startup, at most `DMQ_SIGNAL_SBO_COUNT`
 * subscribers per signal and function-pointer or member targets, emitting a
 * signal never allocates. Build with `DMQ_ALLOCATOR` (plus
 * `DMQ_XALLOCATOR_STATIC_POOLS`) and the remaining allocations come from
 * fixed-block pools instead of the system heap; see "No Heap After Startup" in
 * docs/SAFETY.md.
 *
 * Two placements are shown: a Signal as a local (or member) variable, and as a
 * static. Signal is thread-safe either way; neither needs a shared_ptr.
 *
 * @see https://github.com/DelegateMQ/DelegateMQ
 */

#include "SignalSlotNoHeap.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    // ============================================================================
    // SHARED SUBSCRIBER FUNCTION
    // A free function: the delegate holds a function pointer, fixed size, no
    // std::function.
    // ============================================================================
    static void MySubscriber(int value) {
        cout << "[Subscriber] Received value: " << value << endl;
    }


    // ============================================================================
    // APPROACH 1: Signal as a local or member variable
    // No shared_ptr management required. Construction allocates the subscriber
    // list's state block; Connect() allocates once; the emits below don't.
    // ============================================================================
    void SignalSlotMemberExample()
    {
        cout << "\n=== Approach 1: Signal as Plain Member Variable ===" << endl;

        // Declare Signal directly — no make_shared, no shared_ptr.
        Signal<void(int)> mySignal;

        cout << "[Info] Signal at address: " << (void*)&mySignal << endl;

        // Connect and fire
        ScopedConnection conn = mySignal.Connect(MakeDelegate(&MySubscriber));

        cout << "[Main] Broadcasting 10..." << endl;
        mySignal(10);

        conn.Disconnect();
        mySignal(99); // Not heard — safely ignored.

        cout << "=== Done ===" << endl;
    }


    // ============================================================================
    // APPROACH 2: Signal as a static variable
    // The same, with static lifetime: the Signal object is in static storage,
    // and its state block is allocated once, the first time through.
    // ============================================================================
    void SignalSlotNoHeapExample()
    {
        cout << "\n=== Approach 2: Signal as Static Variable ===" << endl;

        // Static Signal: the object itself is in static storage
        static Signal<void(int)> mySignal;

        cout << "[Info] Signal at static address: " << (void*)&mySignal << endl;

        // Connect a free function (Connect() allocates the stored copy; the emit doesn't)
        auto conn = mySignal.Connect(MakeDelegate(&MySubscriber));

        cout << "[Main] Broadcasting 42..." << endl;
        mySignal(42);

        cout << "=== Done ===" << endl;
    }

} // namespace Example
