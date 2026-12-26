/// @file SerializeTests.cpp
/// @brief Unit tests for msg_serialize.h
///
/// Covers: primitives, strings, char arrays, user-defined objects, nested
/// objects, protocol versioning, all supported container types (by value and
/// by pointer), endianness, error detection, and the char* maxLen bounds check
/// introduced in the code review.
///
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.

#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include "delegate-mq/port/serialize/serialize/msg_serialize.h"
#include "delegate-mq/port/serialize/serialize/DmqSerializer.h"

#include <cstring>
#include <cstdint>
#include <array>
#include <vector>
#include <list>
#include <map>
#include <set>
#include <string>

// ---------------------------------------------------------------------------
// Test message types
// ---------------------------------------------------------------------------

struct SimpleMsg : public serialize::I
{
    int32_t id    = 0;
    float   value = 0.0f;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, id);
        return ms.write(os, value);
    }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, id);
        return ms.read(is, value);
    }
};

struct NestedMsg : public serialize::I
{
    SimpleMsg inner;
    int32_t   extra = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, inner);
        return ms.write(os, extra);
    }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, inner);
        return ms.read(is, extra);
    }
};

/// Chain of N nested USER_DEFINED levels (DeepMsg<N> contains DeepMsg<N-1>, down
/// to the DeepMsg<0> leaf). Used to exceed MAX_PARSE_STACK_DEPTH on read.
template <int N>
struct DeepMsg : public serialize::I
{
    DeepMsg<N - 1> inner;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override { return ms.write(os, inner); }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override { return ms.read(is, inner); }
};

template <>
struct DeepMsg<0> : public serialize::I
{
    int32_t val = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override { return ms.write(os, val); }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override { return ms.read(is, val); }
};

/// Version 1: one field.
struct MsgV1 : public serialize::I
{
    int32_t field1 = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        return ms.write(os, field1);
    }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        return ms.read(is, field1);
    }
};

/// Version 2: two fields (backward-compatible superset of V1).
struct MsgV2 : public serialize::I
{
    int32_t field1 = 0;
    int32_t field2 = 0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, field1);
        return ms.write(os, field2);
    }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, field1);
        return ms.read(is, field2);
    }
};

struct AllPrimitivesMsg : public serialize::I
{
    bool     b   = false;
    int8_t   i8  = 0;
    uint8_t  u8  = 0;
    int16_t  i16 = 0;
    uint16_t u16 = 0;
    int32_t  i32 = 0;
    uint32_t u32 = 0;
    int64_t  i64 = 0;
    uint64_t u64 = 0;
    float    f   = 0.0f;
    double   d   = 0.0;

    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, b);
        ms.write(os, i8);
        ms.write(os, u8);
        ms.write(os, i16);
        ms.write(os, u16);
        ms.write(os, i32);
        ms.write(os, u32);
        ms.write(os, i64);
        ms.write(os, u64);
        ms.write(os, f);
        return ms.write(os, d);
    }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, b);
        ms.read(is, i8);
        ms.read(is, u8);
        ms.read(is, i16);
        ms.read(is, u16);
        ms.read(is, i32);
        ms.read(is, u32);
        ms.read(is, i64);
        ms.read(is, u64);
        ms.read(is, f);
        return ms.read(is, d);
    }
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// Serialize src, deserialize into dst; returns true if both streams stayed good.
template<typename T>
static bool RoundTrip(T& src, T& dst)
{
    dmq::ByteWriter oss;
    serialize ser;
    ser.write(oss, src);
    if (!oss.good())
        return false;
    dmq::ByteReader iss(oss);
    ser.read(iss, dst);
    // eof is acceptable after consuming all bytes
    return !iss.fail();
}

/// Serialize a single primitive value and deserialize it back.
template<typename T>
static bool RoundTripPrimitive(T val, T& out)
{
    dmq::ByteWriter oss;
    serialize ser;
    ser.write(oss, val);
    if (!oss.good())
        return false;
    dmq::ByteReader iss(oss);
    ser.read(iss, out);
    return !iss.fail();
}

// ---------------------------------------------------------------------------
// Primitive tests
// ---------------------------------------------------------------------------

static void PrimitiveTests()
{
    // bool
    {
        bool out = false;
        DMQ_ASSERT_TRUE(RoundTripPrimitive(true, out));
        DMQ_ASSERT_TRUE(out == true);
        DMQ_ASSERT_TRUE(RoundTripPrimitive(false, out));
        DMQ_ASSERT_TRUE(out == false);
    }

    // int8_t / uint8_t (single byte — no endian swap path exercised)
    {
        int8_t out = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((int8_t)-128, out));
        DMQ_ASSERT_TRUE(out == -128);

        uint8_t uout = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((uint8_t)255, uout));
        DMQ_ASSERT_TRUE(uout == 255);
    }

    // int16_t / uint16_t
    {
        int16_t out = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((int16_t)-32768, out));
        DMQ_ASSERT_TRUE(out == -32768);

        uint16_t uout = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((uint16_t)65535, uout));
        DMQ_ASSERT_TRUE(uout == 65535);
    }

    // int32_t / uint32_t
    {
        int32_t out = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((int32_t)-1, out));
        DMQ_ASSERT_TRUE(out == -1);
        DMQ_ASSERT_TRUE(RoundTripPrimitive((int32_t)0x12345678, out));
        DMQ_ASSERT_TRUE(out == 0x12345678);

        uint32_t uout = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((uint32_t)0xDEADBEEFu, uout));
        DMQ_ASSERT_TRUE(uout == 0xDEADBEEFu);
    }

    // int64_t / uint64_t
    {
        int64_t out = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((int64_t)0x0102030405060708LL, out));
        DMQ_ASSERT_TRUE(out == 0x0102030405060708LL);

        uint64_t uout = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((uint64_t)0xFFFFFFFFFFFFFFFFULL, uout));
        DMQ_ASSERT_TRUE(uout == 0xFFFFFFFFFFFFFFFFULL);
    }

    // float
    {
        float out = 0.0f;
        DMQ_ASSERT_TRUE(RoundTripPrimitive(3.14159f, out));
        DMQ_ASSERT_TRUE(out == 3.14159f);
        DMQ_ASSERT_TRUE(RoundTripPrimitive(-0.0f, out));
        DMQ_ASSERT_TRUE(out == -0.0f);
    }

    // double
    {
        double out = 0.0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive(2.718281828459045, out));
        DMQ_ASSERT_TRUE(out == 2.718281828459045);
    }

    // Zero values
    {
        int32_t out = 99;
        DMQ_ASSERT_TRUE(RoundTripPrimitive((int32_t)0, out));
        DMQ_ASSERT_TRUE(out == 0);
    }
}

// ---------------------------------------------------------------------------
// std::string tests
// ---------------------------------------------------------------------------

