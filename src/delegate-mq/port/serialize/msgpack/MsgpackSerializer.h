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
/// msgpack-c allocates a container's elements when it reads the header, before
/// the elements, so nested headers of a few bytes each could demand gigabytes.
/// Read() first walks each argument without building it (a msgpack-c visitor,
/// no allocation) and rejects one whose containers declare more elements in
/// all than the message has bytes (each takes at least one); unpack() then
/// runs with every count bounded by the bytes received.

#include "delegate-mq/delegate/ISerializer.h"

// msgpack-c reports bad input by throwing, and DelegateRemote turns that into
// ERR_DESERIALIZE_EXCEPTION only in a build with exceptions and without
// DMQ_ASSERTS. Otherwise a malformed message would end the program. Checked
// before msgpack.hpp, which doesn't compile without exceptions.
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
#error "MsgpackSerializer.h needs C++ exceptions and DMQ_ASSERTS off: msgpack-c throws on bad input"
#endif

#include "msgpack.hpp"
#include <type_traits>

namespace dmq::serialization::msgpack {

namespace detail {
// Serializes each remote function argument
template<typename... Args>
void make_serialized(::msgpack::sbuffer& buffer, Args&&... args) {
    (::msgpack::pack(buffer, args), ...);  // C++17 fold expression to serialize
}

/// Walks one msgpack object without building it, and stops (parse() returns
/// false) once its arrays and maps declare more elements in all than the
/// budget: the bytes that follow, since each element takes at least one.
class ElementBudget : public ::msgpack::v2::null_visitor {
public:
    explicit ElementBudget(size_t budget) : m_budget(budget) {}
    bool start_array(uint32_t num_elements) { return Take(num_elements); }
    bool start_map(uint32_t num_kv_pairs) { return Take(num_kv_pairs) && Take(num_kv_pairs); }
private:
    bool Take(size_t n) {
        if (n > m_budget)
            return false;
        m_budget -= n;
        return true;
    }
    size_t m_budget;
};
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
        if (!is.good()) {
            is.setfail();   // nothing read: fail(), not just eof()
            return is;
        }
        if constexpr (sizeof...(Args) == 0) {
            return is;
        } else {
            const char* data = is.data() + is.tellg();
            const size_t size = is.remaining();

            // No data for the arguments: fail, so the caller reports a
            // deserialize error instead of invoking with default values.
            if (size == 0) {
                is.setfail();
                return is;
            }

            size_t offset = 0;

            // msgpack-c's defaults (0xffffffff) let a 5-byte array header request
            // gigabytes: bound every count by the bytes received
            const ::msgpack::unpack_limit limit(size, size, size, size, size, size);

            // Unpack one argument; false (and the reader failed) if its
            // containers declare more elements than the bytes left can hold
            auto unpack_one = [&](auto& arg) -> bool {
                size_t probe = offset;
                detail::ElementBudget budget(size - offset);
                if (!::msgpack::v2::parse(data, size, probe, budget)) {
                    is.setfail();
                    return false;
                }

                // msgpack::unpack parses one object and updates 'offset' to point to the next byte
                ::msgpack::object_handle oh = ::msgpack::unpack(data, size, offset, nullptr, nullptr, limit);

                // Convert msgpack object to specific C++ type. A const T& argument
                // refers to DelegateRemote's own storage (ISerializer::Read()).
                auto& target = dmq::detail::ReadTarget(arg);
                target = oh.get().as<std::remove_reference_t<decltype(target)>>();
                return true;
            };

            // C++17 fold expression: unpack each argument in order, stopping at a failure
            if ((unpack_one(args) && ...))
                is.skip(offset);
            return is;
        }
    }
};

} // namespace dmq::serialization::msgpack


#endif // DMQ_MSGPACK_SERIALIZER_H
