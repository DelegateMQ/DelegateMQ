#ifndef DMQ_OS_THREAD_H
#define DMQ_OS_THREAD_H

/// @file OsThread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Includes the selected port's `dmq::os::Thread` (`DMQ_THREAD_*`), for
/// library headers that create a thread of their own; nothing without a thread port.

#include "delegate-mq/delegate/DelegateOpt.h"

#if defined(DMQ_THREAD_STDLIB)
    #include "delegate-mq/port/os/stdlib/StdlibThread.h"
#elif defined(DMQ_THREAD_WIN32)
    #include "delegate-mq/port/os/win32/Win32Thread.h"
#elif defined(DMQ_THREAD_POSIX)
    #include "delegate-mq/port/os/posix/PosixThread.h"
#elif defined(DMQ_THREAD_FREERTOS)
    #include "delegate-mq/port/os/freertos/FreeRTOSThread.h"
#elif defined(DMQ_THREAD_THREADX)
    #include "delegate-mq/port/os/threadx/ThreadXThread.h"
#elif defined(DMQ_THREAD_ZEPHYR)
    #include "delegate-mq/port/os/zephyr/ZephyrThread.h"
#elif defined(DMQ_THREAD_CMSIS_RTOS2)
    #include "delegate-mq/port/os/cmsis-rtos2/CmsisRtos2Thread.h"
#elif defined(DMQ_THREAD_NUTTX)
    #include "delegate-mq/port/os/nuttx/NuttXThread.h"
#elif defined(DMQ_THREAD_QT)
    #include "delegate-mq/port/os/qt/QtThread.h"
#endif

#endif // DMQ_OS_THREAD_H
