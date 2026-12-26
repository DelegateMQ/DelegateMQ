#ifndef DMQ_ISERIALIZER_H
#define DMQ_ISERIALIZER_H

/// @file ISerializer.h
/// @brief Interface for custom argument serialization/deserialization.
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.

#include "DelegateOpt.h"
#include <type_traits>

namespace dmq {

    template <class R>
    class ISerializer; // Not defined

    /// @TODO Implement the ISerializer interface if necessary.
    /// @brief Interface definition for serializing remote function arguments.
    ///
    /// @details
    /// When using Remote Delegates, the library needs a way to turn arbitrary C++ function arguments
    /// into bytes (for network transport) and back again. 
    ///
    /// Users must implement this interface for the specific function signatures they intend to call 
    /// remotely, OR use one of the pre-defined serializers provided in `port/serialize`
    /// (e.g., MessagePack, JSON, Cereal).
    /// 
    /// @tparam RetType The return type of the function signature.
    /// @tparam Args The variadic argument types of the function signature.
    template<class RetType, class... Args>
    class ISerializer<RetType(Args...)>
    {
    public:
        virtual ~ISerializer() = default;

        /// @brief Serializes function arguments into the byte buffer.
        ///
        /// @details
        /// Called by the `DelegateRemote` when the user invokes a remote delegate.
        /// The implementation must write every argument in `args` into `os`, and
        /// call `os.setfail()` if it can't.
        ///
        /// @param[out] os The buffer to write the bytes to.
        /// @param[in] args The actual arguments passed to the delegate invocation.
        /// @return Reference to the buffer.
        virtual ByteWriter& Write(ByteWriter& os, const Args&... args) = 0;

        /// @brief Deserializes data from the byte reader into function arguments.
        /// 
        /// @details
        /// Called by the receiving endpoint before invoking the target function.
        /// The implementation must read the bytes from `is` and populate the references in `args`.
        /// 
        /// @note
        /// When deserializing pointer arguments like `const T*`, `args` will be a reference 
        /// to a `const T*` (`const T*&`). Because the object is conceptually const, writing 
        /// deserialized data directly to `*arg` is ill-formed. As a workaround, implementations 
        /// must use `const_cast<T*>(arg)` to cast away constness and write to the underlying 
        /// mutable storage provided by the framework. Fill that storage; don't point the
        /// pointer at a new object, which nothing would free. A `const T&` argument
        /// refers to that storage too, so `const_cast` it the same way to fill it.
        /// 
        /// @param[in] is The received bytes. On bad or missing data, call `is.setfail()`
        /// (reading past the end sets it already).
        /// @param[out] args References to the arguments where the data should be stored.
        /// @return Reference to the reader.
        virtual ByteReader& Read(ByteReader& is, Args&... args) = 0;
    };

    namespace detail {
        /// @brief The storage behind an ISerializer::Read() argument, without the
        /// const of a `const T&` parameter: DelegateRemote passes its own
        /// non-const objects (see Read()), so a serializer can fill them.
        /// Internal: used by the serializer adapters under port/serialize/.
        template <class A>
        constexpr std::remove_const_t<A>& ReadTarget(A& arg) noexcept
        {
            return const_cast<std::remove_const_t<A>&>(arg);
        }
    }
}

#endif