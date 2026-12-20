/// @file FramedStreamTransportTests.cpp
/// @brief Unit tests for port/transport/framed-stream: FrameCodec.h (the
/// frame and the incremental decoder), FramedStreamTransport.h (an ITransport
/// over any byte stream) and IsrByteStream.h (the interrupt-to-thread ring).
/// No hardware: two in-memory pipes stand in for a serial line.
///
/// Covers: the wire format byte for byte; decoding one byte at a time and in
/// blocks; resync after noise, a stray 0xAA before a marker, a bad CRC, a bad
/// header and an oversized length; a frame found inside a dropped one (the
/// rescan); a marker split across two reads; an endless 0xAA; zero-length
/// frames (ACKs); a frame cut short (TRUNCATED, then the next frame is read);
/// RECEIVE_NO_DATA on an idle line; ACKs clearing a TransportMonitor; the error
/// handler and counters, and its own failure not re-entering it; a remote
/// delegate call end to end; IsrByteStream's wake-up, timeout and overflow
/// count, reported by Receive(); RS-485 echo dropped on the read side and a
/// missing echo reported; SPI filler bytes kept inside a frame; and two
/// threads sending at once without interleaving frames.
///
/// @see https://github.com/DelegateMQ/DelegateMQ

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/framed-stream/IsrByteStream.h"
#include "delegate-mq/port/transport/rs485/Rs485Transport.h"
#include "delegate-mq/port/transport/spi/SpiTransport.h"
#include "delegate-mq/port/transport/usb-cdc/Stm32UsbCdcTransport.h"
#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#endif
#include "UnitTestCommon.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

using namespace dmq;
using namespace dmq::transport;
using namespace std::chrono_literals;

namespace {

constexpr size_t MAX_PAYLOAD = 64;

/// One direction of a serial line: bytes written at one end, read at the other.
class Pipe
{
public:
    void Push(const uint8_t* data, size_t len)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_bytes.insert(m_bytes.end(), data, data + len);
            m_written += len;
        }
        m_cv.notify_all();
    }

    int Pop(uint8_t* buf, size_t len, dmq::Duration timeout)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait_for(lock, timeout, [this] { return !m_bytes.empty(); });
        size_t n = 0;
        while (n < len && !m_bytes.empty()) {
            buf[n++] = m_bytes.front();
            m_bytes.pop_front();
        }
        return static_cast<int>(n);
    }

    size_t Written()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_written;
    }

    std::vector<uint8_t> Snapshot()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return std::vector<uint8_t>(m_bytes.begin(), m_bytes.end());
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<uint8_t> m_bytes;
    size_t m_written = 0;
};

/// One end of the line as an IByteStream.
class PipeEnd : public IByteStream
{
public:
    PipeEnd(Pipe& tx, Pipe& rx) : m_tx(tx), m_rx(rx) {}

    bool Write(const uint8_t* data, size_t len) override
    {
        if (failWrites)
            return false;
        m_tx.Push(data, len);
        return true;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        if (failReads)
            return -1;
        return m_rx.Pop(buf, len, timeout);
    }

    std::atomic<bool> failWrites{ false };
    std::atomic<bool> failReads{ false };

private:
    Pipe& m_tx;
    Pipe& m_rx;
};

/// A FramedStreamTransport with its stream attached (SetStream() is protected)
class TestTransport : public FramedStreamTransport<MAX_PAYLOAD>
{
public:
    explicit TestTransport(IByteStream& stream) { SetStream(&stream); }
    void Detach() { SetStream(nullptr); }
};

/// Two transports joined by a line: a <-> b
struct Link
{
    Pipe aToB, bToA;
    PipeEnd aEnd{ aToB, bToA };
    PipeEnd bEnd{ bToA, aToB };
    TestTransport a{ aEnd };
    TestTransport b{ bEnd };

    Link()
    {
        a.SetRecvTimeout(20ms);
        b.SetRecvTimeout(20ms);
        a.SetFrameTimeout(20ms);
        b.SetFrameTimeout(20ms);
    }
};

int SendU32(ITransport& t, DelegateRemoteId id, uint16_t seq, uint32_t value)
{
    ByteWriter os;
    os.write(reinterpret_cast<const char*>(&value), sizeof(value));
    DmqHeader h;
    h.SetId(id);
    h.SetSeqNum(seq);
    return t.Send(os, h);
}

int RecvU32(ITransport& t, DmqHeader& h, uint32_t& value)
{
    ByteReader is;
    const int rc = t.Receive(is, h);
    if (rc == 0) {
        DMQ_ASSERT_TRUE(is.remaining() == sizeof(value));
        is.read(reinterpret_cast<char*>(&value), sizeof(value));
    }
    return rc;
}

/// A whole frame's bytes, built by hand from the documented layout
std::vector<uint8_t> HandFrame(DelegateRemoteId id, uint16_t seq, const std::vector<uint8_t>& payload)
{
    DmqHeader h;
    h.SetId(id);
    h.SetSeqNum(seq);
    h.SetLength(static_cast<uint16_t>(payload.size()));
    std::vector<uint8_t> frame(DmqHeader::HEADER_SIZE);
    h.Encode(frame.data());
    frame.insert(frame.end(), payload.begin(), payload.end());
    const uint16_t crc = dmq::util::Crc16CalcBlock(frame.data(), static_cast<int>(frame.size()), 0xFFFF);
    frame.push_back(static_cast<uint8_t>(crc >> 8));      // big-endian
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    return frame;
}

/// Feed one byte, then the bytes a dropped frame left to search (the decoder's
/// contract), calling on(status) for each status
template <typename Dec, typename On>
void Feed(Dec& dec, uint8_t b, On on)
{
    on(dec.Put(b));
    while (dec.Pending())
        on(dec.Resume());
}

/// dmq::ReportError() events, for tests that check what reached the global handler
class GlobalErrors
{
public:
    GlobalErrors() : m_prev(dmq::GetErrorHandler())
    {
        Clear();
        dmq::SetErrorHandler(&Handler);
    }
    ~GlobalErrors() { dmq::SetErrorHandler(m_prev); }

    void Clear()
    {
        std::lock_guard<std::mutex> lock(Mutex());
        Events().clear();
    }

    /// Events with this source and code
    std::vector<ErrorEvent> Find(ErrorSource source, int code)
    {
        std::lock_guard<std::mutex> lock(Mutex());
        std::vector<ErrorEvent> out;
        for (const auto& e : Events())
            if (e.source == source && e.code == code)
                out.push_back(e);
        return out;
    }

private:
    static std::mutex& Mutex() { static std::mutex m; return m; }
    static std::vector<ErrorEvent>& Events() { static std::vector<ErrorEvent> e; return e; }
    static void Handler(const ErrorEvent& e)
    {
        std::lock_guard<std::mutex> lock(Mutex());
        Events().push_back(e);
    }

    ErrorHandler m_prev;
};

// --------------------------------------------------------------------------
// FrameCodec
// --------------------------------------------------------------------------

/// The sender's bytes are exactly header, payload, CRC: the wire format the
/// existing serial peers use
void Codec_WireFormat()
{
    Link link;
    const uint32_t value = 0x11223344;
    DMQ_ASSERT_TRUE(SendU32(link.a, 0x0102, 7, value) == 0);

    std::vector<uint8_t> payload(sizeof(value));
    std::memcpy(payload.data(), &value, sizeof(value));
    DMQ_ASSERT_TRUE(link.aToB.Snapshot() == HandFrame(0x0102, 7, payload));
    DMQ_ASSERT_TRUE(link.aToB.Snapshot()[0] == 0xAA && link.aToB.Snapshot()[1] == 0x55);
    std::cout << "Codec_WireFormat() complete!" << std::endl;
}