static void StringTests()
{
    serialize ser;

    // Normal round-trip
    {
        std::string src = "Hello, World!";
        std::string dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }

    // Empty string
    {
        std::string src;
        std::string dst = "non-empty";
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        // empty string returns false from check_slength (size==0), dst unchanged
        DMQ_ASSERT_TRUE(dst.empty() || dst == "non-empty"); // implementation skips read
    }

    // String at max allowed length (1024 chars)
    {
        std::string src(1024, 'A');
        std::string dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }

    // String longer than MAX_STRING_SIZE (1025 chars) — write sets failbit
    {
        std::string src(1025, 'B');
        dmq::ByteWriter oss;
        ser.clearLastError();
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(!oss.good());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STRING_TOO_LONG);
    }

    // std::wstring round-trip
    {
        std::wstring src = L"Wide string test";
        std::wstring dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }
}

// ---------------------------------------------------------------------------
// char* (bounded) tests
// ---------------------------------------------------------------------------

static void CharArrayTests()
{
    serialize ser;

    // Normal round-trip within buffer
    {
        const char* src = "hello";
        char dst[32] = {};
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(std::strcmp(dst, src) == 0);
    }

    // Buffer exactly fits (including null terminator)
    {
        const char* src = "abc";           // 4 bytes with null
        char dst[4] = {};
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(std::strcmp(dst, src) == 0);
    }

    // Destination buffer too small — read must set failbit
    {
        const char* src = "toolongstring";  // 14 bytes with null
        char dst[4] = {};
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.clearLastError();
        ser.read(iss, dst, sizeof(dst));  // maxLen = 4, string needs 14
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STRING_TOO_LONG);
    }

    // Sent as std::string (no null terminator on the wire): read must terminate
    {
        std::string src = "hello";
        char dst[16];
        std::memset(dst, 'X', sizeof(dst));
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(std::strcmp(dst, "hello") == 0);
    }

    // std::string exactly filling the buffer leaves no room for the terminator:
    // read fails, and the buffer is still terminated
    {
        std::string src = "abcd";
        char dst[4];
        std::memset(dst, 'X', sizeof(dst));
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.clearLastError();
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STRING_TOO_LONG);
        DMQ_ASSERT_TRUE(dst[sizeof(dst) - 1] == '\0');
    }

    // const char* of 65535+ chars: the length used to wrap to 16 bits and send
    // an empty string; now write fails before writing anything
    {
        std::string longStr(70000, 'L');
        dmq::ByteWriter oss;
        ser.clearLastError();
        ser.write(oss, longStr.c_str());
        DMQ_ASSERT_TRUE(oss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STRING_TOO_LONG);
        DMQ_ASSERT_TRUE(oss.size() == 0);
    }

    // const char* at the limit: written. One over: write fails
    {
        std::string at(dmq::SERIALIZE_MAX_STRING_SIZE, 'A');
        dmq::ByteWriter ok;
        ser.write(ok, at.c_str());
        DMQ_ASSERT_TRUE(ok.good());
    }
    {
        std::string over(dmq::SERIALIZE_MAX_STRING_SIZE + 1, 'O');
        dmq::ByteWriter oss;
        ser.clearLastError();
        ser.write(oss, over.c_str());
        DMQ_ASSERT_TRUE(oss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STRING_TOO_LONG);
    }

    // Sent as const char*, read into std::string: no terminator was sent, so
    // none is read back
    {
        std::string dst;
        dmq::ByteWriter oss;
        ser.write(oss, "hello");
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == "hello" && dst.size() == 5);
    }

    // A std::string whose data ends in a zero byte keeps every byte
    {
        const std::string src("abc\0", 4);
        std::string dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src && dst.size() == 4);
    }

    // An older sender's const char* (terminator on the wire) read into a char
    // buffer: still read correctly
    {
        const char legacy[] = "hi";
        dmq::ByteWriter oss;
        ser.write(oss, std::string(legacy, sizeof(legacy)));   // "hi\0", 3 bytes
        char dst[3];
        dmq::ByteReader iss(oss);
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(std::strcmp(dst, "hi") == 0);
    }

    // Truncated stream: payload shorter than its length field. Read must report
    // the stream error (not STRING_TOO_LONG) and leave dst an empty C string,
    // not read the bytes is.read() never filled.
    {
        std::string src = "abcd";
        char dst[4];
        std::memset(dst, 'X', sizeof(dst));
        dmq::ByteWriter oss;
        ser.write(oss, src);
        std::string wire(oss.data(), oss.size());
        wire.resize(wire.size() - 2);   // drop the last 2 payload bytes
        dmq::ByteReader iss(wire.data(), wire.size());
        ser.clearLastError();
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
        DMQ_ASSERT_TRUE(dst[0] == '\0');
    }

    // Too long for the buffer: dst is still left an empty C string
    {
        const char* src = "toolong";
        char dst[4];
        std::memset(dst, 'X', sizeof(dst));
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(dst[0] == '\0');
    }

    // Empty std::string: read gives an empty C string
    {
        std::string src;
        char dst[8];
        std::memset(dst, 'X', sizeof(dst));
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst, sizeof(dst));
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst[0] == '\0');
    }
}

// ---------------------------------------------------------------------------
// const containers
// ---------------------------------------------------------------------------

/// Writing a const container. The container write() overloads took non-const
/// references, so a const container (e.g. a remote delegate argument, which
/// DmqSerializer passes as const Args&) fell to the generic template and failed
/// to compile.
template <typename C>
static bool RoundTripConst(const C& src, C& dst)
{
    serialize ser;
    dmq::ByteWriter oss;
    ser.write(oss, src);
    if (!oss.good())
        return false;
    dmq::ByteReader iss(oss);
    ser.read(iss, dst);
    return !iss.fail();
}

