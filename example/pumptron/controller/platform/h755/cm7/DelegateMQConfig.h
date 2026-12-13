#ifndef _DELEGATEMQ_CONFIG_H
#define _DELEGATEMQ_CONFIG_H

// Route every printf (app + DelegateMQ library) through a FreeRTOS mutex.
#include "util/Logger.h"

// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: the gateway between the GUI
// (Ethernet) and the controller on the Cortex-M4 (shared memory). The
// controller's limits (controller/DelegateMQConfig.h, which the M4 uses),
// raised for two links and the tools: more DataBus participants, topics and
// threads.

#define DMQ_DEFAULT_DISPATCH_TIMEOUT    2
#define DMQ_MAX_TIMER_EXPIRED           8
#define DMQ_SIGNAL_SBO_COUNT            4
#define DMQ_DEFAULT_QUEUE_SIZE          32
#define DMQ_MAX_MONITOR_THREADS         10
#define DMQ_SEQ_HISTORY_SIZE            4
#define DMQ_MAX_PARTICIPANTS            10
#define DMQ_TRANSPORT_MONITOR_MAX_PENDING 16
#define DMQ_NETWORK_NODE_MAX_PEERS      2
#define DMQ_NETWORK_NODE_MAX_TOPICS     12
// 1024 words = 4 KB per FreeRTOS thread on STM32 (default 4096 = 16 KB); peak use is ~1.6 KB
#define DMQ_FREERTOS_STACK_WORDS        1024

// Unique per Pumptron node (controller 1, gui 2, this gateway 3): receivers
// filter retried duplicates per (node ID, remote ID).
#define DMQ_NODE_ID                     3

#endif // _DELEGATEMQ_CONFIG_H