/// Byte at a time, with noise, a stray 0xAA, and each kind of bad frame in
/// between good ones: every good frame comes out, every bad one is reported
void Codec_ResyncAndErrors()
{
    FrameDecoder<MAX_PAYLOAD> dec;
    std::vector<uint8_t> stream = { 0x00, 0x13, 0xAA, 0x01 };            // noise, a lone 0xAA
    auto good1 = HandFrame(1, 1, { 1, 2, 3 });
    stream.push_back(0xAA);                                              // 0xAA 0xAA 0x55: syncs on the second
    stream.insert(stream.end(), good1.begin(), good1.end());

    auto badCrc = HandFrame(2, 2, { 9, 9 });
    badCrc.back() ^= 0xFF;
    stream.insert(stream.end(), badCrc.begin(), badCrc.end());

    auto badHeader = HandFrame(3, 3, {});
    badHeader[3] = 99;                                                   // version byte
    stream.insert(stream.end(), badHeader.begin(), badHeader.end());

    std::vector<uint8_t> tooLarge = HandFrame(4, 4, std::vector<uint8_t>(MAX_PAYLOAD + 1, 0x5A));
    stream.insert(stream.end(), tooLarge.begin(), tooLarge.end());

    auto ack = HandFrame(dmq::ACK_REMOTE_ID, 5, {});                    // zero-length payload
    stream.insert(stream.end(), ack.begin(), ack.end());

    int frames = 0, crc = 0, header = 0, large = 0;
    std::vector<uint16_t> seqs;
    for (uint8_t b : stream) {
        Feed(dec, b, [&](FrameStatus status) {
            switch (status) {
            case FrameStatus::FRAME:
                frames++;
                seqs.push_back(dec.Header().GetSeqNum());
                if (dec.Header().GetSeqNum() == 1) {
                    DMQ_ASSERT_TRUE(dec.PayloadSize() == 3 && dec.Payload()[2] == 3);
                }
                if (dec.Header().GetSeqNum() == 5) {
                    DMQ_ASSERT_TRUE(dec.PayloadSize() == 0 && dec.Header().GetId() == dmq::ACK_REMOTE_ID);
                }
                break;
            case FrameStatus::BAD_CRC: crc++; break;
            case FrameStatus::BAD_HEADER: header++; break;
            case FrameStatus::TOO_LARGE: large++; break;
            case FrameStatus::NEED_MORE: break;
            }
        });
    }
    DMQ_ASSERT_TRUE(frames == 2 && crc == 1 && header == 1 && large == 1);
    DMQ_ASSERT_TRUE(seqs.size() == 2 && seqs[0] == 1 && seqs[1] == 5);
    std::cout << "Codec_ResyncAndErrors() complete!" << std::endl;
}

/// A header whose length runs past the end of a cut-short frame swallows the
/// next frame as payload: the CRC fails, and the rescan of the dropped bytes
/// finds that frame, and one that starts in the dropped bytes and ends in
/// bytes put afterwards
void Codec_RescanFindsFrameInsideDropped()
{
    FrameDecoder<MAX_PAYLOAD> dec;
    auto good1 = HandFrame(21, 1, { 0x10, 0x20, 0x30 });            // 15 bytes
    auto good2 = HandFrame(22, 2, { 0x40, 0x50, 0x60, 0x70 });      // 16 bytes
    auto cut = HandFrame(20, 9, std::vector<uint8_t>(20, 0x33));
    // The cut frame's header claims 20 payload bytes + CRC (22 bytes); it got
    // 3 of them, then good1 (15) and the first 4 bytes of good2 fill the rest
    std::vector<uint8_t> stream(cut.begin(), cut.begin() + DmqHeader::HEADER_SIZE + 3);
    stream.insert(stream.end(), good1.begin(), good1.end());
    stream.insert(stream.end(), good2.begin(), good2.end());

    std::vector<uint16_t> seqs;
    std::vector<std::vector<uint8_t>> payloads;
    int crc = 0;
    for (uint8_t b : stream) {
        Feed(dec, b, [&](FrameStatus status) {
            if (status == FrameStatus::FRAME) {
                seqs.push_back(dec.Header().GetSeqNum());
                payloads.emplace_back(dec.Payload(), dec.Payload() + dec.PayloadSize());
            } else if (status == FrameStatus::BAD_CRC) {
                crc++;
            } else {
                DMQ_ASSERT_TRUE(status == FrameStatus::NEED_MORE);
            }
        });
    }
    DMQ_ASSERT_TRUE(crc == 1);
    DMQ_ASSERT_TRUE(seqs.size() == 2 && seqs[0] == 1 && seqs[1] == 2);
    DMQ_ASSERT_TRUE(payloads[0] == std::vector<uint8_t>({ 0x10, 0x20, 0x30 }));
    DMQ_ASSERT_TRUE(payloads[1] == std::vector<uint8_t>({ 0x40, 0x50, 0x60, 0x70 }));
    DMQ_ASSERT_TRUE(!dec.InFrame() && !dec.Pending());

    // The same through a transport: Receive() reports the bad CRC once, then
    // returns both frames
    Link link;
    link.b.SetSendTransport(nullptr);
    link.aToB.Push(stream.data(), stream.size());
    DmqHeader h;
    ByteReader is;
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == -1);
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == 0 && h.GetSeqNum() == 1 && is.size() == 3);
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == 0 && h.GetSeqNum() == 2 && is.size() == 4);
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(link.b.GetRecvErrorCount() == 1);
    std::cout << "Codec_RescanFindsFrameInsideDropped() complete!" << std::endl;
}

/// A second bad frame found while rescanning the first one's bytes is dropped
/// in turn (its bytes rejoin the queue ahead of the rest), and the good frame
/// after it still comes out. A frame cut short by silence (TRUNCATED) is
/// rescanned too
void Codec_NestedFailAndTruncatedRescan()
{
    // cut: header claiming 30 payload bytes (+ 2 CRC = 32 bytes after it):
    // 3 junk, a bad-CRC frame (14 bytes), a good frame (15 bytes)
    auto cut = HandFrame(40, 9, std::vector<uint8_t>(30, 0x33));
    auto badCrc = HandFrame(41, 1, { 9, 9 });
    badCrc.back() ^= 0xFF;
    auto good = HandFrame(42, 2, { 0x10, 0x20, 0x30 });
    std::vector<uint8_t> stream(cut.begin(), cut.begin() + DmqHeader::HEADER_SIZE);
    const uint8_t junk[] = { 0x01, 0x02, 0x03 };
    stream.insert(stream.end(), junk, junk + 3);
    stream.insert(stream.end(), badCrc.begin(), badCrc.end());
    stream.insert(stream.end(), good.begin(), good.end());
    DMQ_ASSERT_TRUE(stream.size() == DmqHeader::HEADER_SIZE + 32);
    auto after = HandFrame(43, 3, { 0x44 });
    stream.insert(stream.end(), after.begin(), after.end());

    FrameDecoder<MAX_PAYLOAD> dec;
    std::vector<uint16_t> seqs;
    int crc = 0;
    for (uint8_t b : stream) {
        Feed(dec, b, [&](FrameStatus status) {
            if (status == FrameStatus::FRAME)
                seqs.push_back(dec.Header().GetSeqNum());
            else if (status == FrameStatus::BAD_CRC)
                crc++;
        });
    }
    DMQ_ASSERT_TRUE(crc == 2);
    DMQ_ASSERT_TRUE(seqs.size() == 2 && seqs[0] == 2 && seqs[1] == 3);

    // Truncated: a header claiming 20 bytes, then only a whole good frame, then
    // silence. Receive() reports TRUNCATED, and the next one finds the frame
    Link link;
    link.b.SetSendTransport(nullptr);
    auto cut2 = HandFrame(44, 9, std::vector<uint8_t>(20, 0x33));
    link.aToB.Push(cut2.data(), DmqHeader::HEADER_SIZE);
    link.aToB.Push(good.data(), good.size());
    std::vector<StreamError> errors;
    link.b.SetRecvErrorHandler(dmq::MakeDelegate([&](StreamError e) { errors.push_back(e); }));
    DmqHeader h;
    ByteReader is;
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == -1);
    DMQ_ASSERT_TRUE(errors.size() == 1 && errors[0] == StreamError::TRUNCATED);
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == 0 && h.GetSeqNum() == 2 && is.size() == 3);
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == ITransport::RECEIVE_NO_DATA);
    std::cout << "Codec_NestedFailAndTruncatedRescan() complete!" << std::endl;
}

/// Reset() drops a partial frame; the next whole one decodes
void Codec_ResetDropsPartial()
{
    FrameDecoder<MAX_PAYLOAD> dec;
    auto frame = HandFrame(8, 8, { 4, 5, 6, 7 });
    for (size_t i = 0; i < 6; i++)
        DMQ_ASSERT_TRUE(dec.Put(frame[i]) == FrameStatus::NEED_MORE);
    DMQ_ASSERT_TRUE(dec.InFrame());
    dec.Reset();
    DMQ_ASSERT_TRUE(!dec.InFrame());
    FrameStatus last = FrameStatus::NEED_MORE;
    for (uint8_t b : frame)
        last = dec.Put(b);
    DMQ_ASSERT_TRUE(last == FrameStatus::FRAME && dec.Header().GetSeqNum() == 8);
    std::cout << "Codec_ResetDropsPartial() complete!" << std::endl;
}

// --------------------------------------------------------------------------
// FramedStreamTransport
// --------------------------------------------------------------------------

