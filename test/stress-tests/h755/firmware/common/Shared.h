#ifndef H755_STRESS_SHARED_H
#define H755_STRESS_SHARED_H

/// @file Shared.h
/// @brief SRAM4 shared region (0x38000000, non-cacheable on M7) between
///        Cortex-M7 and Cortex-M4 for the H755 comms stress test.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include <atomic>
#include <cstdint>

namespace h755 {

/// 16 slots of up to 256 bytes per direction (~8.5 KB of SRAM4).
/// Small enough that full-speed bursts genuinely exercise ring backpressure.
using ShmTransport = dmq::transport::ShmRingTransport<16, 256>;

// Hardware semaphores (0 is the boot handshake)
inline constexpr uint32_t HSEM_DOORBELL_M4 = 1; ///< Released by M7: data for M4
inline constexpr uint32_t HSEM_DOORBELL_M7 = 2; ///< Released by M4: data for M7

/// M4 console output ring: M4 writes, M7 drains to USART3 marked [M4].
struct ConsoleRing {
    static constexpr uint32_t SIZE = 4096; // power of 2
    std::atomic<uint32_t> head;
    std::atomic<uint32_t> tail;
    std::atomic<uint32_t> dropped;
    char buf[SIZE];
};

/// M4 fault record, read and printed by M7.
struct M4Fault {
    volatile uint32_t magic;
    volatile uint32_t line;
    char file[64];
    static constexpr uint32_t FAULT_MAGIC = 0x4641554Cu; // "FAUL"
};

struct Shared {
    ShmTransport::ControlBlock block;
    ConsoleRing console;
    M4Fault m4Fault;
};

Shared& GetShared();

} // namespace h755

#endif // H755_STRESS_SHARED_H