static void ConstContainerTests()
{
    {
        const std::vector<int32_t> src{ 1, 2, 3 };
        std::vector<int32_t> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::vector<bool> src{ true, false, true };
        std::vector<bool> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::list<std::string> src{ "a", "b" };
        std::list<std::string> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::set<int32_t> src{ 5, 6 };
        std::set<int32_t> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::map<std::string, int32_t> src{ { "x", 1 } };
        std::map<std::string, int32_t> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    // Pointer containers
    {
        SimpleMsg a;
        a.id = 11;
        const std::vector<SimpleMsg*> src{ &a, nullptr };
        std::vector<SimpleMsg*> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst));
        DMQ_ASSERT_TRUE(dst.size() == 2 && dst[0] && dst[0]->id == 11 && dst[1] == nullptr);
        delete dst[0];
    }
    {
        SimpleMsg a;
        a.id = 12;
        const std::list<SimpleMsg*> src{ &a };
        std::list<SimpleMsg*> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst));
        DMQ_ASSERT_TRUE(dst.size() == 1 && dst.front()->id == 12);
        delete dst.front();
    }
    {
        SimpleMsg a;
        a.id = 13;
        const std::set<SimpleMsg*> src{ &a };
        std::set<SimpleMsg*> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst));
        DMQ_ASSERT_TRUE(dst.size() == 1 && (*dst.begin())->id == 13);
        delete *dst.begin();
    }
    {
        SimpleMsg a;
        a.id = 14;
        const std::map<int32_t, SimpleMsg*> src{ { 1, &a } };
        std::map<int32_t, SimpleMsg*> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst));
        DMQ_ASSERT_TRUE(dst.size() == 1 && dst[1]->id == 14);
        delete dst[1];
    }
    // A container as a remote delegate argument, through DmqSerializer
    {
        dmq::serialization::serializer::Serializer<void(std::vector<int32_t>, std::map<std::string, int32_t>)> s;
        dmq::ByteWriter os;
        const std::vector<int32_t> v{ 7, 8 };
        const std::map<std::string, int32_t> m{ { "k", 9 } };
        s.Write(os, v, m);
        DMQ_ASSERT_TRUE(os.good());
        dmq::ByteReader is(os);
        std::vector<int32_t> v2;
        std::map<std::string, int32_t> m2;
        s.Read(is, v2, m2);
        DMQ_ASSERT_TRUE(!is.fail() && v2 == v && m2 == m);
    }
}

// ---------------------------------------------------------------------------
// Nested containers
// ---------------------------------------------------------------------------

/// Containers as container elements or map values. Elements used to go through
/// write/read(x, false), the generic template, which doesn't handle containers.
static void NestedContainerTests()
{
    {
        const std::vector<std::vector<int32_t>> src{ { 1, 2 }, {}, { 3 } };
        std::vector<std::vector<int32_t>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::vector<std::vector<std::vector<int32_t>>> src{ { { 1 }, { 2, 3 } }, { { 4 } } };
        std::vector<std::vector<std::vector<int32_t>>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::list<std::vector<std::string>> src{ { "a", "b" }, { "c" } };
        std::list<std::vector<std::string>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::set<std::vector<int32_t>> src{ { 1, 2 }, { 3 } };
        std::set<std::vector<int32_t>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::map<std::string, std::vector<int32_t>> src{ { "x", { 1, 2 } }, { "y", {} } };
        std::map<std::string, std::vector<int32_t>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::vector<std::map<int32_t, std::string>> src{ { { 1, "one" } }, { { 2, "two" }, { 3, "three" } } };
        std::vector<std::map<int32_t, std::string>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::vector<std::vector<bool>> src{ { true, false }, { true } };
        std::vector<std::vector<bool>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::map<int32_t, std::list<int32_t>> src{ { 1, { 5, 6 } } };
        std::map<int32_t, std::list<int32_t>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    // Inner container over the limit fails the whole write
    {
        const std::vector<std::vector<int32_t>> src{ std::vector<int32_t>(dmq::SERIALIZE_MAX_CONTAINER_SIZE + 1, 0) };
        std::vector<std::vector<int32_t>> dst;
        DMQ_ASSERT_TRUE(!RoundTripConst(src, dst));
    }
    // Truncated nested payload: read fails
    {
        serialize ser;
        const std::vector<std::vector<int32_t>> src{ { 1, 2, 3 } };
        dmq::ByteWriter oss;
        ser.write(oss, src);
        std::string wire(oss.data(), oss.size());
        wire.resize(wire.size() - 3);
        dmq::ByteReader iss(wire.data(), wire.size());
        std::vector<std::vector<int32_t>> dst;
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
    }
}

// ---------------------------------------------------------------------------
// std::array, and vector reserve
// ---------------------------------------------------------------------------

static void ArrayTests()
{
    {
        const std::array<int32_t, 3> src{ { 1, 2, 3 } };
        std::array<int32_t, 3> dst{};
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        std::array<std::string, 2> src{ { "a", "bc" } };    // non-const write
        std::array<std::string, 2> dst{};
        serialize ser;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail() && dst == src);
    }
    {
        std::array<SimpleMsg, 2> src;
        src[0].id = 1;
        src[1].id = 2;
        const auto& csrc = src;
        std::array<SimpleMsg, 2> dst;
        serialize ser;
        dmq::ByteWriter oss;
        ser.write(oss, csrc);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail() && dst[0].id == 1 && dst[1].id == 2);
    }
    // Same wire format as a vector: vector -> array and array -> vector
    {
        serialize ser;
        const std::vector<int32_t> v{ 4, 5 };
        dmq::ByteWriter oss;
        ser.write(oss, v);
        dmq::ByteReader iss(oss);
        std::array<int32_t, 2> a{};
        ser.read(iss, a);
        DMQ_ASSERT_TRUE(!iss.fail() && a[0] == 4 && a[1] == 5);

        dmq::ByteWriter oss2;
        ser.write(oss2, a);
        dmq::ByteReader iss2(oss2);
        std::vector<int32_t> v2;
        ser.read(iss2, v2);
        DMQ_ASSERT_TRUE(!iss2.fail() && v2 == v);
    }
    // Received count differs from N: read fails, array unchanged
    {
        serialize ser;
        const std::vector<int32_t> v{ 1, 2, 3 };
        dmq::ByteWriter oss;
        ser.write(oss, v);
        dmq::ByteReader iss(oss);
        std::array<int32_t, 2> a{ { 9, 9 } };
        ser.clearLastError();
        ser.read(iss, a);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(a[0] == 9 && a[1] == 9);
    }
    // Nested: arrays in containers, containers in arrays
    {
        const std::vector<std::array<int32_t, 2>> src{ { { 1, 2 } }, { { 3, 4 } } };
        std::vector<std::array<int32_t, 2>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::array<std::vector<int32_t>, 2> src{ { { 1 }, { 2, 3 } } };
        std::array<std::vector<int32_t>, 2> dst{};
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    {
        const std::map<int32_t, std::array<int32_t, 2>> src{ { 1, { { 7, 8 } } } };
        std::map<int32_t, std::array<int32_t, 2>> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
    }
    // vector read reserves the received count: one allocation, no regrowth
    {
        const std::vector<int32_t> src(50, 1);
        std::vector<int32_t> dst;
        DMQ_ASSERT_TRUE(RoundTripConst(src, dst) && dst == src);
        DMQ_ASSERT_TRUE(dst.capacity() == src.size());
    }
}

// ---------------------------------------------------------------------------
// Containers of strings
// ---------------------------------------------------------------------------

