/// @file amp.h
/// NUCLEO-H755ZI-Q: the link between the two cores, shared by both images.
///
/// The Cortex-M7 (side A) calls SetBlink(Command) on the Cortex-M4 (side B),
/// which answers with Telemetry, through a ShmRingTransport whose rings are in
/// SRAM4 (D3 domain, 0x38000000), the memory both cores reach. The same code
/// as the desktop sample transport/shm-ring, where two processes share a file
/// mapping: here two cores share a RAM.
///
/// Each core rings the other's doorbell with a hardware semaphore (HSEM): a
/// release of HSEM_DOORBELL_M4 interrupts the M4, one of HSEM_DOORBELL_M7 the
/// M7 (dmq::transport::Stm32HsemSignal, port/transport/shm-ring/Stm32HsemSignal.h).
/// HSEM 0 is the boot handshake (main.c on both cores).
///
/// Arguments are copied as raw bytes (raw::Serializer): both images come from
/// the same compiler with the same ABI, and the messages are plain structs of
/// fixed-width fields.

#ifndef H755_AMP_H
#define H755_AMP_H

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include <cstdint>

namespace amp {

/// The transport on both cores: 16 slots of up to 256 bytes per direction
/// (DMQ_SHM_SLOT_COUNT, DMQ_SHM_MAX_PAYLOAD), about 9 KB of SRAM4
using Transport = dmq::transport::ShmRingTransport<>;

// Hardware semaphores (0 is the boot handshake)
inline constexpr uint32_t HSEM_DOORBELL_M4 = 1;     ///< Released by the M7: data for the M4
inline constexpr uint32_t HSEM_DOORBELL_M7 = 2;     ///< Released by the M4: data for the M7

/// M7 -> M4: blink LD2 with this period. Answered with Telemetry.
struct Command {
    uint32_t seq;
    uint32_t blinkMs;
    uint32_t sentCycles;    ///< M7 cycle count when sent; echoed for the round trip
};

/// M4 -> M7: the answer to a Command
struct Telemetry {
    uint32_t seq;           ///< The Command this answers
    uint32_t blinkMs;       ///< The period LD2 now blinks at
    uint32_t commandsRun;   ///< Commands the M4 has run so far
    uint32_t m4UptimeMs;    ///< M4's FreeRTOS tick count
    uint32_t sentCycles;    ///< Command::sentCycles, echoed
};

inline constexpr dmq::DelegateRemoteId SET_BLINK_ID = 1;   ///< M7 -> M4
inline constexpr dmq::DelegateRemoteId TELEMETRY_ID = 2;   ///< M4 -> M7

/// Where a fault on the M4 is recorded for the M7 to print: the M4 has no
/// console of its own
struct M4Fault {
    volatile uint32_t magic;            ///< FAULT_MAGIC once a fault is recorded
    volatile uint32_t line;
    char file[64];
    static constexpr uint32_t FAULT_MAGIC = 0x4641554C;    // "FAUL"
};

/// Everything in SRAM4. Not constructed by either core: side A's
/// Transport::Create() initializes the control block, and the M7 clears the
/// fault record and the error count before it releases the M4 (AmpPrepare()).
struct Shared {
    Transport::ControlBlock block;
    M4Fault m4Fault;
    /// Telemetry sends that failed on the M4 (its RemoteChannel's error
    /// handler counts them; one writer, the M4's link task). The M7 checks it.
    volatile uint32_t m4SendErrors;
};

/// The shared region, at the start of SRAM4 in both images (the linker
/// scripts' .shared section, see common/amp_shared.cpp)
Shared& GetShared();

} // namespace amp

#endif // H755_AMP_H
