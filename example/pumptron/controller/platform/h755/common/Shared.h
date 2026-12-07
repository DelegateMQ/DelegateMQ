/// @file Shared.h
/// Pumptron on the NUCLEO-H755ZI-Q: what the two cores share in SRAM4
/// (0x38000000, the D3 domain both reach; non-cacheable on the M7). Built
/// into both images.
///
/// - The DataBus link between the controller (Cortex-M4) and the gateway
///   (Cortex-M7): a ShmRingTransport, each core woken by a hardware semaphore
///   (HsemSignal.h). The M7 is side A.
/// - The M4's console: the M4 has no UART of its own, so its printf() output
///   goes into a byte ring the M7 drains to its console, each line marked [M4].
/// - A fault record: a fault on the M4 is written here for the M7 to print.
/// - The temperature sensor's factory calibration, which only the M7 can read
///   (system memory; a read from the M4 is a bus fault).

#ifndef PUMPTRON_H755_SHARED_H
#define PUMPTRON_H755_SHARED_H

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include <atomic>
#include <cstdint>

namespace h755 {

/// 16 slots of up to 512 bytes per direction (a CoreDumpMsg is about 300
/// bytes serialized): about 17 KB of SRAM4
using ShmTransport = dmq::transport::ShmRingTransport<16, 512>;

/// The M4's thread statistics (its ThreadMonitor) on the link to the M7, which
/// passes them to dmq-thread as node "Controller". Not one of Pumptron's
/// topics (common/util/Topology.h): only this platform has it.
inline constexpr const char* M4_THREAD_STATS_TOPIC = "m4/ThreadStats";
inline constexpr dmq::DelegateRemoteId RID_M4_THREAD_STATS = 220;

// Hardware semaphores (0 is the boot handshake)
inline constexpr uint32_t HSEM_DOORBELL_M4 = 1;     ///< Released by the M7: data for the M4
inline constexpr uint32_t HSEM_DOORBELL_M7 = 2;     ///< Released by the M4: data for the M7

/// The M4's console output: single producer (the M4, its writes serialized
/// by Pumptron's Logger), single consumer (the M7's console task). Full: the
/// rest of a write is dropped and counted.
struct ConsoleRing {
    static constexpr uint32_t SIZE = 4096;      // a power of 2
    std::atomic<uint32_t> head;                 // written by the M4
    std::atomic<uint32_t> tail;                 // written by the M7
    std::atomic<uint32_t> dropped;              // written by the M4
    char buf[SIZE];
};

/// A fault on the M4, recorded for the M7 to print
struct M4Fault {
    volatile uint32_t magic;                    // FAULT_MAGIC once recorded
    volatile uint32_t line;
    char file[64];
    static constexpr uint32_t FAULT_MAGIC = 0x4641554C;    // "FAUL"
};

/// The temperature sensor's two factory calibration points, copied by the M7
struct TempCalibration {
    volatile uint32_t valid;                    // 1 once the M7 copied them
    volatile uint16_t cal1;                     // ADC reading at cal1TempC, 16 bits, Vref+ 3.3 V
    volatile uint16_t cal2;                     // ADC reading at cal2TempC
    volatile int32_t cal1TempC;
    volatile int32_t cal2TempC;
};

/// Everything in SRAM4. Not constructed by either core: side A's
/// ShmTransport::Create() initializes the control block, and the M7 clears
/// the rest before it releases the M4 (SharedPrepare()).
struct Shared {
    ShmTransport::ControlBlock block;
    ConsoleRing console;
    M4Fault m4Fault;
    TempCalibration tempCal;
};

/// The shared region, at the start of SRAM4 in both images (the linker
/// scripts' .shared section)
Shared& GetShared();

} // namespace h755

#endif // PUMPTRON_H755_SHARED_H