/// Container elements and map keys that are strings. The element loops used to
/// call write/read(x, false), which for a string picked the generic template:
/// writing didn't compile and reading cast the string to serialize::I*.
static void ContainerStringTests()
{
    serialize ser;

    {
        std::vector<std::string> src{ "alpha", "", "gamma" };
        std::vector<std::string> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }
    {
        std::list<std::string> src{ "one", "two" };
        std::list<std::string> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }
    {
        std::set<std::string> src{ "x", "y", "z" };
        std::set<std::string> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }
    {
        std::map<std::string, int32_t> src{ { "a", 1 }, { "bb", 2 } };
        std::map<std::string, int32_t> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }
    {
        std::map<int32_t, std::string> src{ { 1, "one" }, { 2, "two" } };
        std::map<int32_t, std::string> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }
    {
        std::vector<std::wstring> src{ L"wide", L"strings" };
        std::vector<std::wstring> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }
    // String keys with pointer values
    {
        SimpleMsg* m = new SimpleMsg();
        m->id = 7;
        std::map<std::string, SimpleMsg*> src{ { "k", m }, { "null", nullptr } };
        std::map<std::string, SimpleMsg*> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst.size() == 2);
        DMQ_ASSERT_TRUE(dst["k"] != nullptr && dst["k"]->id == 7);
        DMQ_ASSERT_TRUE(dst["null"] == nullptr);
        delete m;
        delete dst["k"];
    }
    // dmq:: allocator-aware types: fixed-block under DMQ_ALLOCATOR, std otherwise.
    // Without DMQ_ALLOCATOR, xlist used to be a class derived from std::list,
    // which the list overloads didn't accept.
    {
        dmq::xlist<dmq::xstring> src{ "p", "q" };
        dmq::xlist<dmq::xstring> dst;
        dmq::xmap<int32_t, dmq::xstring> msrc{ { 1, "m" } };
        dmq::xmap<int32_t, dmq::xstring> mdst;
        dmq::ByteWriter ws;
        ser.write(ws, src);
        ser.write(ws, msrc);
        dmq::ByteReader ss(ws);
        ser.read(ss, dst);
        ser.read(ss, mdst);
        DMQ_ASSERT_TRUE(!ss.fail());
        DMQ_ASSERT_TRUE(dst == src);
        DMQ_ASSERT_TRUE(mdst == msrc);
    }
}

// ---------------------------------------------------------------------------
// User-defined object tests
// ---------------------------------------------------------------------------

static void UserDefinedObjectTests()
{
    // Simple round-trip
    {
        SimpleMsg src;
        src.id    = 42;
        src.value = 1.23f;
        SimpleMsg dst;
        DMQ_ASSERT_TRUE(RoundTrip(src, dst));
        DMQ_ASSERT_TRUE(dst.id    == src.id);
        DMQ_ASSERT_TRUE(dst.value == src.value);
    }

    // Default-constructed values survive round-trip
    {
        SimpleMsg src;
        SimpleMsg dst;
        dst.id    = 99;
        dst.value = 9.9f;
        DMQ_ASSERT_TRUE(RoundTrip(src, dst));
        DMQ_ASSERT_TRUE(dst.id    == 0);
        DMQ_ASSERT_TRUE(dst.value == 0.0f);
    }

    // Nested user-defined objects
    {
        NestedMsg src;
        src.inner.id    = 7;
        src.inner.value = 3.14f;
        src.extra       = -100;
        NestedMsg dst;
        DMQ_ASSERT_TRUE(RoundTrip(src, dst));
        DMQ_ASSERT_TRUE(dst.inner.id    == src.inner.id);
        DMQ_ASSERT_TRUE(dst.inner.value == src.inner.value);
        DMQ_ASSERT_TRUE(dst.extra       == src.extra);
    }

    // All primitive types survive round-trip
    {
        AllPrimitivesMsg src;
        src.b   = true;
        src.i8  = -1;
        src.u8  = 255;
        src.i16 = -32768;
        src.u16 = 65535;
        src.i32 = 0x12345678;
        src.u32 = 0xDEADBEEFu;
        src.i64 = 0x0102030405060708LL;
        src.u64 = 0xFFFFFFFFFFFFFFFFULL;
        src.f   = 3.14159f;
        src.d   = 2.71828182845;
        AllPrimitivesMsg dst;
        DMQ_ASSERT_TRUE(RoundTrip(src, dst));
        DMQ_ASSERT_TRUE(dst.b   == src.b);
        DMQ_ASSERT_TRUE(dst.i8  == src.i8);
        DMQ_ASSERT_TRUE(dst.u8  == src.u8);
        DMQ_ASSERT_TRUE(dst.i16 == src.i16);
        DMQ_ASSERT_TRUE(dst.u16 == src.u16);
        DMQ_ASSERT_TRUE(dst.i32 == src.i32);
        DMQ_ASSERT_TRUE(dst.u32 == src.u32);
        DMQ_ASSERT_TRUE(dst.i64 == src.i64);
        DMQ_ASSERT_TRUE(dst.u64 == src.u64);
        DMQ_ASSERT_TRUE(dst.f   == src.f);
        DMQ_ASSERT_TRUE(dst.d   == src.d);
    }
}

// ---------------------------------------------------------------------------
// Protocol versioning tests
// ---------------------------------------------------------------------------

static void VersioningTests()
{
    serialize ser;

    // Sender writes V2 (larger), receiver reads V1 (smaller).
    // Extra field2 bytes must be silently discarded; field1 must be correct.
    {
        MsgV2 v2src;
        v2src.field1 = 111;
        v2src.field2 = 222;

        dmq::ByteWriter oss;
        ser.write(oss, v2src);
        DMQ_ASSERT_TRUE(oss.good());

        MsgV1 v1dst;
        dmq::ByteReader iss(oss);
        ser.read(iss, v1dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(v1dst.field1 == 111);
    }

    // Sender writes V1 (smaller), receiver reads V2 (larger).
    // field2 is never populated — should remain default (0); stream stays valid.
    {
        MsgV1 v1src;
        v1src.field1 = 333;

        dmq::ByteWriter oss;
        ser.write(oss, v1src);
        DMQ_ASSERT_TRUE(oss.good());

        MsgV2 v2dst;
        v2dst.field2 = 999;  // pre-set to detect if it is wrongly overwritten
        dmq::ByteReader iss(oss);
        ser.read(iss, v2dst);
        DMQ_ASSERT_TRUE(v2dst.field1 == 333);
        DMQ_ASSERT_TRUE(v2dst.field2 == 999);  // must be unchanged (not read)
    }
}

// ---------------------------------------------------------------------------
// Container tests — by value
// ---------------------------------------------------------------------------

static void ContainerValueTests()
{
    serialize ser;

    // vector<int>
    {
        std::vector<int> src = {1, 2, 3, 100, -50};
        std::vector<int> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }

    // vector<int> — empty
    {
        std::vector<int> src;
        std::vector<int> dst = {9, 8, 7};
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(dst.empty());
    }

    // vector<bool> — special case (packed storage)
    {
        std::vector<bool> src = {true, false, true, true, false};
        std::vector<bool> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }

    // list<int>
    {
        std::list<int> src = {10, 20, 30};
        std::list<int> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }

    // set<int>
    {
        std::set<int> src = {5, 3, 1, 4, 2};
        std::set<int> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }

    // map<int, int>
    {
        std::map<int, int> src = {{1, 10}, {2, 20}, {3, 30}};
        std::map<int, int> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst == src);
    }

    // vector<SimpleMsg> — vector of user-defined objects
    {
        std::vector<SimpleMsg> src(3);
        src[0].id = 1; src[0].value = 1.1f;
        src[1].id = 2; src[1].value = 2.2f;
        src[2].id = 3; src[2].value = 3.3f;
        std::vector<SimpleMsg> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst.size() == 3);
        DMQ_ASSERT_TRUE(dst[0].id == 1 && dst[0].value == 1.1f);
        DMQ_ASSERT_TRUE(dst[1].id == 2 && dst[1].value == 2.2f);
        DMQ_ASSERT_TRUE(dst[2].id == 3 && dst[2].value == 3.3f);
    }

    // map<int, SimpleMsg>
    {
        std::map<int, SimpleMsg> src;
        src[1].id = 10; src[1].value = 0.1f;
        src[2].id = 20; src[2].value = 0.2f;
        std::map<int, SimpleMsg> dst;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst.size() == 2);
        DMQ_ASSERT_TRUE(dst[1].id == 10 && dst[1].value == 0.1f);
        DMQ_ASSERT_TRUE(dst[2].id == 20 && dst[2].value == 0.2f);
    }
}

