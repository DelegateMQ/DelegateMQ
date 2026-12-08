#ifndef STM32F4_STRESS_PROTOCOL_H
#define STM32F4_STRESS_PROTOCOL_H

/// @file common/StressProtocol.h
/// @brief Shared wire protocol for the STM32F4 Discovery (STM32F407VG)
///        Windows/Linux Host <-> USART6/COM3 FreeRTOS + 1 kHz HW Timer ISR
///        + Static-Pool Zero-Heap DelegateMQ stress test.
///
/// Pipeline:
///   Host (SerialTransport, COM3 115200 8N1)
///     <==> STM32F407VG USART6 IRQ (Stm32UartTransport / FramedStreamTransport)
///            -> UartRxTask -> DataBus ("f4/ping")
///            -> WorkerA / WorkerB (even/odd seq, FullPolicy::TIMEOUT)
///            -> verify Ping CRC, XOR payload ^ 0xA5, recompute CRC, stamp stats
///            -> DataBus ("f4/pong") -> NetTxThread -> Stm32UartTransport -> Host
///          + TIM6 1 kHz HW Timer IRQ -> IsrDelegate + SpscRing<uint32_t, 64>
///            -> IsrDrainTask -> IsrWorker

#include "delegate-mq/DelegateMQ.h"

#include <array>
#include <cstdint>

namespace stm32f4stress {

constexpr int      DEFAULT_BAUD = 115200;

// DelegateMQ remote IDs
constexpr dmq::DelegateRemoteId RID_CONTROL     = 100;
constexpr dmq::DelegateRemoteId RID_CONTROL_ACK = 101;
constexpr dmq::DelegateRemoteId RID_PING        = 102;
constexpr dmq::DelegateRemoteId RID_PONG        = 103;

// DataBus topic names
constexpr const char* TOPIC_CONTROL     = "f4/control";
constexpr const char* TOPIC_CONTROL_ACK = "f4/control_ack";
constexpr const char* TOPIC_PING        = "f4/ping";
constexpr const char* TOPIC_PONG        = "f4/pong";
constexpr const char* TOPIC_WORK_A      = "f4/work_a";
constexpr const char* TOPIC_WORK_B      = "f4/work_b";

// Control commands
constexpr uint32_t CMD_START = 1;
constexpr uint32_t CMD_STOP  = 2;

// Packet flags
constexpr uint32_t FLAG_F4_BACKPRESSURE = 0x01u;
constexpr uint32_t FLAG_F4_TRANSFORMED  = 0x02u;

// 32-byte deterministic payload (keeps framed UART packets ~100 bytes -> ~100+ rt/s at 115200 baud)
constexpr size_t PAYLOAD_SIZE = 32;

inline uint32_t Fnv1a32(const uint8_t* data, size_t len, uint32_t seed = 2166136261u)
{
    uint32_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

inline uint8_t PatternByte(uint32_t seq, size_t idx)
{
    return static_cast<uint8_t>(((seq * 31u) ^ (static_cast<uint32_t>(idx) * 17u) ^ 0x5Au) & 0xFFu);
}

/// Host -> STM32F4 session control (START / STOP)
struct StressControl : public serialize::I
{
    uint32_t sessionId = 0;
    uint32_t command   = 0;
    uint32_t seq       = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, sessionId);
        ms.write(os, command);
        ms.write(os, seq);
        return os;
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        ms.read(is, command);
        ms.read(is, seq);
        return is;
    }
};