void Transport_SendReceive_BothDirections()
{
    Link link;
    link.a.SetSendTransport(nullptr);   // no ACKs in this test
    link.b.SetSendTransport(nullptr);
    DmqHeader h;
    uint32_t v = 0;
    for (uint16_t i = 0; i < 20; i++) {
        DMQ_ASSERT_TRUE(SendU32(link.a, 10, i, 1000u + i) == 0);
        DMQ_ASSERT_TRUE(SendU32(link.b, 11, i, 2000u + i) == 0);
    }
    for (uint16_t i = 0; i < 20; i++) {
        DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == 0 && h.GetId() == 10 && h.GetSeqNum() == i && v == 1000u + i);
        DMQ_ASSERT_TRUE(RecvU32(link.a, h, v) == 0 && h.GetId() == 11 && h.GetSeqNum() == i && v == 2000u + i);
    }
    ByteReader is;
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == ITransport::RECEIVE_NO_DATA);   // idle line
    DMQ_ASSERT_TRUE(is.remaining() == 0);
    DMQ_ASSERT_TRUE(link.a.GetRecvErrorCount() == 0 && link.b.GetRecvErrorCount() == 0);
    std::cout << "Transport_SendReceive_BothDirections() complete!" << std::endl;
}

/// Over MaxPayload fails Send() and is counted; exactly MaxPayload goes through
void Transport_PayloadLimit()
{
    Link link;
    link.b.SetSendTransport(nullptr);
    DmqHeader h;
    h.SetId(20);
    ByteWriter big;
    std::vector<char> bytes(MAX_PAYLOAD + 1, 'x');
    big.write(bytes.data(), bytes.size());
    DMQ_ASSERT_TRUE(link.a.Send(big, h) == -1);
    DMQ_ASSERT_TRUE(link.a.GetSendErrorCount() == 1);
    DMQ_ASSERT_TRUE(link.aToB.Written() == 0);   // nothing reached the line

    ByteWriter full;
    full.write(bytes.data(), MAX_PAYLOAD);
    DMQ_ASSERT_TRUE(link.a.Send(full, h) == 0);
    ByteReader is;
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == 0 && is.remaining() == MAX_PAYLOAD);
    std::cout << "Transport_PayloadLimit() complete!" << std::endl;
}

/// Line noise and a corrupted frame are skipped or reported; a frame cut short
/// is dropped as TRUNCATED once the frame timeout passes; the next good frame
/// comes through each time
void Transport_ErrorsReported()
{
    Link link;
    link.b.SetSendTransport(nullptr);
    std::vector<StreamError> errors;
    std::mutex errorsMutex;
    link.b.SetRecvErrorHandler(dmq::MakeDelegate([&](StreamError e) {
        std::lock_guard<std::mutex> lock(errorsMutex);
        errors.push_back(e);
    }));

    // Noise, then a frame with a flipped payload bit, then a good frame
    const uint8_t noise[] = { 0x01, 0xAA, 0x02, 0x55 };
    link.aToB.Push(noise, sizeof(noise));
    auto bad = HandFrame(30, 1, { 1, 2, 3, 4 });
    bad[DmqHeader::HEADER_SIZE] ^= 0x01;
    link.aToB.Push(bad.data(), bad.size());
    DMQ_ASSERT_TRUE(SendU32(link.a, 30, 2, 42) == 0);

    DmqHeader h;
    uint32_t v = 0;
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == -1);                       // the bad CRC
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == 0 && h.GetSeqNum() == 2 && v == 42);

    // Half a frame, then silence: TRUNCATED after the frame timeout
    auto cut = HandFrame(30, 3, { 7, 7, 7, 7 });
    link.aToB.Push(cut.data(), 8);
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == -1);
    DMQ_ASSERT_TRUE(SendU32(link.a, 30, 4, 43) == 0);
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == 0 && h.GetSeqNum() == 4 && v == 43);

    {
        std::lock_guard<std::mutex> lock(errorsMutex);
        DMQ_ASSERT_TRUE(errors.size() == 2);
        DMQ_ASSERT_TRUE(errors[0] == StreamError::BAD_CRC);
        DMQ_ASSERT_TRUE(errors[1] == StreamError::TRUNCATED);
    }
    DMQ_ASSERT_TRUE(link.b.GetRecvErrorCount() == 2);

    // A failed write fails Send(), counted and reported
    std::atomic<int> writeErrors{ 0 };
    link.a.SetRecvErrorHandler(dmq::MakeDelegate([&](StreamError e) {
        if (e == StreamError::WRITE_FAILED) writeErrors++;
    }));
    link.aEnd.failWrites = true;
    DMQ_ASSERT_TRUE(SendU32(link.a, 30, 5, 44) == -1);
    DMQ_ASSERT_TRUE(writeErrors == 1 && link.a.GetSendErrorCount() == 1);
    link.aEnd.failWrites = false;

    // A bad header, an oversized length and a failed read, each reported with its kind
    auto badHeader = HandFrame(30, 7, {});
    badHeader[3] = 99;   // version byte
    link.aToB.Push(badHeader.data(), badHeader.size());
    auto tooLarge = HandFrame(30, 8, std::vector<uint8_t>(MAX_PAYLOAD + 1, 0x11));
    link.aToB.Push(tooLarge.data(), DmqHeader::HEADER_SIZE);   // the header alone is enough
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == -1);
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == -1);
    link.bEnd.failReads = true;
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == -1);
    link.bEnd.failReads = false;
    {
        std::lock_guard<std::mutex> lock(errorsMutex);
        DMQ_ASSERT_TRUE(errors.size() == 5);
        DMQ_ASSERT_TRUE(errors[2] == StreamError::BAD_HEADER);
        DMQ_ASSERT_TRUE(errors[3] == StreamError::TOO_LARGE);
        DMQ_ASSERT_TRUE(errors[4] == StreamError::READ_FAILED);
    }

    // A detached stream: both fail
    link.b.Detach();
    ByteReader is;
    DMQ_ASSERT_TRUE(link.b.Receive(is, h) == -1);
    DMQ_ASSERT_TRUE(SendU32(link.b, 30, 6, 45) == -1);
    std::cout << "Transport_ErrorsReported() complete!" << std::endl;
}

/// B ACKs what it receives; A's ACK clears its TransportMonitor entry
void Transport_Ack_TransportMonitor()
{
    Link link;
    dmq::util::TransportMonitor monitor(std::chrono::duration_cast<dmq::Duration>(std::chrono::milliseconds(50)));
    link.a.SetTransportMonitor(&monitor);
    std::atomic<int> success{ 0 };
    auto conn = monitor.OnSendStatus.Connect(dmq::MakeDelegate(
        [&](DelegateRemoteId, uint16_t seq, dmq::util::TransportMonitor::Status status) {
            if (status == dmq::util::TransportMonitor::Status::SUCCESS && seq == 9) success++;
        }));

    DMQ_ASSERT_TRUE(monitor.Add(9, 40));
    DMQ_ASSERT_TRUE(SendU32(link.a, 40, 9, 900) == 0);
    DmqHeader h;
    uint32_t v = 0;
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == 0 && v == 900);   // B sends the ACK
    ByteReader is;
    DMQ_ASSERT_TRUE(link.a.Receive(is, h) == 0);               // A takes it
    DMQ_ASSERT_TRUE(h.GetId() == dmq::ACK_REMOTE_ID && h.GetSeqNum() == 9);
    DMQ_ASSERT_TRUE(success == 1);

    // The ACK's status callback runs outside the receive lock: it may call
    // back into the transport (here a setter that takes that lock)
    std::atomic<int> reentered{ 0 };
    auto conn2 = monitor.OnSendStatus.Connect(dmq::MakeDelegate(
        [&](DelegateRemoteId, uint16_t, dmq::util::TransportMonitor::Status) {
            link.a.SetTransportMonitor(&monitor);
            reentered++;
        }));
    DMQ_ASSERT_TRUE(monitor.Add(10, 40));
    DMQ_ASSERT_TRUE(SendU32(link.a, 40, 10, 1000) == 0);
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == 0 && v == 1000);
    DMQ_ASSERT_TRUE(link.a.Receive(is, h) == 0 && h.GetSeqNum() == 10);
    DMQ_ASSERT_TRUE(reentered == 1);
    std::cout << "Transport_Ack_TransportMonitor() complete!" << std::endl;
}

