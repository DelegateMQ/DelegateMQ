#ifndef ESP32S3_STRESS_PROTOCOL_H
#define ESP32S3_STRESS_PROTOCOL_H

/// @file StressProtocol.h
/// @brief Shared DelegateMQ DataBus protocol for the ESP32-S3-DevKitC-1
///        Windows/Linux <-> ESP32-S3 Core 0 (Wi-Fi) <-> Core 1 (SMP + ISR)
///        comms & concurrency stress test.

#include "delegate-mq/DelegateMQ.h"
#include <cstdint>
#include <cstring>

namespace esp32stress {

// Network ports (host <-> ESP32-S3 Core 0 over Wi-Fi UDP)
inline constexpr uint16_t BOARD_UDP_PORT = 5050; ///< ESP32-S3 SUB port
inline constexpr uint16_t HOST_UDP_PORT  = 5051; ///< Host SUB port (default)

// Wire Remote IDs
inline constexpr dmq::DelegateRemoteId RID_CONTROL     = 10;
inline constexpr dmq::DelegateRemoteId RID_CONTROL_ACK = 11;
inline constexpr dmq::DelegateRemoteId RID_PING        = 20;
inline constexpr dmq::DelegateRemoteId RID_PONG        = 21;

// DataBus topic names
inline constexpr const char* TOPIC_CONTROL     = "stress/ctrl";
inline constexpr const char* TOPIC_CONTROL_ACK = "stress/ctrl_ack";
inline constexpr const char* TOPIC_PING        = "stress/ping";
inline constexpr const char* TOPIC_PONG        = "stress/pong";

// Local cross-core DataBus topics on ESP32-S3 (Core 0 -> Core 1 workers)
inline constexpr const char* TOPIC_CORE1_A     = "stress/core1_a";
inline constexpr const char* TOPIC_CORE1_B     = "stress/core1_b";

// StressControl commands
inline constexpr uint16_t CMD_START = 1;
inline constexpr uint16_t CMD_STOP  = 2;

// StressPacket flags
inline constexpr uint16_t FLAG_CORE0_BACKPRESSURE = 0x0001; ///< Core 0 experienced UDP/queue backpressure
inline constexpr uint16_t FLAG_CORE1_BACKPRESSURE = 0x0002; ///< Core 1 experienced queue backpressure
inline constexpr uint16_t FLAG_CORE0_STAMPED      = 0x0004; ///< Packet passed through ESP32-S3 Core 0
inline constexpr uint16_t FLAG_CORE1_STAMPED      = 0x0008; ///< Packet processed & transformed on Core 1

inline constexpr size_t  PAYLOAD_SIZE  = 64;
inline constexpr uint8_t CORE1_XOR_MASK = 0xA5;

/// Deterministic 32-bit FNV-1a checksum over header identity + payload bytes.
inline uint32_t ComputeChecksum(uint32_t sessionId, uint32_t seq, uint16_t clientId,
                                const uint8_t* payload, size_t len)
{
    uint32_t h = 2166136261u;
    auto mix = [&](uint8_t b) {
        h ^= b;
        h *= 16777619u;
    };
    for (int i = 0; i < 4; ++i) mix(static_cast<uint8_t>((sessionId >> (i * 8)) & 0xFFu));
    for (int i = 0; i < 4; ++i) mix(static_cast<uint8_t>((seq >> (i * 8)) & 0xFFu));
    for (int i = 0; i < 2; ++i) mix(static_cast<uint8_t>((clientId >> (i * 8)) & 0xFFu));
    for (size_t i = 0; i < len; ++i) mix(payload[i]);
    return h;
}

inline uint8_t ExpectedPingByte(uint32_t seq, uint16_t clientId, size_t idx)
{
    return static_cast<uint8_t>(((seq * 31u) ^ (static_cast<uint32_t>(clientId) * 17u) ^ (static_cast<uint32_t>(idx) * 13u + 0x5Au)) & 0xFFu);
}

// ---------------------------------------------------------------------------
// StressControl: Host -> ESP32-S3 session handshake / teardown
// ---------------------------------------------------------------------------
struct StressControl : public serialize::I
{
    XALLOCATOR

    uint32_t sessionId = 0;
    uint8_t  hostIp[4] = { 0, 0, 0, 0 }; ///< Host IPv4 octets so board replies dynamically
    uint16_t hostPort  = HOST_UDP_PORT;
    uint16_t command   = CMD_START;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, sessionId);
        os.write(reinterpret_cast<const char*>(hostIp), sizeof(hostIp));
        ms.write(os, hostPort);
        return ms.write(os, command);
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        is.read(reinterpret_cast<char*>(hostIp), sizeof(hostIp));
        ms.read(is, hostPort);
        return ms.read(is, command);
    }
};

// ---------------------------------------------------------------------------
// StressControlAck: ESP32-S3 -> Host confirmation & final SMP/ISR/heap stats
// ---------------------------------------------------------------------------
struct StressControlAck : public serialize::I
{
    XALLOCATOR

    uint32_t sessionId        = 0;
    uint16_t command          = CMD_START;
    uint16_t reserved         = 0;

    // Core 0 (Wi-Fi UDP gateway) counters
    uint32_t core0RxCount     = 0;
    uint32_t core0TxCount     = 0;
    uint32_t core0UdpRetry    = 0;
    uint32_t core0QueueDrop   = 0;
    uint32_t core0CrcErr      = 0;
    uint32_t core0WrongCore   = 0;

    // Core 1 (SMP worker threads) counters
    uint32_t core1RxCount     = 0;
    uint32_t core1TxCount     = 0;
    uint32_t core1QueueDrop   = 0;
    uint32_t core1CrcErr      = 0;
    uint32_t core1WrongCore   = 0;

