#ifndef _DELEGATEMQ_CONFIG_H
#define _DELEGATEMQ_CONFIG_H

// ESP32-S3 Comms + Dual-Core SMP + ISR Stress Test configuration.
// Uses heap-backed xallocator (DMQ_ALLOCATOR) to stress fixed-block allocation
// across both Xtensa cores simultaneously.

#define DMQ_DEFAULT_DISPATCH_TIMEOUT      500
#define DMQ_MAX_TIMER_EXPIRED             16
#define DMQ_SIGNAL_SBO_COUNT              4
#define DMQ_DEFAULT_QUEUE_SIZE            32
#define DMQ_MAX_WATCHDOG_THREADS          8
#define DMQ_SEQ_HISTORY_SIZE              16
#define DMQ_MAX_PARTICIPANTS              4
#define DMQ_TRANSPORT_MONITOR_MAX_PENDING 32
#define DMQ_NETWORK_NODE_MAX_PEERS        1
#define DMQ_NETWORK_NODE_MAX_TOPICS       8
#define DMQ_NODE_ID                       1

#endif // _DELEGATEMQ_CONFIG_H
