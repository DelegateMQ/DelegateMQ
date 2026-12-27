#ifndef DMQ_DESKTOP_PRIORITY_STATE_H
#define DMQ_DESKTOP_PRIORITY_STATE_H

/// @file DesktopPriorityState.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief A desktop thread port's priority state (stdlib, Win32, POSIX, Qt):
/// a member of the port's Thread, used only through DesktopPriority.h, which
/// the ports' .cpp files include (it pulls in <windows.h>; this header doesn't).

#include "ThreadPriority.h"
#include <cstdint>
#include <mutex>

namespace dmq::os::detail {

/// One small lock covers the OS id, the band and the OS call that applies it,
/// so StopDesktopPriority() returns only once no SetDesktopPriority() can still
/// reach the id (the OS may reuse it after the thread ends).
struct DesktopPriorityState
{
    std::mutex lock;
    uint64_t id = 0;                                    ///< the running thread's OS id; 0: not running
    ThreadPriority band = ThreadPriority::NORMAL;       ///< the band SetPriority() last stored
    bool bandSet = false;                               ///< false: leave the OS default
};

} // namespace dmq::os::detail

#endif // DMQ_DESKTOP_PRIORITY_STATE_H
