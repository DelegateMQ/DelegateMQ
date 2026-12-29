#ifndef _ISR_TO_THREAD_H
#define _ISR_TO_THREAD_H

namespace Example
{
    /// Interrupt to thread: single events posted with dmq::util::IsrDelegate,
    /// and blocks of samples pushed into a dmq::util::SpscRing. A std::thread
    /// stands in for the interrupt.
    /// @return true if every event and sample was received or counted as
    /// dropped, in order.
    bool IsrToThreadExample();
}

#endif
