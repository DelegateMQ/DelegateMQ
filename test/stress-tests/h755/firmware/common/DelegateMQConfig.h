#ifndef H755_STRESS_DELEGATEMQ_CONFIG_H
#define H755_STRESS_DELEGATEMQ_CONFIG_H

// DelegateMQ configuration for both Cortex-M7 and Cortex-M4 images of the
// NUCLEO-H755ZI-Q Windows <-> M7 <-> M4 comms stress test.

#define DMQ_DEFAULT_DISPATCH_TIMEOUT      2
#define DMQ_MAX_TIMER_EXPIRED             8
#define DMQ_SIGNAL_SBO_COUNT              4
#define DMQ_DEFAULT_QUEUE_SIZE            32
#define DMQ_MAX_WATCHDOG_THREADS          8
#define DMQ_SEQ_HISTORY_SIZE              4
#define DMQ_MAX_PARTICIPANTS              6
#define DMQ_TRANSPORT_MONITOR_MAX_PENDING 16
#define DMQ_NETWORK_NODE_MAX_PEERS        2
#define DMQ_NETWORK_NODE_MAX_TOPICS       8

// 1024 words = 4 KB per FreeRTOS thread on STM32 (default 4096 = 16 KB)
#define DMQ_FREERTOS_STACK_WORDS          1024

// Unique per core (M7 = 7, M4 = 4, Host = 0)
#if defined(CORE_CM7)
    #define DMQ_NODE_ID 7
#else
    #define DMQ_NODE_ID 4
#endif

#endif // H755_STRESS_DELEGATEMQ_CONFIG_H