// ---------------------------------------------------------------------------
// Container tests — by pointer (heap-allocated on deserialize)
// ---------------------------------------------------------------------------

static void ContainerPointerTests()
{
    serialize ser;

    // vector<SimpleMsg*>
    {
        SimpleMsg a, b;
        a.id = 1; a.value = 1.0f;
        b.id = 2; b.value = 2.0f;
        std::vector<SimpleMsg*> src = {&a, &b};

        dmq::ByteWriter oss;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());

        std::vector<SimpleMsg*> dst;
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(dst.size() == 2);
        DMQ_ASSERT_TRUE(dst[0] != nullptr && dst[0]->id == 1 && dst[0]->value == 1.0f);
        DMQ_ASSERT_TRUE(dst[1] != nullptr && dst[1]->id == 2 && dst[1]->value == 2.0f);
        for (auto* p : dst) delete p;
    }

    // vector<SimpleMsg*> with a nullptr element
    {
        SimpleMsg a;
        a.id = 5; a.value = 5.0f;
        std::vector<SimpleMsg*> src = {&a, nullptr};

        dmq::ByteWriter oss;
        ser.write(oss, src);

        std::vector<SimpleMsg*> dst;
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(dst.size() == 2);
        DMQ_ASSERT_TRUE(dst[0] != nullptr && dst[0]->id == 5);
        DMQ_ASSERT_TRUE(dst[1] == nullptr);
        delete dst[0];
    }

    // list<SimpleMsg*>
    {
        SimpleMsg a;
        a.id = 7; a.value = 7.7f;
        std::list<SimpleMsg*> src = {&a};

        dmq::ByteWriter oss;
        ser.write(oss, src);

        std::list<SimpleMsg*> dst;
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(dst.size() == 1);
        DMQ_ASSERT_TRUE(dst.front() != nullptr && dst.front()->id == 7);
        delete dst.front();
    }

    // map<int, SimpleMsg*>
    {
        SimpleMsg a;
        a.id = 11; a.value = 11.0f;
        std::map<int, SimpleMsg*> src;
        src[1] = &a;
        src[2] = nullptr;

        dmq::ByteWriter oss;
        ser.write(oss, src);

        std::map<int, SimpleMsg*> dst;
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(dst.size() == 2);
        DMQ_ASSERT_TRUE(dst[1] != nullptr && dst[1]->id == 11);
        DMQ_ASSERT_TRUE(dst[2] == nullptr);
        delete dst[1];
    }

    // set<SimpleMsg*>
    {
        SimpleMsg a;
        a.id = 99; a.value = 9.9f;
        std::set<SimpleMsg*> src = {&a};

        dmq::ByteWriter oss;
        ser.write(oss, src);

        std::set<SimpleMsg*> dst;
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(dst.size() == 1);
        DMQ_ASSERT_TRUE((*dst.begin()) != nullptr && (*dst.begin())->id == 99);
        delete *dst.begin();
    }
}

// ---------------------------------------------------------------------------
// Endianness tests
// ---------------------------------------------------------------------------

static void EndiannessTests()
{
    serialize ser;

    // writeEndian / readEndian round-trip
    {
        dmq::ByteWriter oss;
        ser.writeEndian(oss);
        DMQ_ASSERT_TRUE(oss.good());

        bool le = !serialize::LE();  // start with opposite value
        dmq::ByteReader iss(oss);
        ser.readEndian(iss, le);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(le == serialize::LE());
    }

    // Multi-byte integer: value must survive the endian encode/decode cycle
    // regardless of host byte order.
    {
        const int32_t val = 0x01020304;
        int32_t out = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive(val, out));
        DMQ_ASSERT_TRUE(out == val);
    }

    // uint64_t with all distinct bytes — a byte-order error would corrupt it
    {
        const uint64_t val = 0x0102030405060708ULL;
        uint64_t out = 0;
        DMQ_ASSERT_TRUE(RoundTripPrimitive(val, out));
        DMQ_ASSERT_TRUE(out == val);
    }

    // Verify LE() is consistent across calls
    {
        DMQ_ASSERT_TRUE(serialize::LE() == serialize::LE());
    }
}

// ---------------------------------------------------------------------------
// Error detection tests
// ---------------------------------------------------------------------------

