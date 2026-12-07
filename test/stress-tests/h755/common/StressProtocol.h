#ifndef H755_STRESS_PROTOCOL_H
#define H755_STRESS_PROTOCOL_H

/// @file StressProtocol.h
/// @brief Shared DelegateMQ DataBus protocol for the NUCLEO-H755ZI-Q
///        Windows <-> Cortex-M7 <-> Cortex-M4 comms stress test.
///
/// Built identically into all three images:
///   - Windows / Linux host (x64)
///   - STM32H755 Cortex-M7 (ARMv7E-M, Ethernet/lwIP gateway)
///   - STM32H755 Cortex-M4 (ARMv7E-M, shared-memory worker)

#include "delegate-mq/DelegateMQ.h"
#include <cstdint>
#include <cstring>

namespace h755stress {

// Network ports (host <-> Cortex-M7 over Ethernet UDP)
inline constexpr uint16_t BOARD_UDP_PORT = 5050; ///< Cortex-M7 SUB port
inline constexpr uint16_t HOST_UDP_PORT  = 5051; ///< Host SUB port (default)

// Wire Remote IDs (shared across UDP and SRAM4 ShmRingTransport)
inline constexpr dmq::DelegateRemoteId RID_CONTROL     = 10;
inline constexpr dmq::DelegateRemoteId RID_CONTROL_ACK = 11;
inline constexpr dmq::DelegateRemoteId RID_PING        = 20;
inline constexpr dmq::DelegateRemoteId RID_PONG        = 21;

// DataBus topic names
inline constexpr const char* TOPIC_CONTROL     = "stress/ctrl";
inline constexpr const char* TOPIC_CONTROL_ACK = "stress/ctrl_ack";
inline constexpr const char* TOPIC_PING        = "stress/ping";
inline constexpr const char* TOPIC_PONG        = "stress/pong";

// StressControl commands
inline constexpr uint16_t CMD_START = 1;
inline constexpr uint16_t CMD_STOP  = 2;

// StressPacket flags
inline constexpr uint16_t FLAG_M7_BACKPRESSURE = 0x0001; ///< M7 experienced SHM/queue/UDP backpressure
inline constexpr uint16_t FLAG_M4_BACKPRESSURE = 0x0002; ///< M4 experienced SHM/queue backpressure
inline constexpr uint16_t FLAG_M7_STAMPED      = 0x0004; ///< Packet passed through Cortex-M7
inline constexpr uint16_t FLAG_M4_STAMPED      = 0x0008; ///< Packet processed & transformed by Cortex-M4

inline constexpr size_t PAYLOAD_SIZE = 64;
inline constexpr uint8_t M4_XOR_MASK = 0xA5;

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
// StressControl: Host -> M7 -> M4 session handshake / teardown
// ---------------------------------------------------------------------------
struct StressControl : public serialize::I
{
    XALLOCATOR

    uint32_t sessionId = 0;
    uint8_t  hostIp[4] = { 0, 0, 0, 0 }; ///< Host IPv4 octets so M7 can reply dynamically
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
// StressControlAck: M4 -> M7 -> Host confirmation & final board stats
// ---------------------------------------------------------------------------
struct StressControlAck : public serialize::I
{
    XALLOCATOR

    uint32_t sessionId     = 0;
    uint16_t command       = CMD_START;
    uint16_t reserved      = 0;

    // Cortex-M7 counters
    uint32_t m7RxCount     = 0;
    uint32_t m7TxCount     = 0;
    uint32_t m7ShmFull     = 0;
    uint32_t m7UdpRetry    = 0;
    uint32_t m7QueueDrop   = 0;
    uint32_t m7CrcErr      = 0;