/// STM32F4 -> Host session control ACK with full board health & zero-heap telemetry
struct StressControlAck : public serialize::I
{
    uint32_t sessionId         = 0;
    uint32_t command           = 0;
    uint32_t rxCount           = 0;
    uint32_t txCount           = 0;
    uint32_t workerACount      = 0;
    uint32_t workerBCount      = 0;
    uint32_t isrCount          = 0;
    uint32_t ringCount         = 0;
    uint32_t isrOrderErr       = 0;
    uint32_t isrContextErr     = 0;
    uint32_t isrDropped        = 0;
    uint32_t crcErr            = 0;
    uint32_t uartRecvErr       = 0;
    uint32_t uartSendErr       = 0;
    uint32_t uartRxOverflow    = 0;
    uint32_t uartLineErr       = 0;   ///< UART hardware errors (noise, framing, overrun)
    uint32_t queueDrop         = 0;
    uint32_t postInitAllocs    = 0;
    uint32_t freeHeapBytes     = 0;
    uint32_t minFreeHeapBytes  = 0;
    uint32_t poolPeakBytes     = 0;
    uint32_t maxPoolUsed       = 0;
    uint32_t maxPoolCap        = 0;
    uint32_t maxPoolBlockSize  = 0;
    uint32_t minFreeStackWords = 0;
    uint32_t uptimeMs          = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, sessionId);
        ms.write(os, command);
        ms.write(os, rxCount);
        ms.write(os, txCount);
        ms.write(os, workerACount);
        ms.write(os, workerBCount);
        ms.write(os, isrCount);
        ms.write(os, ringCount);
        ms.write(os, isrOrderErr);
        ms.write(os, isrContextErr);
        ms.write(os, isrDropped);
        ms.write(os, crcErr);
        ms.write(os, uartRecvErr);
        ms.write(os, uartSendErr);
        ms.write(os, uartRxOverflow);
        ms.write(os, uartLineErr);
        ms.write(os, queueDrop);
        ms.write(os, postInitAllocs);
        ms.write(os, freeHeapBytes);
        ms.write(os, minFreeHeapBytes);
        ms.write(os, poolPeakBytes);
        ms.write(os, maxPoolUsed);
        ms.write(os, maxPoolCap);
        ms.write(os, maxPoolBlockSize);
        ms.write(os, minFreeStackWords);
        ms.write(os, uptimeMs);
        return os;
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        ms.read(is, command);
        ms.read(is, rxCount);
        ms.read(is, txCount);
        ms.read(is, workerACount);
        ms.read(is, workerBCount);
        ms.read(is, isrCount);
        ms.read(is, ringCount);
        ms.read(is, isrOrderErr);
        ms.read(is, isrContextErr);
        ms.read(is, isrDropped);
        ms.read(is, crcErr);
        ms.read(is, uartRecvErr);
        ms.read(is, uartSendErr);
        ms.read(is, uartRxOverflow);
        ms.read(is, uartLineErr);
        ms.read(is, queueDrop);
        ms.read(is, postInitAllocs);
        ms.read(is, freeHeapBytes);
        ms.read(is, minFreeHeapBytes);
        ms.read(is, poolPeakBytes);
        ms.read(is, maxPoolUsed);
        ms.read(is, maxPoolCap);
        ms.read(is, maxPoolBlockSize);
        ms.read(is, minFreeStackWords);
        ms.read(is, uptimeMs);
        return is;
    }
};

/// Stress round-trip packet (Host -> STM32F4 WorkerA/B -> Host)
struct StressPacket : public serialize::I
{
    uint32_t sessionId      = 0;
    uint32_t seq            = 0;
    uint32_t flags          = 0;
    uint64_t hostSendUs     = 0;
    uint32_t rxCount        = 0;
    uint32_t isrCount       = 0;
    uint32_t postInitAllocs = 0;
    uint32_t checksum       = 0;
    std::array<uint8_t, PAYLOAD_SIZE> payload{};

    uint32_t ComputeChecksum() const
    {
        uint32_t h = Fnv1a32(payload.data(), payload.size());
        h ^= sessionId * 2654435761u;
        h ^= seq * 2246822519u;
        return h;
    }

    void FillPing(uint32_t sess, uint32_t s, uint64_t nowUs)
    {
        sessionId      = sess;
        seq            = s;
        flags          = 0;
        hostSendUs     = nowUs;
        rxCount        = 0;
        isrCount       = 0;
        postInitAllocs = 0;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i)
            payload[i] = PatternByte(s, i);
        checksum = ComputeChecksum();
    }

    /// STM32F4 worker verifies incoming Ping, XORs payload ^ 0xA5, recomputes CRC
    bool TransformToPong()
    {
        if (checksum != ComputeChecksum())
            return false;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i) {
            if (payload[i] != PatternByte(seq, i))
                return false;
            payload[i] ^= 0xA5u;
        }
        flags |= FLAG_F4_TRANSFORMED;
        checksum = ComputeChecksum();
        return true;
    }

    /// Host verifies returned Pong came from STM32F4 with intact XOR transform & CRC
    bool VerifyPong() const
    {
        if ((flags & FLAG_F4_TRANSFORMED) == 0u)
            return false;
        if (checksum != ComputeChecksum())
            return false;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i) {
            if (payload[i] != static_cast<uint8_t>(PatternByte(seq, i) ^ 0xA5u))
                return false;
        }
        return true;
    }

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, sessionId);
        ms.write(os, seq);
        ms.write(os, flags);
        ms.write(os, hostSendUs);
        ms.write(os, rxCount);
        ms.write(os, isrCount);
        ms.write(os, postInitAllocs);
        ms.write(os, checksum);
        ms.write(os, payload);
        return os;
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        ms.read(is, seq);
        ms.read(is, flags);
        ms.read(is, hostSendUs);
        ms.read(is, rxCount);
        ms.read(is, isrCount);
        ms.read(is, postInitAllocs);
        ms.read(is, checksum);
        ms.read(is, payload);
        return is;
    }
};

} // namespace stm32f4stress

#endif // STM32F4_STRESS_PROTOCOL_H