/// A line that never stops sending noise (a floating RX pin, another
/// protocol): Receive() still returns RECEIVE_NO_DATA within about its
/// receive timeout, and a frame that then arrives is read
void Transport_EndlessNoise_ReturnsNoData()
{
    Link link;
    link.b.SetSendTransport(nullptr);
    link.b.SetRecvTimeout(50ms);
    std::atomic<bool> stop{ false };
    std::thread noise([&] {
        const uint8_t junk[] = { 0x13, 0x37, 0x00, 0xFF };
        while (!stop) {
            link.aToB.Push(junk, sizeof(junk));
            std::this_thread::sleep_for(1ms);
        }
    });
    DmqHeader h;
    uint32_t v = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const int rc = RecvU32(link.b, h, v);
    const auto took = std::chrono::steady_clock::now() - t0;
    stop = true;
    noise.join();
    DMQ_ASSERT_TRUE(rc == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(took < 1s);   // not stuck on the noise
    DMQ_ASSERT_TRUE(link.b.GetRecvErrorCount() == 0);   // noise isn't an error

    DMQ_ASSERT_TRUE(SendU32(link.a, 80, 1, 81) == 0);
    int got;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do { got = RecvU32(link.b, h, v); } while (got == ITransport::RECEIVE_NO_DATA && std::chrono::steady_clock::now() < deadline);
    DMQ_ASSERT_TRUE(got == 0 && v == 81);
    std::cout << "Transport_EndlessNoise_ReturnsNoData() complete!" << std::endl;
}

/// A line sending 0xAA without end: the decoder stays on "first marker byte
/// seen", never inside a frame, and Receive() still returns RECEIVE_NO_DATA in
/// about its receive timeout
void Transport_EndlessMarkerStart_ReturnsNoData()
{
    Link link;
    link.b.SetSendTransport(nullptr);
    link.b.SetRecvTimeout(50ms);
    std::atomic<bool> stop{ false };
    std::thread noise([&] {
        uint8_t aa[16];
        std::memset(aa, 0xAA, sizeof(aa));
        while (!stop) {
            link.aToB.Push(aa, sizeof(aa));
            std::this_thread::sleep_for(1ms);
        }
    });
    DmqHeader h;
    uint32_t v = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const int rc = RecvU32(link.b, h, v);
    const auto took = std::chrono::steady_clock::now() - t0;
    stop = true;
    noise.join();
    DMQ_ASSERT_TRUE(rc == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(took < 1s);
    DMQ_ASSERT_TRUE(link.b.GetRecvErrorCount() == 0);
    std::cout << "Transport_EndlessMarkerStart_ReturnsNoData() complete!" << std::endl;
}

/// The marker's 0xAA arrives, Receive() times out, then the rest arrives: the
/// decoder kept the 0xAA, so the next Receive() returns the frame
void Transport_MarkerSplitAcrossReceives()
{
    Link link;
    link.b.SetSendTransport(nullptr);
    std::vector<uint8_t> p(4);
    const uint32_t value = 0xCAFE0001u;
    std::memcpy(p.data(), &value, 4);
    auto frame = HandFrame(90, 3, p);
    link.aToB.Push(frame.data(), 1);                                   // 0xAA only
    DmqHeader h;
    uint32_t v = 0;
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == ITransport::RECEIVE_NO_DATA);
    link.aToB.Push(frame.data() + 1, frame.size() - 1);                // 0x55 onwards
    DMQ_ASSERT_TRUE(RecvU32(link.b, h, v) == 0 && h.GetSeqNum() == 3 && v == value);
    DMQ_ASSERT_TRUE(link.b.GetRecvErrorCount() == 0);
    std::cout << "Transport_MarkerSplitAcrossReceives() complete!" << std::endl;
}

/// The error handler sends, and that Send() fails too: the second failure is
/// counted and reported globally, but doesn't call the handler again (no
/// recursion, no deadlock on the handler's lock)
void Transport_ErrorHandlerReentry()
{
    GlobalErrors global;
    Link link;
    std::atomic<int> calls{ 0 };
    std::atomic<int> innerSend{ 99 };
    link.a.SetRecvErrorHandler(dmq::MakeDelegate([&](StreamError e) {
        DMQ_ASSERT_TRUE(e == StreamError::WRITE_FAILED);
        calls++;
        innerSend = SendU32(link.a, 31, 2, 2);   // fails: writes still fail
    }));
    link.aEnd.failWrites = true;
    DMQ_ASSERT_TRUE(SendU32(link.a, 31, 1, 1) == -1);
    link.aEnd.failWrites = false;
    DMQ_ASSERT_TRUE(calls == 1);
    DMQ_ASSERT_TRUE(innerSend == -1);
    DMQ_ASSERT_TRUE(link.a.GetSendErrorCount() == 2);
    DMQ_ASSERT_TRUE(global.Find(ErrorSource::TRANSPORT, static_cast<int>(StreamError::WRITE_FAILED)).size() == 2);
    std::cout << "Transport_ErrorHandlerReentry() complete!" << std::endl;
}

/// Two threads sending at once: every frame arrives whole (Send() holds the
/// line for a whole frame), each thread's in its own order
void Transport_ConcurrentSenders()
{
    Link link;
    link.b.SetSendTransport(nullptr);
    constexpr uint16_t COUNT = 300;
    auto sender = [&](DelegateRemoteId id) {
        for (uint16_t i = 0; i < COUNT; i++)
            DMQ_ASSERT_TRUE(SendU32(link.a, id, i, (static_cast<uint32_t>(id) << 16) | i) == 0);
    };
    std::thread t1(sender, 50), t2(sender, 51);

    uint16_t next[2] = { 0, 0 };
    int received = 0;
    DmqHeader h;
    uint32_t v = 0;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (received < 2 * COUNT && std::chrono::steady_clock::now() < deadline) {
        const int rc = RecvU32(link.b, h, v);
        if (rc == ITransport::RECEIVE_NO_DATA)
            continue;
        DMQ_ASSERT_TRUE(rc == 0);
        const int k = h.GetId() - 50;
        DMQ_ASSERT_TRUE(k == 0 || k == 1);
        DMQ_ASSERT_TRUE(h.GetSeqNum() == next[k] && v == ((static_cast<uint32_t>(h.GetId()) << 16) | next[k]));
        next[k]++;
        received++;
    }
    t1.join();
    t2.join();
    DMQ_ASSERT_TRUE(received == 2 * COUNT && link.b.GetRecvErrorCount() == 0);
    std::cout << "Transport_ConcurrentSenders() complete!" << std::endl;
}

// A remote delegate call across the link
std::atomic<int> s_remoteSum{ 0 };
void RemoteTarget(int a, int b) { s_remoteSum += a + b; }

void Transport_RemoteDelegate_EndToEnd()
{
    Link link;
    link.a.SetSendTransport(nullptr);   // A ignores B's ACKs here
    link.b.SetSendTransport(nullptr);
    constexpr DelegateRemoteId ID = 60;
    dmq::serialization::raw::Serializer<void(int, int)> ser;
    RemoteChannel<void(int, int)> sender(link.a, ser, ID);
    DelegateFreeRemote<void(int, int)> receiver(&RemoteTarget, ID);
    receiver.SetSerializer(&ser);

    s_remoteSum = 0;
    sender(2, 3);
    sender(10, 20);
    for (int i = 0; i < 2; i++) {
        ByteReader is;
        DmqHeader h;
        DMQ_ASSERT_TRUE(link.b.Receive(is, h) == 0 && h.GetId() == ID);
        receiver.Invoke(is);
    }
    DMQ_ASSERT_TRUE(s_remoteSum == 35);
    std::cout << "Transport_RemoteDelegate_EndToEnd() complete!" << std::endl;
}

// --------------------------------------------------------------------------
// IsrByteStream
// --------------------------------------------------------------------------

void IsrStream_WakeTimeoutOverflow()
{
    IsrByteStream<16> stream;
    uint8_t buf[32] = {};

    // Nothing there: times out with 0
    const auto t0 = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(stream.Read(buf, sizeof(buf), std::chrono::milliseconds(30)) == 0);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 >= 25ms);

    // A "driver" thread puts bytes while the reader waits: woken, not timed out
    std::thread producer([&] {
        std::this_thread::sleep_for(20ms);
        const uint8_t data[] = { 1, 2, 3 };
        stream.PutFromIsr(data, sizeof(data));
    });
    const auto t1 = std::chrono::steady_clock::now();
    int n = stream.Read(buf, sizeof(buf), std::chrono::seconds(5));
    producer.join();
    DMQ_ASSERT_TRUE(n >= 1 && buf[0] == 1);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t1 < 2s);
    while (n < 3)
        n += stream.Read(buf + n, sizeof(buf) - n, std::chrono::milliseconds(100));
    DMQ_ASSERT_TRUE(buf[1] == 2 && buf[2] == 3);

    // Full ring: the extra bytes are dropped and counted, the rest kept in order
    for (int i = 0; i < 20; i++)
        stream.PutFromIsr(static_cast<uint8_t>(i));
    DMQ_ASSERT_TRUE(stream.GetOverflowCount() == 4);
    n = stream.Read(buf, sizeof(buf), std::chrono::milliseconds(10));
    DMQ_ASSERT_TRUE(n == 16 && buf[0] == 0 && buf[15] == 15);
    std::cout << "IsrStream_WakeTimeoutOverflow() complete!" << std::endl;
}