    // Concurrent 1 kHz hardware timer ISR (IsrDelegate + SpscRing) counters
    uint32_t isrTicks         = 0;
    uint32_t isrDelivered     = 0;
    uint32_t isrDropped       = 0;
    uint32_t isrBadOrder      = 0;
    uint32_t spscPopped       = 0;
    uint32_t spscDropped      = 0;
    uint32_t spscBadOrder     = 0;

    // Memory & stack health
    uint32_t freeHeapBytes    = 0;
    uint32_t minFreeHeapBytes = 0;
    uint32_t xallocPeakBytes  = 0;
    uint32_t minStackFreeB    = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, sessionId);
        ms.write(os, command);
        ms.write(os, reserved);
        ms.write(os, core0RxCount);
        ms.write(os, core0TxCount);
        ms.write(os, core0UdpRetry);
        ms.write(os, core0QueueDrop);
        ms.write(os, core0CrcErr);
        ms.write(os, core0WrongCore);
        ms.write(os, core1RxCount);
        ms.write(os, core1TxCount);
        ms.write(os, core1QueueDrop);
        ms.write(os, core1CrcErr);
        ms.write(os, core1WrongCore);
        ms.write(os, isrTicks);
        ms.write(os, isrDelivered);
        ms.write(os, isrDropped);
        ms.write(os, isrBadOrder);
        ms.write(os, spscPopped);
        ms.write(os, spscDropped);
        ms.write(os, spscBadOrder);
        ms.write(os, freeHeapBytes);
        ms.write(os, minFreeHeapBytes);
        ms.write(os, xallocPeakBytes);
        return ms.write(os, minStackFreeB);
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        ms.read(is, command);
        ms.read(is, reserved);
        ms.read(is, core0RxCount);
        ms.read(is, core0TxCount);
        ms.read(is, core0UdpRetry);
        ms.read(is, core0QueueDrop);
        ms.read(is, core0CrcErr);
        ms.read(is, core0WrongCore);
        ms.read(is, core1RxCount);
        ms.read(is, core1TxCount);
        ms.read(is, core1QueueDrop);
        ms.read(is, core1CrcErr);
        ms.read(is, core1WrongCore);
        ms.read(is, isrTicks);
        ms.read(is, isrDelivered);
        ms.read(is, isrDropped);
        ms.read(is, isrBadOrder);
        ms.read(is, spscPopped);
        ms.read(is, spscDropped);
        ms.read(is, spscBadOrder);
        ms.read(is, freeHeapBytes);
        ms.read(is, minFreeHeapBytes);
        ms.read(is, xallocPeakBytes);
        return ms.read(is, minStackFreeB);
    }
};

// ---------------------------------------------------------------------------
// StressPacket: Full-speed round-trip payload (Host -> Core 0 -> Core 1 -> Core 0 -> Host)
// ---------------------------------------------------------------------------
struct StressPacket : public serialize::I
{
    XALLOCATOR

    uint32_t sessionId   = 0;
    uint32_t seq         = 0;
    uint16_t clientId    = 0;
    uint16_t flags       = 0;
    uint32_t sendTimeUs  = 0; ///< Low 32 bits of host steady_clock microseconds
    uint32_t core0Count  = 0; ///< Core 0 running packet count when forwarded
    uint32_t core1Count  = 0; ///< Core 1 running packet count when echoed
    uint32_t checksum    = 0; ///< FNV-1a over (sessionId, seq, clientId, payload)
    uint8_t  payload[PAYLOAD_SIZE] = {};

    void FillForPing(uint32_t sess, uint32_t sequence, uint16_t cid, uint32_t nowUs)
    {
        sessionId  = sess;
        seq        = sequence;
        clientId   = cid;
        flags      = 0;
        sendTimeUs = nowUs;
        core0Count = 0;
        core1Count = 0;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i)
            payload[i] = ExpectedPingByte(sequence, cid, i);
        checksum = ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE);
    }

    bool VerifyPing() const
    {
        if (checksum != ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE))
            return false;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i)
        {
            if (payload[i] != ExpectedPingByte(seq, clientId, i))
                return false;
        }
        return true;
    }

    void TransformOnCore1(uint32_t c1Count, bool backpressured)
    {
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i)
            payload[i] ^= CORE1_XOR_MASK;
        core1Count = c1Count;
        flags |= FLAG_CORE1_STAMPED;
        if (backpressured)
            flags |= FLAG_CORE1_BACKPRESSURE;
        checksum = ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE);
    }

    bool VerifyPong() const
    {
        if ((flags & (FLAG_CORE0_STAMPED | FLAG_CORE1_STAMPED)) != (FLAG_CORE0_STAMPED | FLAG_CORE1_STAMPED))
            return false;
        if (checksum != ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE))
            return false;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i)
        {
            if (payload[i] != static_cast<uint8_t>(ExpectedPingByte(seq, clientId, i) ^ CORE1_XOR_MASK))
                return false;
        }
        return true;
    }

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, sessionId);
        ms.write(os, seq);
        ms.write(os, clientId);
        ms.write(os, flags);
        ms.write(os, sendTimeUs);
        ms.write(os, core0Count);
        ms.write(os, core1Count);
        ms.write(os, checksum);
        os.write(reinterpret_cast<const char*>(payload), PAYLOAD_SIZE);
        return os;
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        ms.read(is, seq);
        ms.read(is, clientId);
        ms.read(is, flags);
        ms.read(is, sendTimeUs);
        ms.read(is, core0Count);
        ms.read(is, core1Count);
        ms.read(is, checksum);
        is.read(reinterpret_cast<char*>(payload), PAYLOAD_SIZE);
        return is;
    }
};

} // namespace esp32stress

#endif // ESP32S3_STRESS_PROTOCOL_H
