#ifndef CODE_SIZE_HAND_PROTOCOL_H
#define CODE_SIZE_HAND_PROTOCOL_H

// The wire format: frame header, byte-order-safe encoding, and the three
// commands with their encode and decode functions.
//
// Frame: type (1) | message id (1) | sequence number (2, big-endian) | payload

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

enum : uint8_t { FRAME_DATA = 1, FRAME_ACK = 2 };
enum : uint8_t { MSG_SET_SPEED = 1, MSG_SET_MODE = 2, MSG_CALIBRATE = 3 };
constexpr size_t FRAME_HEADER_SIZE = 4;
constexpr size_t MAX_FRAME_SIZE = 512;

class Writer
{
public:
    std::vector<uint8_t> bytes;

    void U8(uint8_t v) { bytes.push_back(v); }

    void U16(uint16_t v)
    {
        U8(static_cast<uint8_t>(v >> 8));
        U8(static_cast<uint8_t>(v));
    }

    void U32(uint32_t v)
    {
        U16(static_cast<uint16_t>(v >> 16));
        U16(static_cast<uint16_t>(v));
    }

    void I32(int32_t v) { U32(static_cast<uint32_t>(v)); }

    void F32(float v)
    {
        uint32_t u;
        std::memcpy(&u, &v, sizeof(u));
        U32(u);
    }

    void Str(const std::string& s)
    {
        U16(static_cast<uint16_t>(s.size()));
        bytes.insert(bytes.end(), s.begin(), s.end());
    }
};

class Reader
{
public:
    Reader(const uint8_t* data, size_t size) : m_pos(data), m_end(data + size) {}

    bool Ok() const { return m_ok; }

    uint8_t U8()
    {
        if (m_pos == m_end) {
            m_ok = false;
            return 0;
        }
        return *m_pos++;
    }

    uint16_t U16()
    {
        const uint16_t hi = U8();
        return static_cast<uint16_t>((hi << 8) | U8());
    }

    uint32_t U32()
    {
        const uint32_t hi = U16();
        return (hi << 16) | U16();
    }

    int32_t I32() { return static_cast<int32_t>(U32()); }

    float F32()
    {
        const uint32_t u = U32();
        float v;
        std::memcpy(&v, &u, sizeof(v));
        return v;
    }

    std::string Str()
    {
        const size_t size = U16();
        if (static_cast<size_t>(m_end - m_pos) < size) {
            m_ok = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(m_pos), size);
        m_pos += size;
        return s;
    }

private:
    const uint8_t* m_pos;
    const uint8_t* m_end;
    bool m_ok = true;
};

struct SetSpeedMsg
{
    int32_t rpm;
};

struct SetModeMsg
{
    std::string name;
    int32_t level;
};

struct CalibrateMsg
{
    float gain;
    float offset;
};

inline uint8_t IdOf(const SetSpeedMsg&) { return MSG_SET_SPEED; }
inline uint8_t IdOf(const SetModeMsg&) { return MSG_SET_MODE; }
inline uint8_t IdOf(const CalibrateMsg&) { return MSG_CALIBRATE; }

inline void Encode(Writer& w, const SetSpeedMsg& m) { w.I32(m.rpm); }

inline void Encode(Writer& w, const SetModeMsg& m)
{
    w.Str(m.name);
    w.I32(m.level);
}

inline void Encode(Writer& w, const CalibrateMsg& m)
{
    w.F32(m.gain);
    w.F32(m.offset);
}

inline bool Decode(Reader& r, SetSpeedMsg& m)
{
    m.rpm = r.I32();
    return r.Ok();
}

inline bool Decode(Reader& r, SetModeMsg& m)
{
    m.name = r.Str();
    m.level = r.I32();
    return r.Ok();
}

inline bool Decode(Reader& r, CalibrateMsg& m)
{
    m.gain = r.F32();
    m.offset = r.F32();
    return r.Ok();
}

#endif
