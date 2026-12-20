#ifndef DMQ_FRAME_CODEC_H
#define DMQ_FRAME_CODEC_H

/// @file FrameCodec.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief The DelegateMQ frame on a byte stream (UART, USB-CDC, RS-485, any
/// serial link): encoding, and an incremental decoder that takes one byte at a
/// time. No OS, hardware or timing code, so it is unit-tested on the PC and
/// shared by every stream transport (FramedStreamTransport and its adapters).
///
/// Frame, all multi-byte fields big-endian:
///
/// | Bytes | Field |
/// | :--- | :--- |
/// | 10 | DmqHeader: marker 0xAA 0x55, node ID, version, id, sequence number, payload length |
/// | length | payload |
/// | 2 | CRC-16 (dmq::util::Crc16CalcBlock, seed 0xFFFF) over header and payload |
///
/// The decoder finds a frame start by the two marker bytes, tracking the
/// previous byte, so a stray 0xAA right before a real marker (0xAA 0xAA 0x55)
/// still syncs on the real one. A frame with a bad header, a payload too large
/// for the receive buffer or a bad CRC is dropped, and the decoder searches the
/// bytes it took for that frame (from the one after its marker) for the next
/// marker before taking new ones: a corrupted length field doesn't swallow the
/// frames behind it. Time is the caller's: a frame cut short by lost bytes is
/// dropped by calling DropPartial() when the next byte doesn't come in time
/// (its bytes are searched the same way); Reset() drops everything.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/extras/util/crc16.h"
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

/// What a received byte completed. Every value but NEED_MORE ends the frame.
enum class FrameStatus : uint8_t
{
    NEED_MORE,      ///< Nothing complete yet
    FRAME,          ///< A whole frame with a good CRC: Header() and Payload()
    BAD_HEADER,     ///< Marker found but the header is invalid (wrong version)
    TOO_LARGE,      ///< The header's payload length exceeds the receive buffer
    BAD_CRC         ///< The frame arrived whole but its CRC doesn't match
};

/// Bytes a frame adds to its payload: header and CRC.
inline constexpr size_t FRAME_OVERHEAD = DmqHeader::HEADER_SIZE + 2;

/// The header and CRC around a payload, for a sender that writes the three
/// parts in turn (no copy of the payload).
struct FrameEnvelope
{
    uint8_t header[DmqHeader::HEADER_SIZE];
    uint8_t crc[2];
};

/// Build the header (its length set to payloadSize) and the CRC for a frame.
inline void EncodeFrame(const DmqHeader& header, const void* payload, uint16_t payloadSize,
                        FrameEnvelope& out)
{
    DmqHeader h = header;
    h.SetLength(payloadSize);
    h.Encode(out.header);
    uint16_t crc = dmq::util::Crc16CalcBlock(out.header, DmqHeader::HEADER_SIZE, 0xFFFF);
    if (payloadSize > 0)
        crc = dmq::util::Crc16CalcBlock(static_cast<const unsigned char*>(payload),
                                        static_cast<size_t>(payloadSize), crc);
    out.crc[0] = static_cast<uint8_t>(crc >> 8);
    out.crc[1] = static_cast<uint8_t>(crc & 0xFF);
}

/// Incremental frame decoder.
/// @tparam MaxPayload the largest payload accepted (the receive buffer size)
template <size_t MaxPayload>
class FrameDecoder
{
    static_assert(MaxPayload <= 0xFFFF, "a frame's payload length is 16 bits");

public:
    /// Take the next received byte. After a status other than NEED_MORE, call
    /// Resume() while Pending() before the next Put(): a dropped frame's bytes
    /// are searched first.
    FrameStatus Put(uint8_t b)
    {
        // The queue must drain first: bytes would arrive out of order, and the
        // queue and the frame decoded from it share one buffer
        DMQ_ASSERT_TRUE(!Pending());
        return Decode(b);
    }

    /// Bytes of a dropped frame wait to be searched for the next marker: call
    /// Resume() until false, before the next Put().
    bool Pending() const { return m_replayPos < m_replayEnd; }

    /// Decode the next waiting byte (see Pending()). NEED_MORE if none waits.
    FrameStatus Resume()
    {
        if (!Pending())
            return FrameStatus::NEED_MORE;
        // Read before Decode() writes: a frame found in the queue is stored
        // from m_buf[0], always behind the read position (its marker's first
        // byte is at least queue position 0, so its second is read before
        // m_buf[1] is written)
        return Decode(m_buf[m_replayPos++]);
    }

    /// The rest of a partial frame didn't come in time: drop it, and queue its
    /// bytes after the marker to be searched (Pending()), as after a bad CRC.
    /// A corrupt length that ran past the end of a burst may have taken a
    /// whole frame.
    void DropPartial()
    {
        if (InFrame())
            (void)Fail(FrameStatus::NEED_MORE);   // the caller reports TRUNCATED
    }