static void ErrorTests()
{
    serialize ser;

    // Type mismatch: write std::string (STRING tag), try to read int32_t (LITERAL tag)
    // — the tag byte differs so read_type must set failbit and report TYPE_MISMATCH.
    {
        std::string src = "hello";
        dmq::ByteWriter oss;
        ser.write(oss, src);

        int32_t dst = 0;
        dmq::ByteReader iss(oss);
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::TYPE_MISMATCH);
    }

    // A frame cut short inside an object's size field: a stream error, not an
    // object read with size 0
    {
        SimpleMsg src;
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss.data(), 2);   // the type tag and one byte of the size
        SimpleMsg dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
    }

    // Reading from empty stream — should fail gracefully
    {
        dmq::ByteReader iss;
        int32_t dst = 0;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
    }

    // Container exceeds MAX_CONTAINER_SIZE (200): write should fail
    {
        std::vector<int> big(201, 0);
        dmq::ByteWriter oss;
        ser.clearLastError();
        ser.write(oss, big);
        DMQ_ASSERT_TRUE(!oss.good());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::CONTAINER_TOO_MANY);
    }

    // USER_DEFINED nesting exceeds MAX_PARSE_STACK_DEPTH (5) on read: must fail
    // that one parse gracefully (failbit + NESTING_TOO_DEEP), not hard-fault the
    // process. Write has no depth limit (only read() tracks stop-parse positions),
    // so DeepMsg<8> (9 levels: 8 down to the DeepMsg<0> leaf) writes fine and only
    // fails coming back on read.
    {
        DeepMsg<8> src;
        dmq::ByteWriter oss;
        ser.clearLastError();
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());

        DeepMsg<8> dst;
        dmq::ByteReader iss(oss);
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::NESTING_TOO_DEEP);
    }

    // Error handler callback is invoked on error
    {
        static bool handlerCalled = false;
        static serialize::ParsingError lastErr = serialize::ParsingError::NONE;

        serialize localSer;
        localSer.setErrorHandler([](serialize::ParsingError err, int, const char*) {
            handlerCalled = true;
            lastErr = err;
        });

        dmq::ByteWriter oss;
        std::string tooBig(1025, 'X');
        localSer.write(oss, tooBig);

        DMQ_ASSERT_TRUE(handlerCalled);
        DMQ_ASSERT_TRUE(lastErr == serialize::ParsingError::STRING_TOO_LONG);
    }

    // clearLastError resets state
    {
        serialize::ParsingError err = ser.getLastError();
        ser.clearLastError();
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::NONE);
    }
}

// ---------------------------------------------------------------------------
// Multiple objects in one stream
// ---------------------------------------------------------------------------

static void MultiObjectStreamTests()
{
    serialize ser;

    // Write two independent objects into one stream; read them back in order.
    {
        SimpleMsg a, b;
        a.id = 1; a.value = 1.1f;
        b.id = 2; b.value = 2.2f;

        dmq::ByteWriter oss;
        ser.write(oss, a);
        ser.write(oss, b);
        DMQ_ASSERT_TRUE(oss.good());

        dmq::ByteReader iss(oss);
        SimpleMsg ra, rb;
        ser.read(iss, ra);
        ser.read(iss, rb);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(ra.id == 1 && ra.value == 1.1f);
        DMQ_ASSERT_TRUE(rb.id == 2 && rb.value == 2.2f);
    }

    // Mix of primitives and user objects in one stream.
    {
        dmq::ByteWriter oss;
        int32_t n = 42;
        SimpleMsg msg;
        msg.id = 7; msg.value = 3.0f;
        std::string s = "test";

        ser.write(oss, n);
        ser.write(oss, msg);
        ser.write(oss, s);
        DMQ_ASSERT_TRUE(oss.good());

        dmq::ByteReader iss(oss);
        int32_t rn = 0;
        SimpleMsg rmsg;
        std::string rs;
        ser.read(iss, rn);
        ser.read(iss, rmsg);
        ser.read(iss, rs);
        DMQ_ASSERT_TRUE(!iss.fail());
        DMQ_ASSERT_TRUE(rn == 42);
        DMQ_ASSERT_TRUE(rmsg.id == 7 && rmsg.value == 3.0f);
        DMQ_ASSERT_TRUE(rs == "test");
    }
}

// ---------------------------------------------------------------------------
// Safety and Bug Fix Tests (from code review)
// ---------------------------------------------------------------------------

/// Verify that reading a zero-length string correctly clears the target string.
static void EmptyStringBugFixTest()
{
    serialize ser;

    // std::string
    {
        std::string src = "";
        std::string dst = "previous data";
        
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        
        DMQ_ASSERT_TRUE(dst.empty());
    }

    // std::wstring
    {
        std::wstring src = L"";
        std::wstring dst = L"previous data";
        
        dmq::ByteWriter oss;
        ser.write(oss, src);
        dmq::ByteReader iss(oss);
        ser.read(iss, dst);
        
        DMQ_ASSERT_TRUE(dst.empty());
    }
}

/// Verify that truncated packets claiming many elements/characters fail BEFORE
/// container.reserve() / string.resize() allocates memory.
static void TruncatedAllocationBoundTests()
{
    serialize ser;

    // 1. Truncated std::vector<SimpleMsg> claiming 64 elements with only 2 trailing bytes
    {
        dmq::ByteWriter oss;
        uint8_t type = static_cast<uint8_t>(serialize::Type::VECTOR);
        uint16_t claimed = 64;
        oss.write(reinterpret_cast<const char*>(&type), sizeof(type));
        ser.write(oss, claimed, false);
        uint16_t junk = 0;
        oss.write(reinterpret_cast<const char*>(&junk), sizeof(junk));

        dmq::ByteReader iss(oss);
        std::vector<SimpleMsg> dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(dst.capacity() == 0);   // failed before reserve(64)
    }

    // 2. Truncated std::vector<bool> claiming 64 elements with 0 remaining bytes
    {
        dmq::ByteWriter oss;
        uint8_t type = static_cast<uint8_t>(serialize::Type::VECTOR);
        uint16_t claimed = 64;
        oss.write(reinterpret_cast<const char*>(&type), sizeof(type));
        ser.write(oss, claimed, false);

        dmq::ByteReader iss(oss);
        std::vector<bool> dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(dst.capacity() == 0);
    }

    // 3. Truncated std::vector<SimpleMsg*> claiming 64 pointers with 4 remaining bytes
    {
        dmq::ByteWriter oss;
        uint8_t type = static_cast<uint8_t>(serialize::Type::VECTOR);
        uint16_t claimed = 64;
        oss.write(reinterpret_cast<const char*>(&type), sizeof(type));
        ser.write(oss, claimed, false);
        uint32_t junk = 0;
        oss.write(reinterpret_cast<const char*>(&junk), sizeof(junk));

        dmq::ByteReader iss(oss);
        std::vector<SimpleMsg*> dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(dst.capacity() == 0);
    }

    // 4. Truncated std::string claiming 500 bytes with only 4 remaining bytes
    {
        dmq::ByteWriter oss;
        uint8_t type = static_cast<uint8_t>(serialize::Type::STRING);
        uint16_t claimed = 500;
        oss.write(reinterpret_cast<const char*>(&type), sizeof(type));
        ser.write(oss, claimed, false);
        oss.write("abcd", 4);

        dmq::ByteReader iss(oss);
        std::string dst;
        const size_t initialCap = dst.capacity();
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(dst.capacity() == initialCap);  // failed before resize(500)
    }

    // 5. Truncated std::wstring claiming 10 wide chars (needs 20 bytes) with only 10 bytes
    {
        dmq::ByteWriter oss;
        uint8_t type = static_cast<uint8_t>(serialize::Type::WSTRING);
        uint16_t claimed = 10;
        oss.write(reinterpret_cast<const char*>(&type), sizeof(type));
        ser.write(oss, claimed, false);
        const char tenBytes[10] = {};
        oss.write(tenBytes, sizeof(tenBytes));

        dmq::ByteReader iss(oss);
        std::wstring dst;
        const size_t initialCap = dst.capacity();
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(dst.capacity() == initialCap);
    }

    // 6. Valid 64-element vector & string still parse cleanly
    {
        std::vector<int32_t> src(64);
        for (int i = 0; i < 64; ++i)
            src[i] = i * 3;
        std::vector<int32_t> dst;
        DMQ_ASSERT_TRUE(RoundTrip(src, dst));
        DMQ_ASSERT_TRUE(dst == src);
    }
}

