#ifndef DMQ_STM32F4_STRESS_CONFIG_H
#define DMQ_STM32F4_STRESS_CONFIG_H

/// @file firmware/DelegateMQConfig.h
/// @brief DelegateMQ configuration for the STM32F4 Discovery stress test.
///
/// Uses DMQ_XALLOCATOR_STATIC_POOLS so every DelegateMQ runtime allocation
/// comes from static .bss pools (0 dynamic heap allocations after startup).

#define DMQ_CUSTOM_FAULT_HANDLER
#define DMQ_LOG_LEVEL               2
#define DMQ_MAX_TIMER_EXPIRED       8
#define DMQ_ISR_DELEGATE_QUEUE_SIZE 32

// UART framed stream sizing (USART6 115200 8N1)
#define DMQ_MAX_MESSAGE_SIZE        512
#define DMQ_UART_MAX_PAYLOAD        512
#define DMQ_UART_RX_RING_SIZE       512
#define DMQ_UART_RECV_TIMEOUT_MS    20
#define DMQ_UART_FRAME_TIMEOUT_MS   500
#define DMQ_UART_TX_TIMEOUT_MS      500

// Static xallocator pools: zero heap allocations during runtime stress
#define DMQ_XALLOCATOR_STATIC_POOLS
#define DMQ_XALLOC_POOL_16          32
#define DMQ_XALLOC_POOL_32          96
#define DMQ_XALLOC_POOL_64          64
#define DMQ_XALLOC_POOL_128         48
#define DMQ_XALLOC_POOL_256         32
#define DMQ_XALLOC_POOL_512         16
#define DMQ_XALLOC_POOL_1024        8
#define DMQ_XALLOC_POOL_2048        4
#define DMQ_XALLOC_POOL_4096        0
#define DMQ_XALLOC_POOL_8192        0
#define DMQ_XALLOC_POOL_16384       0

#endif // DMQ_STM32F4_STRESS_CONFIG_H