    /// Drop a partial frame, and any bytes waiting to be searched, and look for
    /// the next marker: the link was reset, or a read failed.
    void Reset()
    {
        m_state = State::SYNC;
        m_prev = 0;
        m_pos = 0;
        m_replayPos = m_replayEnd = 0;
    }

    /// Past the marker, inside a frame: its remaining bytes should follow
    /// within the frame timeout.
    bool InFrame() const { return m_state != State::SYNC; }

    /// Waiting for a marker, and the last byte was its first half (0xAA).
    bool AfterMarkerStart() const { return m_state == State::SYNC && m_prev == MARKER_HIGH; }

    /// The last frame's header and payload. Valid after Put() or Resume()
    /// returned FRAME, until the next Put() or Resume().
    const DmqHeader& Header() const { return m_decoded; }
    const uint8_t* Payload() const { return m_buf + DmqHeader::HEADER_SIZE; }
    uint16_t PayloadSize() const { return m_length; }

private:
    enum class State : uint8_t { SYNC, HEADER, PAYLOAD, CRC_HIGH, CRC_LOW };

    static constexpr uint8_t MARKER_HIGH = static_cast<uint8_t>(DmqHeader::MARKER >> 8);
    static constexpr uint8_t MARKER_LOW = static_cast<uint8_t>(DmqHeader::MARKER & 0xFF);
    static constexpr size_t BUF_SIZE = DmqHeader::HEADER_SIZE + MaxPayload + 2;

    FrameStatus Decode(uint8_t b)
    {
        switch (m_state) {
        case State::SYNC:
            if (m_prev == MARKER_HIGH && b == MARKER_LOW) {
                m_buf[0] = MARKER_HIGH;
                m_buf[1] = MARKER_LOW;
                m_pos = 2;
                m_state = State::HEADER;
                m_prev = 0;
            } else {
                m_prev = b;
            }
            return FrameStatus::NEED_MORE;

        case State::HEADER:
            m_buf[m_pos++] = b;
            if (m_pos < DmqHeader::HEADER_SIZE)
                return FrameStatus::NEED_MORE;
            m_decoded.Decode(m_buf);
            if (!m_decoded.IsValid())
                return Fail(FrameStatus::BAD_HEADER);
            m_length = m_decoded.GetLength();
            if (m_length > MaxPayload)
                return Fail(FrameStatus::TOO_LARGE);
            m_state = (m_length > 0) ? State::PAYLOAD : State::CRC_HIGH;
            return FrameStatus::NEED_MORE;

        case State::PAYLOAD:
            m_buf[m_pos++] = b;
            if (m_pos == DmqHeader::HEADER_SIZE + m_length)
                m_state = State::CRC_HIGH;
            return FrameStatus::NEED_MORE;

        case State::CRC_HIGH:
            m_buf[m_pos++] = b;
            m_state = State::CRC_LOW;
            return FrameStatus::NEED_MORE;

        case State::CRC_LOW: {
            m_buf[m_pos++] = b;
            const size_t covered = DmqHeader::HEADER_SIZE + static_cast<size_t>(m_length);
            const uint16_t crc = static_cast<uint16_t>((static_cast<uint16_t>(m_buf[covered]) << 8) | m_buf[covered + 1]);
            const uint16_t calc = dmq::util::Crc16CalcBlock(m_buf, covered, 0xFFFF);
            if (calc != crc)
                return Fail(FrameStatus::BAD_CRC);
            m_state = State::SYNC;
            m_pos = 0;
            return FrameStatus::FRAME;
        }
        }
        return FrameStatus::NEED_MORE;
    }

    // Drop the frame in m_buf[0, m_pos) and queue its bytes after the marker's
    // first one for the marker search, ahead of any bytes still queued
    FrameStatus Fail(FrameStatus status)
    {
        const size_t taken = m_pos;
        const size_t queued = m_replayEnd - m_replayPos;
        // m_buf[1, taken) then m_buf[m_replayPos, m_replayEnd), moved down to m_buf[0, ...).
        // The frame was decoded from the queue, so taken <= m_replayPos: no overlap ahead of a read.
        for (size_t i = 1; i < taken; i++)
            m_buf[i - 1] = m_buf[i];
        for (size_t i = 0; i < queued; i++)
            m_buf[taken - 1 + i] = m_buf[m_replayPos + i];
        m_replayPos = 0;
        m_replayEnd = (taken - 1) + queued;
        m_state = State::SYNC;
        m_prev = 0;
        m_pos = 0;
        return status;
    }

    State m_state = State::SYNC;
    uint8_t m_prev = 0;
    size_t m_pos = 0;          ///< Bytes of the current frame in m_buf
    size_t m_replayPos = 0;    ///< Next queued byte to search (Pending())
    size_t m_replayEnd = 0;    ///< End of the queued bytes
    uint16_t m_length = 0;
    DmqHeader m_decoded;
    uint8_t m_buf[BUF_SIZE] = {};   ///< The frame being decoded: header, payload, CRC; then the search queue
};

} // namespace dmq::transport

#endif // DMQ_FRAME_CODEC_H