// ---------------------------------------------------------------------------
// Hostile input: malformed framing, containers cut short, bad bools
// ---------------------------------------------------------------------------

struct StrVecMsg : public serialize::I
{
    std::vector<std::string> v;
    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override { return ms.write(os, v); }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override { return ms.read(is, v); }
};

struct BoolMsg : public serialize::I
{
    bool b = false;
    int32_t after = 0;
    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override { ms.write(os, b); return ms.write(os, after); }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override { ms.read(is, b); return ms.read(is, after); }
};

/// Counts live instances, to check a failed pointer-container read frees them
struct CountedMsg : public SimpleMsg
{
    static int live;
    CountedMsg() { ++live; }
    ~CountedMsg() override { --live; }
};
int CountedMsg::live = 0;

struct PtrVecMsg : public serialize::I
{
    std::vector<CountedMsg*> v;
    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override { return ms.write(os, v); }
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override { return ms.read(is, v); }
};

/// A distinct allocator type (std::vector<bool, std::allocator<bool>> is just std::vector<bool>)
template <class T>
struct TestAlloc
{
    using value_type = T;
    TestAlloc() = default;
    template <class U> TestAlloc(const TestAlloc<U>&) {}
    T* allocate(size_t n) { return std::allocator<T>().allocate(n); }
    void deallocate(T* p, size_t n) { std::allocator<T>().deallocate(p, n); }
    bool operator==(const TestAlloc&) const { return true; }
    bool operator!=(const TestAlloc&) const { return false; }
};

static int s_hostileErrors = 0;
static void CountHostileError(serialize::ParsingError, int, const char*) { ++s_hostileErrors; }

/// Bytes of a written object, patchable: [0] USER_DEFINED tag, [1..2] its size
static std::vector<char> Bytes(const dmq::ByteWriter& os)
{
    return std::vector<char>(os.data(), os.data() + os.size());
}

static void SetU16(std::vector<char>& b, size_t pos, uint16_t v)
{
    b[pos] = static_cast<char>(v & 0xFF);
    b[pos + 1] = static_cast<char>(v >> 8);
}

