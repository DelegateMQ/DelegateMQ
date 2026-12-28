#ifndef _SYSTEM_LIFECYCLE_H
#define _SYSTEM_LIFECYCLE_H

namespace Example
{
    /// Startup behind a StartGate, and shutdown in source-to-sink order
    /// @return true if every sink was configured before its first reading
    /// (also true when the port has no StartGate and the example is skipped).
    bool SystemLifecycleExample();
}

#endif