/// A transport over an IsrByteStream, bytes fed from another thread in small
/// irregular blocks, as a UART interrupt would
void IsrStream_UnderTransport()
{
    struct IsrEnd : IByteStream
    {
        IsrByteStream<256> rx;
        bool Write(const uint8_t*, size_t) override { return true; }
        int Read(uint8_t* buf, size_t len, dmq::Duration t) override { return rx.Read(buf, len, t); }
    } end;
    TestTransport t(end);
    t.SetSendTransport(nullptr);
    t.SetRecvTimeout(50ms);

    std::vector<uint8_t> bytes;
    for (uint16_t i = 0; i < 50; i++) {
        uint32_t v = 7000u + i;
        std::vector<uint8_t> p(4);
        std::memcpy(p.data(), &v, 4);
        auto f = HandFrame(70, i, p);
        bytes.insert(bytes.end(), f.begin(), f.end());
    }
    std::thread isr([&] {
        size_t pos = 0, step = 1, sincePause = 0;
        while (pos < bytes.size()) {
            const size_t n = (std::min)(step, bytes.size() - pos);
            end.rx.PutFromIsr(bytes.data() + pos, n);
            pos += n;
            sincePause += n;
            step = step % 7 + 1;
            if (sincePause >= 64) {
                // Like a UART at a finite baud rate: the reader keeps up, the
                // ring never fills (an overflow would fail a frame's CRC)
                std::this_thread::sleep_for(2ms);
                sincePause = 0;
            }
        }
    });
    DmqHeader h;
    uint32_t v = 0;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (uint16_t i = 0; i < 50; i++) {
        int rc;
        do { rc = RecvU32(t, h, v); }
        while (rc == ITransport::RECEIVE_NO_DATA && std::chrono::steady_clock::now() < deadline);
        DMQ_ASSERT_TRUE(rc == 0 && h.GetSeqNum() == i && v == 7000u + i);
    }
    isr.join();
    DMQ_ASSERT_TRUE(end.rx.GetOverflowCount() == 0);
    DMQ_ASSERT_TRUE(t.GetRecvErrorCount() == 0);
    std::cout << "IsrStream_UnderTransport() complete!" << std::endl;
}

