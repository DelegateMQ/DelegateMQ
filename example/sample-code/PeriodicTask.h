#ifndef _PERIODIC_TASK_H
#define _PERIODIC_TASK_H

namespace Example
{
    /// A periodic control loop on its own thread: dmq::ThisThread::sleep_until()
    /// on absolute deadlines (next += period) doesn't drift, where sleep_for()
    /// plus the work drifts by the work time every pass.
    /// @return true if both loops ran every iteration and never woke early.
    bool PeriodicTaskExample();
}

#endif
