#ifndef DMQ_CEREAL_SERIALIZER_H
#define DMQ_CEREAL_SERIALIZER_H

/// @file CerealSerializer.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Serialize callable argument data using Cereal library for transport
/// to a remote.
///
/// The wire format is Cereal's binary archive, in the sender's native byte
/// order: both sides must have the same endianness (and type sizes).
///
/// For trusted peers only: Cereal's binary archive reads a container's 64-bit
/// count from the message and resizes to it before reading the elements, so a
/// few bytes can make it allocate gigabytes.
///
/// Cereal reports errors by throwing; the exception propagates to
/// DelegateRemote, which reports ERR_SERIALIZE / ERR_DESERIALIZE_EXCEPTION.
/// So this adapter needs exceptions, with DMQ_ASSERTS off (an #error says so
/// otherwise).

#include "delegate-mq/delegate/ISerializer.h"

// DelegateRemote turns Cereal's exceptions into ERR_DESERIALIZE_EXCEPTION only
// in a build with exceptions and without DMQ_ASSERTS. Otherwise a malformed
// message would end the program. Checked before Cereal's headers, which don't
// compile without exceptions.
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
#error "CerealSerializer.h needs C++ exceptions and DMQ_ASSERTS off: Cereal throws on bad input"
#endif

#include <cereal/archives/binary.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/vector.hpp>
#include <istream>
#include <ostream>
#include <streambuf>

namespace dmq::serialization::cereal {

namespace detail {

/// Cereal's archives need std streams; DelegateMQ hands serializers a
/// ByteWriter / ByteReader. These stream buffers bridge the two, without a
/// copy. Only an app that picks Cereal pays for iostreams.
class WriterStreamBuf : public std::streambuf {
public:
    explicit WriterStreamBuf(dmq::ByteWriter& w) : m_w(w) {}
protected:
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        m_w.write(s, static_cast<size_t>(n));
        return m_w.good() ? n : 0;
    }
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof()))
            return traits_type::not_eof(ch);
        const char c = traits_type::to_char_type(ch);
        m_w.write(&c, 1);
        return m_w.good() ? ch : traits_type::eof();
    }
private:
    dmq::ByteWriter& m_w;
};

class ReaderStreamBuf : public std::streambuf {
public:
    explicit ReaderStreamBuf(dmq::ByteReader& r) {
        char* begin = const_cast<char*>(r.data() + r.tellg());  // read only: no put area
        setg(begin, begin, begin + r.remaining());
    }
    size_t consumed() const { return static_cast<size_t>(gptr() - eback()); }
};

} // namespace detail

template <class R>
class Serializer; // Not defined

// Serialize all target function argument data using Cereal
template<class RetType, class... Args>
class Serializer<RetType(Args...)> : public dmq::ISerializer<RetType(Args...)>
{
public:
    // Write arguments into the buffer, replacing what it held
    virtual dmq::ByteWriter& Write(dmq::ByteWriter& os, const Args&... args) override {
        os.reset();
        detail::WriterStreamBuf buf(os);
        std::ostream stream(&buf);
        {
            ::cereal::BinaryOutputArchive archive(stream);
            (archive(args), ...); // C++17 fold expression to serialize each argument
        }
        if (!stream.good())
            os.setfail();
        return os;
    }

    // Read arguments from the received bytes
    virtual dmq::ByteReader& Read(dmq::ByteReader& is, Args&... args) override {
        if (!is.good()) {
            is.setfail();   // nothing read: fail(), not just eof()
            return is;
        }
        detail::ReaderStreamBuf buf(is);
        std::istream stream(&buf);
        {
            ::cereal::BinaryInputArchive archive(stream);
            // A const T& argument refers to DelegateRemote's own storage
            (archive(dmq::detail::ReadTarget(args)), ...); // C++17 fold expression to deserialize
        }
        is.skip(buf.consumed());
        if (stream.fail())
            is.setfail();
        return is;
    }
};

} // namespace dmq::serialization::cereal


#endif // DMQ_CEREAL_SERIALIZER_H
