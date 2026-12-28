#ifndef _SCATTER_GATHER_H
#define _SCATTER_GATHER_H

namespace Example
{
    /// Dispatch work to multiple threads in parallel and collect all results.
    /// @return true if both the sequential and the scatter-gather runs returned the expected values.
    bool ScatterGatherExample();
}

#endif
