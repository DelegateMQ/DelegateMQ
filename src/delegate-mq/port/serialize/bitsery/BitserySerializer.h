#ifndef DMQ_BITSERY_SERIALIZER_H
#define DMQ_BITSERY_SERIALIZER_H

/// @file BitserySerializer.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Serialize callable argument data using Bitsery for transport
/// to a remote. Bitsery provides fast, compact binary serialization.
///
/// Wire format: Bitsery's default configuration, little-endian on every host
/// (Bitsery swaps on a big-endian one). Write() measures the arguments first,
/// then serializes into one scratch buffer of that size: a message larger than
/// DMQ_MAX_MESSAGE_SIZE fails the writer (overflowed(), ERR_MESSAGE_TOO_LARGE)
/// without allocating for it.
///
/// A container or string's serialize function names its maximum element
/// count (`s.container(v, maxSize)`, `s.text1b(str, maxSize)`): Bitsery
/// checks a received count against it and then resizes, so keep it to what
/// a message can really hold.

#include "delegate-mq/delegate/ISerializer.h"

#if defined(DMQ_SERIALIZE_BITSERY)

// Core Bitsery
#include <bitsery/bitsery.h>
#include <bitsery/adapter/buffer.h>
#include <bitsery/adapter/measure_size.h>

// Common Traits (Include these so standard types work out of the box)
#include <bitsery/traits/string.h>
#include <bitsery/traits/vector.h>
#include <bitsery/traits/list.h>

#include <type_traits>

namespace dmq::serialization::bitsery {

template <class R>
class Serializer; // Not defined

template<class RetType, class... Args>
class Serializer<RetType(Args...)> : public dmq::ISerializer<RetType(Args...)>
{
public:
    // Bitsery buffer adapters: writes go to an xstring sized by a measuring
    // pass, then into the ByteWriter; reads run over the received bytes in
    // place (BufferAdapterTraits<const T*>), with no copy.
    using OutputAdapter = ::bitsery::OutputBufferAdapter<dmq::xstring>;
    using InputAdapter = ::bitsery::InputBufferAdapter<const char*>;

    // No try/catch here: this adapter must build without exceptions (-fno-exceptions),
    // the common embedded setting. Failures are reported through the writer/reader
    // flags, which DelegateRemote checks (ERR_DESERIALIZE / ERR_BUFFER).
    virtual dmq::ByteWriter& Write(dmq::ByteWriter& os, const Args&... args) override {
        // Replace what the buffer held: DelegateMQ reuses it per remote delegate
        os.reset();

        // Measure first (no allocation), so an oversized message fails the
        // writer like any other write past its cap instead of growing the
        // scratch buffer past the largest allocator block (a BAD_ALLOC fault)
        ::bitsery::Serializer<::bitsery::MeasureSize> measure{};
        (measure.object(args), ...);
        const size_t size = measure.adapter().writtenBytesCount();
        if (size > os.maxsize()) {
            // write() past the cap copies nothing and sets fail() and overflowed()
            static const char kNone = 0;
            os.write(&kNone, size);
            return os;
        }

        dmq::xstring buffer;
        buffer.resize(size);   // one allocation; the adapter writes into it
        ::bitsery::Serializer<OutputAdapter> writer{ buffer };

        // Serialize each argument using C++17 fold expression
        (writer.object(args), ...);

        writer.adapter().flush();
        os.write(buffer.data(), writer.adapter().writtenBytesCount());
        return os;
    }

    virtual dmq::ByteReader& Read(dmq::ByteReader& is, Args&... args) override {
        if (!is.good()) {
            is.setfail();   // nothing read: fail(), not just eof()
            return is;
        }

        ::bitsery::Deserializer<InputAdapter> reader{ is.data() + is.tellg(), is.remaining() };

        // Deserialize each argument using fold expression. A const T& argument
        // refers to DelegateRemote's own storage (ISerializer::Read()).
        (reader.object(dmq::detail::ReadTarget(args)), ...);

        // A truncated or malformed message: fail the reader.
        if (reader.adapter().error() != ::bitsery::ReaderError::NoError) {
            is.setfail();
        } else {
            is.skip(reader.adapter().currentReadPos());
        }
        return is;
    }
};

} // namespace dmq::serialization::bitsery

#endif // DMQ_SERIALIZE_BITSERY

#endif // DMQ_BITSERY_SERIALIZER_H