/// Bytes the ring dropped are reported by the transport's Receive(), outside
/// its locks, once per batch with the count since the last report
void IsrStream_OverflowReportedByReceive()
{
    GlobalErrors global;
    struct IsrEnd : IByteStream
    {
        IsrByteStream<16> rx{ "IsrEnd" };
        bool Write(const uint8_t*, size_t) override { return true; }
        int Read(uint8_t* buf, size_t len, dmq::Duration t) override { return rx.Read(buf, len, t); }
        bool TakeError(StreamFault& fault) override { return rx.TakeError(fault); }
    } end;
    TestTransport t(end);
    t.SetSendTransport(nullptr);
    t.SetRecvTimeout(10ms);

    for (int i = 0; i < 20; i++)
        end.rx.PutFromIsr(0x01);   // noise: 4 bytes dropped
    ByteReader is;
    DmqHeader h;
    DMQ_ASSERT_TRUE(t.Receive(is, h) == ITransport::RECEIVE_NO_DATA);
    auto events = global.Find(ErrorSource::TRANSPORT, TRANSPORT_ERR_RX_OVERFLOW);
    DMQ_ASSERT_TRUE(events.size() == 1 && events[0].aux == 4);

    // Nothing new: nothing reported. Three more: reported with 3
    DMQ_ASSERT_TRUE(t.Receive(is, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(global.Find(ErrorSource::TRANSPORT, TRANSPORT_ERR_RX_OVERFLOW).size() == 1);
    for (int i = 0; i < 19; i++)
        end.rx.PutFromIsr(0x01);
    DMQ_ASSERT_TRUE(t.Receive(is, h) == ITransport::RECEIVE_NO_DATA);
    events = global.Find(ErrorSource::TRANSPORT, TRANSPORT_ERR_RX_OVERFLOW);
    DMQ_ASSERT_TRUE(events.size() == 2 && events[1].aux == 3);
    std::cout << "IsrStream_OverflowReportedByReceive() complete!" << std::endl;
}

// --------------------------------------------------------------------------
// TransportAck.h (the ACK step every transport shares)
// --------------------------------------------------------------------------

void TransportAck_Helpers()
{
    struct RecordingMonitor : ITransportMonitor
    {
        std::vector<uint16_t> removed;
        bool Add(uint16_t, DelegateRemoteId) override { return true; }
        void Remove(uint16_t seq) override { removed.push_back(seq); }
    } monitor;
    struct RecordingTransport : ITransport
    {
        std::vector<DmqHeader> sent;
        size_t payloadBytes = 0;
        int Send(const ByteWriter& os, const DmqHeader& h) override
        {
            sent.push_back(h);
            payloadBytes += os.size();
            return 0;
        }
        int Receive(ByteReader&, DmqHeader&) override { return RECEIVE_NO_DATA; }
    } transport;

    // An ACK clears its entry and sends nothing
    DmqHeader ack(dmq::ACK_REMOTE_ID, 21);
    AckReceived(ack, &monitor, &transport);
    DMQ_ASSERT_TRUE(monitor.removed.size() == 1 && monitor.removed[0] == 21);
    DMQ_ASSERT_TRUE(transport.sent.empty());

    // A message is ACKed back: an empty message with the same sequence number
    DmqHeader msg(90, 22);
    AckReceived(msg, &monitor, &transport);
    DMQ_ASSERT_TRUE(transport.sent.size() == 1);
    DMQ_ASSERT_TRUE(transport.sent[0].GetId() == dmq::ACK_REMOTE_ID && transport.sent[0].GetSeqNum() == 22);
    DMQ_ASSERT_TRUE(transport.payloadBytes == 0);
    DMQ_ASSERT_TRUE(monitor.removed.size() == 1);   // not an ACK: nothing removed

    // No monitor, no send transport: an ACK is still recognized; nothing is sent
    DMQ_ASSERT_TRUE(HandleAck(ack, nullptr));
    DMQ_ASSERT_TRUE(!HandleAck(msg, nullptr));
    AckReceived(msg, nullptr, nullptr);
    DMQ_ASSERT_TRUE(transport.sent.size() == 1);

    // EncodeAck(): a header-only frame that decodes back to the ACK (both buffer types)
    char chars[DmqHeader::HEADER_SIZE];
    uint8_t bytes[DmqHeader::HEADER_SIZE];
    EncodeAck(23, chars);
    EncodeAck(23, bytes);
    DMQ_ASSERT_TRUE(std::memcmp(chars, bytes, DmqHeader::HEADER_SIZE) == 0);
    DmqHeader decoded;
    decoded.Decode(bytes);
    DMQ_ASSERT_TRUE(decoded.IsValid() && decoded.GetId() == dmq::ACK_REMOTE_ID);
    DMQ_ASSERT_TRUE(decoded.GetSeqNum() == 23 && decoded.GetLength() == 0);
    std::cout << "TransportAck_Helpers() complete!" << std::endl;
}

// ---------------------------------------------------------------------------
// RS-485 half-duplex adapter: DE/!RE ordering, flush, turnaround, echo drain,
// and fail-safe DE release on write failure.
// ---------------------------------------------------------------------------
void Rs485_DirectionFlushEchoAndFailSafe()
{
#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
    static_assert(dmq::databus::detail::HasLinkNodeTransportApi<Rs485Transport<>>::value,
                  "Rs485Transport must satisfy HasLinkNodeTransportApi");
#endif

    Pipe aToB, bToA;

    // Echoing PipeEnd: when echo == true, every written byte also lands in local RX
    struct EchoPipeEnd : public IByteStream
    {
        Pipe& tx;
        Pipe& rx;
        bool  echo = false;
        bool  failWrites = false;
        std::vector<std::string>* log = nullptr;

        EchoPipeEnd(Pipe& t, Pipe& r) : tx(t), rx(r) {}

        bool Write(const uint8_t* data, size_t len) override
        {
            if (log) log->push_back("W");
            if (failWrites) return false;
            tx.Push(data, len);
            if (echo) rx.Push(data, len);
            return true;
        }
        int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
        {
            return rx.Pop(buf, len, timeout);
        }
    };

    struct HookState
    {
        std::vector<std::string> events;
        bool deAsserted = false;
        bool flushOk = true;
    } hookA;

    EchoPipeEnd rawA(aToB, bToA);
    rawA.echo = true;
    rawA.log = &hookA.events;
    PipeEnd rawB(bToA, aToB);

    Rs485Config cfgA{};
    cfgA.ctx = &hookA;
    cfgA.setTxEnable = [](bool en, void* ctx) {
        auto* s = static_cast<HookState*>(ctx);
        s->deAsserted = en;
        s->events.push_back(en ? "DE1" : "DE0");
    };
    cfgA.flushTx = [](void* ctx) -> bool {
        auto* s = static_cast<HookState*>(ctx);
        s->events.push_back("FLUSH");
        return s->flushOk;
    };
    cfgA.delayUs = [](uint32_t us, void* ctx) {
        auto* s = static_cast<HookState*>(ctx);
        s->events.push_back(us == 15u ? "PRE" : "POST");
    };
    cfgA.preTxDelayUs = 15u;
    cfgA.postTxDelayUs = 25u;
    cfgA.discardLocalEcho = true;

    Rs485Transport<MAX_PAYLOAD> txA, rxB;
    DMQ_ASSERT_TRUE(txA.Create(rawA, cfgA) == 0);
    DMQ_ASSERT_TRUE(rxB.Create(rawB, Rs485Config{}) == 0);
    txA.SetSendTransport(nullptr);
    rxB.SetSendTransport(nullptr);
    txA.SetRecvTimeout(50ms);
    rxB.SetRecvTimeout(50ms);

    // Create() puts transceiver in RX mode (DE0)
    DMQ_ASSERT_TRUE(!hookA.deAsserted);
    hookA.events.clear();

    // Send one framed message from A -> B
    ByteWriter bw;
    const char msg[] = "rs485-hello";
    bw.write(msg, sizeof(msg) - 1);
    DMQ_ASSERT_TRUE(txA.Send(bw, DmqHeader(101, 1)) == 0);

    // Exact event sequence: DE1 -> PRE -> W(hdr) -> W(payload) -> W(crc) -> FLUSH -> POST -> DE0
    const std::vector<std::string> expectedEvents = { "DE1", "PRE", "W", "W", "W", "FLUSH", "POST", "DE0" };
    DMQ_ASSERT_TRUE(hookA.events == expectedEvents);
    DMQ_ASSERT_TRUE(!hookA.deAsserted);

    // Peer B receives the exact frame
    ByteReader brB;
    DmqHeader hB;
    DMQ_ASSERT_TRUE(rxB.Receive(brB, hB) == 0);
    DMQ_ASSERT_TRUE(hB.GetId() == 101 && hB.GetSeqNum() == 1);
    DMQ_ASSERT_TRUE(brB.size() == sizeof(msg) - 1);
    DMQ_ASSERT_TRUE(std::memcmp(brB.data(), msg, sizeof(msg) - 1) == 0);

    // Because discardLocalEcho drained A's own echo bytes, B's reply arrives cleanly on A
    ByteWriter replyW;
    const char rep[] = "rs485-reply";
    replyW.write(rep, sizeof(rep) - 1);
    DMQ_ASSERT_TRUE(rxB.Send(replyW, DmqHeader(102, 2)) == 0);

    ByteReader brA;
    DmqHeader hA;
    DMQ_ASSERT_TRUE(txA.Receive(brA, hA) == 0);
    DMQ_ASSERT_TRUE(hA.GetId() == 102 && hA.GetSeqNum() == 2);
    DMQ_ASSERT_TRUE(brA.size() == sizeof(rep) - 1);
    DMQ_ASSERT_TRUE(std::memcmp(brA.data(), rep, sizeof(rep) - 1) == 0);
    DMQ_ASSERT_TRUE(txA.GetRecvErrorCount() == 0);

    // Fail-safe DE release: if inner Write() fails, DE MUST still be de-asserted!
    hookA.events.clear();
    rawA.failWrites = true;
    DMQ_ASSERT_TRUE(txA.Send(bw, DmqHeader(103, 3)) == -1);
    DMQ_ASSERT_TRUE(!hookA.deAsserted);
    DMQ_ASSERT_TRUE(!hookA.events.empty() && hookA.events.back() == "DE0");

    txA.Close();
    rxB.Close();
    std::cout << "Rs485_DirectionFlushEchoAndFailSafe() complete!" << std::endl;
}

/// discardLocalEcho set, but the transceiver doesn't echo: once the frame has
/// been out echoDrainTimeoutMs, Receive() gives up on the echo and reports the
/// missing bytes; the peer's next frame is then read whole
void Rs485_EchoMissingReported()
{
    GlobalErrors global;
    Pipe aToB, bToA;
    PipeEnd rawA(aToB, bToA);   // no echo
    PipeEnd rawB(bToA, aToB);
    Rs485Config cfgA{};
    cfgA.discardLocalEcho = true;
    cfgA.echoDrainTimeoutMs = 20u;
    Rs485Transport<MAX_PAYLOAD> a, b;
    DMQ_ASSERT_TRUE(a.Create(rawA, cfgA) == 0);
    DMQ_ASSERT_TRUE(b.Create(rawB, Rs485Config{}) == 0);
    a.SetSendTransport(nullptr);
    b.SetSendTransport(nullptr);
    a.SetRecvTimeout(30ms);
    b.SetRecvTimeout(30ms);

    DMQ_ASSERT_TRUE(SendU32(a, 50, 1, 5001) == 0);
    const size_t frameBytes = aToB.Written();
    DmqHeader h;
    uint32_t v = 0;
    DMQ_ASSERT_TRUE(RecvU32(b, h, v) == 0 && v == 5001);

    std::this_thread::sleep_for(30ms);
    DMQ_ASSERT_TRUE(RecvU32(a, h, v) == ITransport::RECEIVE_NO_DATA);   // gives up on the echo
    auto events = global.Find(ErrorSource::TRANSPORT, TRANSPORT_ERR_ECHO_MISSING);
    DMQ_ASSERT_TRUE(events.size() == 1 && events[0].aux == static_cast<int>(frameBytes));

    // The echo count is settled: B's reply isn't eaten as echo
    DMQ_ASSERT_TRUE(SendU32(b, 51, 2, 5002) == 0);
    DMQ_ASSERT_TRUE(RecvU32(a, h, v) == 0 && h.GetSeqNum() == 2 && v == 5002);
    DMQ_ASSERT_TRUE(a.GetRecvErrorCount() == 0);

    // A reply that arrives after echoDrainTimeoutMs, while A's Receive() is
    // already waiting: the echo is given up on first, so the reply is whole
    global.Clear();
    a.SetRecvTimeout(200ms);
    DMQ_ASSERT_TRUE(SendU32(a, 50, 3, 5003) == 0);
    DMQ_ASSERT_TRUE(RecvU32(b, h, v) == 0 && v == 5003);
    std::thread late([&] {
        std::this_thread::sleep_for(60ms);
        DMQ_ASSERT_TRUE(SendU32(b, 51, 4, 5004) == 0);
    });
    const int lateRc = RecvU32(a, h, v);
    late.join();
    DMQ_ASSERT_TRUE(lateRc == 0 && h.GetSeqNum() == 4 && v == 5004);
    DMQ_ASSERT_TRUE(global.Find(ErrorSource::TRANSPORT, TRANSPORT_ERR_ECHO_MISSING).size() == 1);

    // A failed frame, then a good one: only the good frame's missing echo is
    // reported (the failure was reported by Send())
    global.Clear();
    a.SetRecvTimeout(30ms);
    rawA.failWrites = true;
    DMQ_ASSERT_TRUE(SendU32(a, 50, 5, 5005) == -1);
    rawA.failWrites = false;
    const size_t before = aToB.Written();
    DMQ_ASSERT_TRUE(SendU32(a, 50, 6, 5006) == 0);
    const size_t goodBytes = aToB.Written() - before;
    DMQ_ASSERT_TRUE(RecvU32(b, h, v) == 0 && v == 5006);
    std::this_thread::sleep_for(30ms);
    DMQ_ASSERT_TRUE(RecvU32(a, h, v) == ITransport::RECEIVE_NO_DATA);
    events = global.Find(ErrorSource::TRANSPORT, TRANSPORT_ERR_ECHO_MISSING);
    DMQ_ASSERT_TRUE(events.size() == 1 && events[0].aux == static_cast<int>(goodBytes));

    // An echoing line: a failed frame (nothing sent, nothing echoed), then a
    // good one whose echo comes back. Nothing is reported missing, and the
    // peer's reply is read whole
    struct EchoEnd : IByteStream
    {
        Pipe& tx;
        Pipe& rx;
        std::atomic<bool> failWrites{ false };
        EchoEnd(Pipe& t, Pipe& r) : tx(t), rx(r) {}
        bool Write(const uint8_t* data, size_t len) override
        {
            if (failWrites)
                return false;
            tx.Push(data, len);
            rx.Push(data, len);   // the local echo
            return true;
        }
        int Read(uint8_t* buf, size_t len, dmq::Duration t) override { return rx.Pop(buf, len, t); }
    };
    Pipe eToB, bToE;
    EchoEnd rawE(eToB, bToE);
    PipeEnd rawF(bToE, eToB);
    Rs485Transport<MAX_PAYLOAD> e, f;
    DMQ_ASSERT_TRUE(e.Create(rawE, cfgA) == 0);
    DMQ_ASSERT_TRUE(f.Create(rawF, Rs485Config{}) == 0);
    e.SetSendTransport(nullptr);
    f.SetSendTransport(nullptr);
    e.SetRecvTimeout(30ms);
    f.SetRecvTimeout(30ms);
    global.Clear();
    rawE.failWrites = true;
    DMQ_ASSERT_TRUE(SendU32(e, 60, 1, 6001) == -1);
    rawE.failWrites = false;
    DMQ_ASSERT_TRUE(SendU32(e, 60, 2, 6002) == 0);
    DMQ_ASSERT_TRUE(RecvU32(f, h, v) == 0 && h.GetSeqNum() == 2 && v == 6002);
    std::this_thread::sleep_for(30ms);
    DMQ_ASSERT_TRUE(RecvU32(e, h, v) == ITransport::RECEIVE_NO_DATA);   // echo dropped, rest given up on
    DMQ_ASSERT_TRUE(SendU32(f, 61, 3, 6003) == 0);
    DMQ_ASSERT_TRUE(RecvU32(e, h, v) == 0 && h.GetSeqNum() == 3 && v == 6003);
    DMQ_ASSERT_TRUE(global.Find(ErrorSource::TRANSPORT, TRANSPORT_ERR_ECHO_MISSING).empty());
    DMQ_ASSERT_TRUE(e.GetRecvErrorCount() == 0);
    std::cout << "Rs485_EchoMissingReported() complete!" << std::endl;
}

// ---------------------------------------------------------------------------
// STM32 USB-CDC adapter: single-packet coalescing, USBD_BUSY retries, USBD_FAIL
// abort, and OnRxFromIsr round-trip.
// ---------------------------------------------------------------------------
void Stm32UsbCdc_BusyRetryAndRoundTrip()
{
#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
    static_assert(dmq::databus::detail::HasLinkNodeTransportApi<Stm32UsbCdcTransport<>>::value,
                  "Stm32UsbCdcTransport must satisfy HasLinkNodeTransportApi");
#endif

    struct MockUsbHost
    {
        Stm32UsbCdcTransport<MAX_PAYLOAD>* peer = nullptr;
        int busyRemaining = 0;
        int txCalls = 0;
        int okCalls = 0;
        bool hardFail = false;
        const uint8_t* lastOk = nullptr;   ///< The buffer the "USB" last took (may still be sending)

        static uint8_t TxFn(uint8_t* buf, uint16_t len, void* ctx)
        {
            auto* h = static_cast<MockUsbHost*>(ctx);
            ++h->txCalls;
            if (h->hardFail) {
                return 2u; // USBD_FAIL
            }
            if (h->busyRemaining > 0) {
                --h->busyRemaining;
                return Stm32UsbCdcTransport<MAX_PAYLOAD>::STATUS_BUSY;
            }
            ++h->okCalls;
            h->lastOk = buf;
            if (h->peer) {
                h->peer->OnRxFromIsr(buf, len);
            }
            return Stm32UsbCdcTransport<MAX_PAYLOAD>::STATUS_OK;
        }
    };

    Stm32UsbCdcTransport<MAX_PAYLOAD> devA, devB;
    MockUsbHost hostA{ &devB, 2, 0, 0, false }; // returns USBD_BUSY twice, then succeeds
    MockUsbHost hostB{ &devA, 0, 0, 0, false };

    DMQ_ASSERT_TRUE(devA.Create(&MockUsbHost::TxFn, &hostA, 200u) == 0);
    DMQ_ASSERT_TRUE(devB.Create(&MockUsbHost::TxFn, &hostB, 200u) == 0);
    devA.SetSendTransport(nullptr);
    devB.SetSendTransport(nullptr);
    devB.SetRecvTimeout(50ms);

    ByteWriter bw;
    const char payload[] = "usb-cdc-frame-payload";
    bw.write(payload, sizeof(payload) - 1);
    DMQ_ASSERT_TRUE(devA.Send(bw, DmqHeader(201, 7)) == 0);
    // Coalesced into ONE USB packet: 2 BUSY + 1 OK = 3 txFn calls, 1 OK transfer
    DMQ_ASSERT_TRUE(hostA.okCalls == 1 && hostA.txCalls == 3);

    ByteReader br;
    DmqHeader hdr;
    DMQ_ASSERT_TRUE(devB.Receive(br, hdr) == 0);
    DMQ_ASSERT_TRUE(hdr.GetId() == 201 && hdr.GetSeqNum() == 7);
    DMQ_ASSERT_TRUE(br.size() == sizeof(payload) - 1);
    DMQ_ASSERT_TRUE(std::memcmp(br.data(), payload, sizeof(payload) - 1) == 0);

    // USBD_FAIL aborts immediately without retrying until timeout
    hostA.hardFail = true;
    hostA.txCalls = 0;
    DMQ_ASSERT_TRUE(devA.Send(bw, DmqHeader(202, 8)) == -1);
    DMQ_ASSERT_TRUE(hostA.txCalls == 1);

    // The next frame isn't built in the buffer the USB last took (seq 7's,
    // possibly still going out), also after the failed frame between them
    const uint8_t* sending = hostA.lastOk;
    hostA.hardFail = false;
    DMQ_ASSERT_TRUE(devA.Send(bw, DmqHeader(203, 9)) == 0);
    DMQ_ASSERT_TRUE(hostA.lastOk != nullptr && hostA.lastOk != sending);
    sending = hostA.lastOk;
    DMQ_ASSERT_TRUE(devA.Send(bw, DmqHeader(204, 10)) == 0);
    DMQ_ASSERT_TRUE(hostA.lastOk != sending);
    for (uint16_t seq = 9; seq <= 10; seq++)
        DMQ_ASSERT_TRUE(devB.Receive(br, hdr) == 0 && hdr.GetSeqNum() == seq);

    devA.Close();
    devB.Close();
    std::cout << "Stm32UsbCdc_BusyRetryAndRoundTrip() complete!" << std::endl;
}

// ---------------------------------------------------------------------------
// SPI inter-MCU adapter: single-transfer frame coalescing, full-duplex
// simultaneous exchange, IRQ-gated master RX poll, and literal 0xFF payload.
// ---------------------------------------------------------------------------
void Spi_FullDuplexMasterSlaveAndIdleSkipping()
{
#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
    static_assert(dmq::databus::detail::HasLinkNodeTransportApi<SpiTransport<>>::value,
                  "SpiTransport must satisfy HasLinkNodeTransportApi");
#endif

    struct MockSpiBus
    {
        std::mutex mtx;
        std::deque<uint8_t> slaveToMaster;
        SpiTransport<MAX_PAYLOAD>* slave = nullptr;
        int masterTransfers = 0;
    } bus;

    struct MasterLink : public ISpiLink
    {
        MockSpiBus& b;
        explicit MasterLink(MockSpiBus& busRef) : b(busRef) {}

        bool Transfer(const uint8_t* tx, uint8_t* rx, size_t len) override
        {
            std::vector<uint8_t> rxLocal(len, 0xFFu);
            {
                std::lock_guard<std::mutex> lock(b.mtx);
                ++b.masterTransfers;
                for (size_t i = 0u; i < len && !b.slaveToMaster.empty(); ++i) {
                    rxLocal[i] = b.slaveToMaster.front();
                    b.slaveToMaster.pop_front();
                }
            }
            if (rx != nullptr) {
                std::memcpy(rx, rxLocal.data(), len);
            }
            // Deliver master MOSI bytes to slave DMA ISR
            if (b.slave != nullptr) {
                b.slave->OnRxFromIsr(tx, len);
            }
            return true;
        }

        bool IsPeerReady() const override
        {
            std::lock_guard<std::mutex> lock(b.mtx);
            return !b.slaveToMaster.empty();
        }
    };

    struct SlaveLink : public ISpiLink
    {
        MockSpiBus& b;
        explicit SlaveLink(MockSpiBus& busRef) : b(busRef) {}

        bool Transfer(const uint8_t* tx, uint8_t*, size_t len) override
        {
            std::lock_guard<std::mutex> lock(b.mtx);
            b.slaveToMaster.insert(b.slaveToMaster.end(), tx, tx + len);
            return true;
        }
    };

    MasterLink masterLink(bus);
    SlaveLink  slaveLink(bus);

    SpiTransport<MAX_PAYLOAD> master, slave;
    bus.slave = &slave;

    SpiTransportConfig mCfg{};
    mCfg.idleByte = 0xFFu;
    mCfg.pollPeerWhenReady = true;
    mCfg.rxPollChunk = 32u;
    mCfg.captureRxDuringTx = true;

    SpiTransportConfig sCfg{};
    sCfg.captureRxDuringTx = false; // Slave receives via OnRxFromIsr()

    DMQ_ASSERT_TRUE(master.Create(masterLink, mCfg) == 0);
    DMQ_ASSERT_TRUE(slave.Create(slaveLink, sCfg) == 0);
    master.SetSendTransport(nullptr);
    slave.SetSendTransport(nullptr);
    master.SetRecvTimeout(100ms);
    slave.SetRecvTimeout(100ms);

    // 1. Master -> Slave: payload includes literal 0xFF bytes; must be 1 contiguous SPI Transfer
    const uint8_t pat[] = { 0xFF, 0xFF, 0x00, 0xAA, 0x55, 0xFF, 0x42, 0xFF };
    ByteWriter bwM;
    bwM.write(reinterpret_cast<const char*>(pat), sizeof(pat));
    DMQ_ASSERT_TRUE(master.Send(bwM, DmqHeader(301, 11)) == 0);
    DMQ_ASSERT_TRUE(bus.masterTransfers == 1);

    ByteReader brS;
    DmqHeader hS;
    DMQ_ASSERT_TRUE(slave.Receive(brS, hS) == 0);
    DMQ_ASSERT_TRUE(hS.GetId() == 301 && hS.GetSeqNum() == 11);
    DMQ_ASSERT_TRUE(brS.size() == sizeof(pat));
    DMQ_ASSERT_TRUE(std::memcmp(brS.data(), pat, sizeof(pat)) == 0);

    // 2. Slave queues reply (with literal 0xFF bytes) -> Master clocks it out via IsPeerReady() IRQ
    ByteWriter bwS;
    bwS.write(reinterpret_cast<const char*>(pat), sizeof(pat));
    DMQ_ASSERT_TRUE(slave.Send(bwS, DmqHeader(302, 12)) == 0);

    ByteReader brM;
    DmqHeader hM;
    DMQ_ASSERT_TRUE(master.Receive(brM, hM) == 0);
    DMQ_ASSERT_TRUE(hM.GetId() == 302 && hM.GetSeqNum() == 12);
    DMQ_ASSERT_TRUE(brM.size() == sizeof(pat));
    DMQ_ASSERT_TRUE(std::memcmp(brM.data(), pat, sizeof(pat)) == 0);

    // 2b. A payload with a run of filler bytes longer than a poll: the master's
    // polls inside the frame clock in nothing but 0xFF, and every one is kept
    {
        SpiTransportConfig mSmall = mCfg;
        mSmall.rxPollChunk = 8u;
        DMQ_ASSERT_TRUE(master.Create(masterLink, mSmall) == 0);
        master.SetSendTransport(nullptr);
        master.SetRecvTimeout(100ms);
        std::vector<uint8_t> ff(40, 0xFFu);
        ff[39] = 0x42;
        ByteWriter bwFF;
        bwFF.write(reinterpret_cast<const char*>(ff.data()), ff.size());
        DMQ_ASSERT_TRUE(slave.Send(bwFF, DmqHeader(303, 13)) == 0);
        ByteReader brFF;
        DmqHeader hFF;
        DMQ_ASSERT_TRUE(master.Receive(brFF, hFF) == 0);
        DMQ_ASSERT_TRUE(hFF.GetSeqNum() == 13 && brFF.size() == ff.size());
        DMQ_ASSERT_TRUE(std::memcmp(brFF.data(), ff.data(), ff.size()) == 0);
        DMQ_ASSERT_TRUE(master.GetRecvErrorCount() == 0);
        DMQ_ASSERT_TRUE(master.Create(masterLink, mCfg) == 0);
        master.SetSendTransport(nullptr);
        master.SetRecvTimeout(100ms);
    }

#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)
    // 3. End-to-end LinkNode + DataBus + ServiceLink RPC over SpiTransport
    {
        using SpiLinkNode = dmq::databus::LinkNode<SpiTransport<128>>;
        dmq::databus::DataBus::ResetForTesting();

        struct Bus2 {
            std::mutex mtx;
            std::deque<uint8_t> s2m;
            SpiTransport<128>* slavePtr = nullptr;
        } b2;

        struct MLink2 : public ISpiLink {
            Bus2& b;
            explicit MLink2(Bus2& r) : b(r) {}
            bool Transfer(const uint8_t* tx, uint8_t* rx, size_t len) override {
                std::vector<uint8_t> rxLocal(len, 0xFFu);
                {
                    std::lock_guard<std::mutex> lock(b.mtx);
                    for (size_t i = 0u; i < len && !b.s2m.empty(); ++i) {
                        rxLocal[i] = b.s2m.front();
                        b.s2m.pop_front();
                    }
                }
                if (rx) std::memcpy(rx, rxLocal.data(), len);
                if (b.slavePtr) b.slavePtr->OnRxFromIsr(tx, len);
                return true;
            }
            bool IsPeerReady() const override {
                std::lock_guard<std::mutex> lock(b.mtx);
                return !b.s2m.empty();
            }
        } ml2(b2);

        struct SLink2 : public ISpiLink {
            Bus2& b;
            explicit SLink2(Bus2& r) : b(r) {}
            bool Transfer(const uint8_t* tx, uint8_t*, size_t len) override {
                std::lock_guard<std::mutex> lock(b.mtx);
                b.s2m.insert(b.s2m.end(), tx, tx + len);
                return true;
            }
        } sl2(b2);

        SpiLinkNode nodeM("SpiMaster"), nodeS("SpiSlave");
        b2.slavePtr = &nodeS.GetTransport();
        DMQ_ASSERT_TRUE(nodeM.GetTransport().Create(ml2, mCfg) == 0);
        DMQ_ASSERT_TRUE(nodeS.GetTransport().Create(sl2, sCfg) == 0);
        nodeM.GetTransport().SetRecvTimeout(10ms);
        nodeS.GetTransport().SetRecvTimeout(10ms);

        dmq::serialization::Serializer<void(int)> serInt;
        nodeM.Services().AddService<int, int>(401u, serInt, serInt);
        nodeS.Services().AddService<int, int>(401u, serInt, serInt);
        nodeS.Services().Serve<int, int>(401u, dmq::MakeDelegate(
            +[](const int& x) -> dmq::databus::RequestResult<int> { return x * 3 + 1; }));

        DMQ_ASSERT_TRUE(nodeM.Start("SpiSlave", SpiLinkNode::RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(nodeS.Start("SpiMaster", SpiLinkNode::RecvMode::INTERNAL_THREAD));

        auto rep = nodeM.Services().Request<int, int>(401u, 14, 1500ms);
        DMQ_ASSERT_TRUE(static_cast<bool>(rep));
        DMQ_ASSERT_TRUE(*rep.value == 43);

        nodeM.Stop();
        nodeS.Stop();
        dmq::databus::DataBus::ResetForTesting();
    }
#endif

    master.Close();
    slave.Close();
    std::cout << "Spi_FullDuplexMasterSlaveAndIdleSkipping() complete!" << std::endl;
}

} // namespace

void FramedStreamTransportTests()
{
    TransportAck_Helpers();
    Codec_WireFormat();
    Codec_ResyncAndErrors();
    Codec_RescanFindsFrameInsideDropped();
    Codec_NestedFailAndTruncatedRescan();
    Codec_ResetDropsPartial();
    Transport_SendReceive_BothDirections();
    Transport_PayloadLimit();
    Transport_ErrorsReported();
    Transport_Ack_TransportMonitor();
    Transport_EndlessNoise_ReturnsNoData();
    Transport_EndlessMarkerStart_ReturnsNoData();
    Transport_MarkerSplitAcrossReceives();
    Transport_ErrorHandlerReentry();
    Transport_ConcurrentSenders();
    Transport_RemoteDelegate_EndToEnd();
    IsrStream_WakeTimeoutOverflow();
    IsrStream_UnderTransport();
    IsrStream_OverflowReportedByReceive();
    Rs485_DirectionFlushEchoAndFailSafe();
    Rs485_EchoMissingReported();
    Stm32UsbCdc_BusyRetryAndRoundTrip();
    Spi_FullDuplexMasterSlaveAndIdleSkipping();
    std::cout << "FramedStreamTransportTests() complete!" << std::endl;
}
