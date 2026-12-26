#ifndef DMQ_MSGPACK_SERIALIZER_H
#define DMQ_MSGPACK_SERIALIZER_H

/// @file MsgpackSerializer.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Serialize callable argument data using MessagePack library for transport
/// to a remote. Endianness correctly handled by MessagePack library.
///
/// MessagePack reports errors by throwing (e.g. msgpack::type_error); the
/// exception propagates to DelegateRemote, which reports ERR_SERIALIZE /
/// ERR_DESERIALIZE_EXCEPTION. So this adapter needs exceptions, with
/// DMQ_ASSERTS off (an #error says so otherwise).
///
/// A received message can't make msgpack-c allocate for more array or map
/// elements, string, binary or extension bytes, or nesting levels than it has
/// bytes: each takes at least one.

#include "msgpack.hpp"
#include "delegate-mq/delegate/ISerializer.h"
#include <type_traits>

// msgpack-c reports bad input by throwing, and DelegateRemote turns that into
// ERR_DESERIALIZE_EXCEPTION only in a build with exceptions and without
// DMQ_ASSERTS. Otherwise a malformed message would end the program.
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
#error "MsgpackSerializer.h needs C++ exceptions and DMQ_ASSERTS off: msgpack-c throws on bad input"
#endif

namespace dmq::serialization::msgpack {

namespace detail {
// Serializes each remote function argument
template<typename... Args>
void make_serialized(::msgpack::sbuffer& buffer, Args&&... args) {
    (::msgpack::pack(buffer, args), ...);  // C++17 fold expression to serialize
}
} // namespace detail

template <class R>
class Serializer; // Not defined

// Serialize all target function argument data using MessagePack library
template<class RetType, class... Args>
class Serializer<RetType(Args...)> : public dmq::ISerializer<RetType(Args...)>
{
public:
    // Write arguments into the buffer, replacing what it held (DelegateMQ
    // reuses one buffer per remote delegate)
    virtual dmq::ByteWriter& Write(dmq::ByteWriter& os, const Args&... args) override {
        os.reset();

        ::msgpack::sbuffer buffer;
        detail::make_serialized(buffer, args...);
        os.write(buffer.data(), buffer.size());
        return os;
    }

    // Read arguments from the received bytes (unpacked in place, no copy)
    virtual dmq::ByteReader& Read(dmq::ByteReader& is, Args&... args) override {
        if (!is.good())
            return is;

        const char* data = is.data() + is.tellg();
        const size_t size = is.remaining();

        // No data for the arguments: fail, so the caller reports a
        // deserialize error instead of invoking with default values.
        if (size == 0 && sizeof...(Args) > 0) {
            is.setfail();
            return is;
        }

        size_t offset = 0;

        // msgpack-c's defaults (0xffffffff) let a 5-byte array header request
        // gigabytes: bound every count by the bytes received
        const ::msgpack::unpack_limit limit(size, size, size, size, size, size);

        // Helper lambda to unpack one argument at a time from the buffer
        auto unpack_one = [&](auto& arg) {
            // msgpack::unpack parses one object and updates 'offset' to point to the next byte
            ::msgpack::object_handle oh = ::msgpack::unpack(data, size, offset, nullptr, nullptr, limit);

            // Convert msgpack object to specific C++ type. A const T& argument
            // refers to DelegateRemote's own storage (ISerializer::Read()).
            auto& target = dmq::detail::ReadTarget(arg);
            target = oh.get().as<std::remove_reference_t<decltype(target)>>();
            };

        // Use C++17 fold expression to call unpack_one for each argument in 'args'
        (unpack_one(args), ...);
        is.skip(offset);
        return is;
    }
};

} // namespace dmq::serialization::msgpack


#endif // DMQ_MSGPACK_SERIALIZER_H
