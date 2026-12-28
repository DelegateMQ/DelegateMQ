#ifndef SIGNAL_SLOT_NO_HEAP_H
#define SIGNAL_SLOT_NO_HEAP_H

namespace Example
{
    /// @brief Demonstrates Signal as a local variable (allocation-free emits); a class member works the same way.
    void SignalSlotMemberExample();

    /// @brief Demonstrates Signal as a static variable (allocation-free emits).
    void SignalSlotNoHeapExample();
}

#endif // SIGNAL_SLOT_NO_HEAP_H