    // Cortex-M4 counters
    uint32_t m4RxCount     = 0;
    uint32_t m4TxCount     = 0;
    uint32_t m4ShmFull     = 0;
    uint32_t m4QueueDrop   = 0;
    uint32_t m4CrcErr      = 0;
    uint32_t m4FreeStack   = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, sessionId);
        ms.write(os, command);
        ms.write(os, reserved);
        ms.write(os, m7RxCount);
        ms.write(os, m7TxCount);
        ms.write(os, m7ShmFull);
        ms.write(os, m7UdpRetry);
        ms.write(os, m7QueueDrop);
        ms.write(os, m7CrcErr);
        ms.write(os, m4RxCount);
        ms.write(os, m4TxCount);
        ms.write(os, m4ShmFull);
        ms.write(os, m4QueueDrop);
        ms.write(os, m4CrcErr);
        return ms.write(os, m4FreeStack);
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        ms.read(is, command);
        ms.read(is, reserved);
        ms.read(is, m7RxCount);
        ms.read(is, m7TxCount);
        ms.read(is, m7ShmFull);
        ms.read(is, m7UdpRetry);
        ms.read(is, m7QueueDrop);
        ms.read(is, m7CrcErr);
        ms.read(is, m4RxCount);
        ms.read(is, m4TxCount);
        ms.read(is, m4ShmFull);
        ms.read(is, m4QueueDrop);
        ms.read(is, m4CrcErr);
        return ms.read(is, m4FreeStack);
    }
};

// ---------------------------------------------------------------------------
// StressPacket: Ping (Host -> M7 -> M4) and Pong (M4 -> M7 -> Host)
// ---------------------------------------------------------------------------
struct StressPacket : public serialize::I
{
    XALLOCATOR

    uint32_t sessionId   = 0;
    uint32_t seq         = 0;
    uint16_t clientId    = 0;
    uint16_t flags       = 0;
    uint64_t hostSendUs  = 0;

    // Live board counters piggybacked on Pong
    uint32_t m7RxCount   = 0;
    uint32_t m7ShmFull   = 0;
    uint32_t m7UdpRetry  = 0;
    uint32_t m4RxCount   = 0;
    uint32_t m4ShmFull   = 0;
    uint32_t m4CrcErr    = 0;

    uint8_t  payload[PAYLOAD_SIZE] = {};
    uint32_t checksum    = 0;

    void FillPing(uint32_t sess, uint32_t s, uint16_t cid, uint64_t sendUs)
    {
        sessionId  = sess;
        seq        = s;
        clientId   = cid;
        flags      = 0;
        hostSendUs = sendUs;
        m7RxCount = m7ShmFull = m7UdpRetry = 0;
        m4RxCount = m4ShmFull = m4CrcErr   = 0;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i)
            payload[i] = ExpectedPingByte(s, cid, i);
        checksum = ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE);
    }

    bool VerifyPing() const
    {
        return checksum == ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE);
    }

    /// Called on Cortex-M4: verify incoming Ping, transform every byte, recompute checksum.
    bool TransformToPong()
    {
        if (!VerifyPing())
            return false;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i)
            payload[i] ^= M4_XOR_MASK;
        flags |= FLAG_M4_STAMPED;
        checksum = ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE);
        return true;
    }

    /// Called on Host: verify both cores stamped the packet, every byte was XORed by M4,
    /// and the recomputed checksum matches.
    bool VerifyPong() const
    {
        if ((flags & (FLAG_M7_STAMPED | FLAG_M4_STAMPED)) != (FLAG_M7_STAMPED | FLAG_M4_STAMPED))
            return false;
        if (checksum != ComputeChecksum(sessionId, seq, clientId, payload, PAYLOAD_SIZE))
            return false;
        for (size_t i = 0; i < PAYLOAD_SIZE; ++i) {
            if (payload[i] != static_cast<uint8_t>(ExpectedPingByte(seq, clientId, i) ^ M4_XOR_MASK))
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
        ms.write(os, hostSendUs);
        ms.write(os, m7RxCount);
        ms.write(os, m7ShmFull);
        ms.write(os, m7UdpRetry);
        ms.write(os, m4RxCount);
        ms.write(os, m4ShmFull);
        ms.write(os, m4CrcErr);
        os.write(reinterpret_cast<const char*>(payload), PAYLOAD_SIZE);
        return ms.write(os, checksum);
    }

    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, sessionId);
        ms.read(is, seq);
        ms.read(is, clientId);
        ms.read(is, flags);
        ms.read(is, hostSendUs);
        ms.read(is, m7RxCount);
        ms.read(is, m7ShmFull);
        ms.read(is, m7UdpRetry);
        ms.read(is, m4RxCount);
        ms.read(is, m4ShmFull);
        ms.read(is, m4CrcErr);
        is.read(reinterpret_cast<char*>(payload), PAYLOAD_SIZE);
        return ms.read(is, checksum);
    }
};

} // namespace h755stress

#endif // H755_STRESS_PROTOCOL_H