static void HostileInputTests()
{
    // The literal types the generic read()/write() reject at compile time
    static_assert(serialize_traits::is_platform_sized<long double>::value, "");
    static_assert(serialize_traits::is_platform_sized<wchar_t>::value, "");
    static_assert(!serialize_traits::is_platform_sized<int32_t>::value, "");
    static_assert(!serialize_traits::is_platform_sized<int64_t>::value, "");
    static_assert(!serialize_traits::is_platform_sized<uint64_t>::value, "");
    static_assert(!serialize_traits::is_platform_sized<double>::value, "");

    // 1. An object that ends before the container's count does: the read fails
    //    (it used to fill the rest with default or uninitialized elements)
    {
        StrVecMsg src;
        src.v = { "0123456789", "abcdefghij", "ABCDEFGHIJ" };   // 13 bytes each on the wire
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        DMQ_ASSERT_TRUE(oss.good());
        std::vector<char> b = Bytes(oss);
        // size(2) + VECTOR tag(1) + count(2) + two strings(26): the third is missing
        SetU16(b, 1, static_cast<uint16_t>(2 + 3 + 26));
        dmq::ByteReader iss(b.data(), b.size());
        StrVecMsg dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(dst.v.empty());
    }

    // 2. An element that runs past its object's end fails, not reads the next object
    {
        StrVecMsg src;
        src.v = { "0123456789", "abcdefghij" };
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        SetU16(b, 1, static_cast<uint16_t>(2 + 3 + 13 + 8));   // second string cut after 5 of its 10 bytes
        dmq::ByteReader iss(b.data(), b.size());
        StrVecMsg dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        // The bytes are there, past the object's end: INVALID_INPUT, not STREAM_ERROR
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(dst.v.empty());
    }

    // 3. A number that crosses its object's end fails (INVALID_INPUT)
    {
        SimpleMsg src;
        src.id = 7;
        src.value = 1.5f;
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        SetU16(b, 1, static_cast<uint16_t>(2 + 5 + 3));   // value's tag and 2 of its 4 bytes
        dmq::ByteReader iss(b.data(), b.size());
        SimpleMsg dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
    }

    // 4. An object size smaller than its own size field is malformed
    for (uint16_t badSize : { uint16_t(0), uint16_t(1) })
    {
        SimpleMsg src;
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        SetU16(b, 1, badSize);
        dmq::ByteReader iss(b.data(), b.size());
        SimpleMsg dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
    }

    // 5. A repeated key in a map of pointers fails, and the objects already
    //    allocated are freed (the second one used to replace and leak the first)
    {
        std::map<int32_t, CountedMsg*> src;
        CountedMsg a, c;
        src[1] = &a;
        src[2] = &c;
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        // MAP tag(1) + count(2) + key(4) + flag(1) + SimpleMsg(13): the second key
        const size_t secondKey = 3 + 4 + 1 + 13;
        DMQ_ASSERT_TRUE(b[secondKey] == 2);
        b[secondKey] = 1;
        dmq::ByteReader iss(b.data(), b.size());
        std::map<int32_t, CountedMsg*> dst;
        const int liveBefore = CountedMsg::live;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(CountedMsg::live == liveBefore);   // the first object was freed
    }

    // 6. A vector of pointers cut short frees what it allocated
    {
        std::vector<CountedMsg*> src;
        CountedMsg a, c;
        src.push_back(&a);
        src.push_back(&c);
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        b.resize(b.size() - 3);   // cut inside the second object
        dmq::ByteReader iss(b.data(), b.size());
        std::vector<CountedMsg*> dst;
        const int liveBefore = CountedMsg::live;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(CountedMsg::live == liveBefore);   // the first object was freed
    }

    // 6a. A repeated element in a set of pointers ordered by value fails, and
    //     frees both objects; so does a second null
    {
        struct ById { bool operator()(const CountedMsg* x, const CountedMsg* y) const {
            if (!x || !y) return x < y;
            return x->id < y->id; } };
        std::set<CountedMsg*, ById> src;
        CountedMsg a, c;
        a.id = 1;
        c.id = 2;
        src.insert(&a);
        src.insert(&c);
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        // SET tag(1) + count(2) + flag(1) + CountedMsg(13): the second object's id
        // (its USER_DEFINED tag, size and LITERAL tag come first)
        const size_t secondId = 3 + 1 + 13 + 1 + 3 + 1;
        DMQ_ASSERT_TRUE(b[secondId] == 2);
        b[secondId] = 1;
        dmq::ByteReader iss(b.data(), b.size());
        std::set<CountedMsg*, ById> dst;
        const int liveBefore = CountedMsg::live;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(dst.empty());
        DMQ_ASSERT_TRUE(CountedMsg::live == liveBefore);

        std::set<CountedMsg*> nulls = { nullptr };
        dmq::ByteWriter oss2;
        ser.write(oss2, nulls);
        std::vector<char> b2 = Bytes(oss2);   // SET, count 1, flag 0
        SetU16(b2, 1, 2);
        b2.push_back(0);                      // a second null
        dmq::ByteReader iss2(b2.data(), b2.size());
        std::set<CountedMsg*> dst2;
        ser.clearLastError();
        ser.read(iss2, dst2);
        DMQ_ASSERT_TRUE(iss2.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
    }

    // 6b. An object that ends right after a pointer's "not null" flag fails
    //     (the object read used to skip as a missing field: a phantom object)
    {
        PtrVecMsg src;
        CountedMsg a;
        src.v.push_back(&a);
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        SetU16(b, 1, static_cast<uint16_t>(2 + 3 + 1));   // size, VECTOR tag and count, the flag
        dmq::ByteReader iss(b.data(), b.size());
        PtrVecMsg dst;
        const int liveBefore = CountedMsg::live;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(dst.v.empty());
        DMQ_ASSERT_TRUE(CountedMsg::live == liveBefore);
    }

    // 6c. A count the data can't hold at the element's size fails before reserve()
    {
        dmq::ByteWriter oss;
        serialize ser;
        const uint8_t type = static_cast<uint8_t>(serialize::Type::VECTOR);
        const uint16_t claimed = 4;   // 4 x 8 bytes, only 8 follow
        oss.write(reinterpret_cast<const char*>(&type), sizeof(type));
        ser.write(oss, claimed, false);
        const int64_t one = 1;
        oss.write(reinterpret_cast<const char*>(&one), sizeof(one));
        dmq::ByteReader iss(oss);
        std::vector<int64_t> dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::STREAM_ERROR);
        DMQ_ASSERT_TRUE(dst.capacity() == 0);
    }

    // 7. A bool byte other than 0 or 1 is malformed
    {
        BoolMsg src;
        src.b = true;
        src.after = 5;
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        // USER_DEFINED tag(1) + size(2) + LITERAL tag(1): the bool's byte
        DMQ_ASSERT_TRUE(b[4] == 1);
        b[4] = 2;
        dmq::ByteReader iss(b.data(), b.size());
        BoolMsg dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);

        // and both values round-trip
        BoolMsg back;
        DMQ_ASSERT_TRUE(RoundTrip(src, back));
        DMQ_ASSERT_TRUE(back.b && back.after == 5);
    }
    {
        std::vector<bool> src = { true };
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, src);
        std::vector<char> b = Bytes(oss);
        DMQ_ASSERT_TRUE(b.back() == 1);   // VECTOR, count, LITERAL, the element
        b.back() = 2;
        dmq::ByteReader iss(b.data(), b.size());
        std::vector<bool> dst;
        ser.clearLastError();
        ser.read(iss, dst);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(dst.empty());
    }
    {
        dmq::ByteWriter oss;
        serialize ser;
        ser.writeEndian(oss);
        std::vector<char> b = Bytes(oss);
        DMQ_ASSERT_TRUE(b.size() == 2);
        b[1] = 2;
        dmq::ByteReader iss(b.data(), b.size());
        bool le = false;
        ser.clearLastError();
        ser.readEndian(iss, le);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);

        // On a reader that already failed it reads nothing and reports nothing
        s_hostileErrors = 0;
        ser.setErrorHandler(&CountHostileError);
        ser.readEndian(iss, le);
        ser.setErrorHandler(nullptr);
        DMQ_ASSERT_TRUE(s_hostileErrors == 0);
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
    }

    // 8. A wstring character that doesn't fit in the 2 bytes on the wire fails
    //    the write (it used to lose its high bits)
    if constexpr (sizeof(wchar_t) > 2)
    {
        std::wstring s(1, static_cast<wchar_t>(0x1F600));
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, s);
        DMQ_ASSERT_TRUE(oss.fail());
        DMQ_ASSERT_TRUE(ser.getLastError() == serialize::ParsingError::INVALID_INPUT);
        DMQ_ASSERT_TRUE(oss.size() == 0);   // nothing written
    }
    {
        std::wstring src = L"A\u00e9\uffff", dst;
        DMQ_ASSERT_TRUE(RoundTrip(src, dst));
        DMQ_ASSERT_TRUE(dst == src);
    }

    // 9. A failure is reported once: later fields on the failed reader are
    //    skipped without another error (END_OF_FILE used to replace the first)
    {
        SimpleMsg a, c;
        a.id = 1;
        c.id = 2;
        dmq::ByteWriter oss;
        serialize ser;
        ser.write(oss, a);
        ser.write(oss, c);
        std::vector<char> b = Bytes(oss);
        b.resize(5);   // inside the first object
        dmq::ByteReader iss(b.data(), b.size());
        SimpleMsg da, dc;
        s_hostileErrors = 0;
        ser.setErrorHandler(&CountHostileError);
        ser.clearLastError();
        ser.read(iss, da);
        const serialize::ParsingError first = ser.getLastError();
        ser.read(iss, dc);
        ser.setErrorHandler(nullptr);
        DMQ_ASSERT_TRUE(iss.fail());
        DMQ_ASSERT_TRUE(s_hostileErrors == 1);
        DMQ_ASSERT_TRUE(first != serialize::ParsingError::NONE);
        DMQ_ASSERT_TRUE(ser.getLastError() == first);
    }

    // 10. A vector<bool> with another allocator round-trips too
    {
        std::vector<bool, TestAlloc<bool>> src = { true, false, true }, dst;
        DMQ_ASSERT_TRUE(RoundTrip(src, dst));
        DMQ_ASSERT_TRUE(dst == src);
    }
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

void SerializeTests()
{
#if defined(DMQ_SERIALIZE_SERIALIZE)
    static_assert(std::is_same_v<dmq::serialization::Serializer<void(int)>,
                                 dmq::serialization::serializer::Serializer<void(int)>>,
                  "dmq::serialization::Serializer must alias the active backend");
#endif
    PrimitiveTests();
    StringTests();
    CharArrayTests();
    UserDefinedObjectTests();
    VersioningTests();
    ContainerValueTests();
    ContainerStringTests();
    ConstContainerTests();
    NestedContainerTests();
    ArrayTests();
    ContainerPointerTests();
    EndiannessTests();
    ErrorTests();
    MultiObjectStreamTests();
    EmptyStringBugFixTest();
    TruncatedAllocationBoundTests();
    HostileInputTests();
}
