#ifndef DMQ_MAKE_TUPLE_HEAP_H
#define DMQ_MAKE_TUPLE_HEAP_H

/// @file make_tuple_heap.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, Aug 2020.
///
/// @brief Helpers for storing the arguments of a non-blocking async call.
///
/// @details `DelegateAsyncMsg` (`DelegateAsync.h`) builds its `std::tuple<Args...>` of
/// arguments with `store_async_arg()`, one argument at a time, for transport through a
/// thread message queue. By-value arguments are stored in the tuple directly; for
/// pointer, pointer-to-pointer and reference arguments, `heap_copy_arg()` makes a heap
/// copy of the data, freed by a `heap_arg_deleter` once the call is done.
///
/// The destination thread uses `std::apply()` to invoke the target function using
/// the tuple of arguments.

#include <utility>
#include <memory>
#include <type_traits>
#include "DelegateOpt.h"
DMQ_OPTIMIZE_ON

namespace dmq 
{
template<class T>
struct is_shared_ptr : std::false_type {};

template<class T>
struct is_shared_ptr<std::shared_ptr<T>> : std::true_type {};

template<class T>
struct is_shared_ptr<std::shared_ptr<T>&> : std::true_type {};

template<class T>
struct is_shared_ptr<const std::shared_ptr<T>&> : std::true_type {};

template<class T>
struct is_shared_ptr<std::shared_ptr<T>*> : std::true_type {};

template<class T>
struct is_shared_ptr<const std::shared_ptr<T>*> : std::true_type {};

template<class T>
struct is_unique_ptr : std::false_type {};

template<class T>
struct is_unique_ptr<std::unique_ptr<T>> : std::true_type {};
   
/// @brief Base class for all deleter's
class heap_arg_deleter_base
{
public:
    virtual ~heap_arg_deleter_base() = default;

    XALLOCATOR
};

/// @brief Forward declaration for heap argument deleter
template<typename T>
class heap_arg_deleter;

/// @brief Frees heap memory for pointer heap argument
template<typename T>
class heap_arg_deleter<T*> : public heap_arg_deleter_base
{
public:
    heap_arg_deleter(T* arg) : m_arg(arg) { }
    virtual ~heap_arg_deleter() {
        xdelete(m_arg);
    }
private:
    T* m_arg;
};

/// @brief Frees heap memory for pointer to pointer heap argument
template<typename T>
class heap_arg_deleter<T**> : public heap_arg_deleter_base
{
public:
    // Capture the original inner pointer at construction so the destructor always
    // frees the xnew'd copy, regardless of whether the target function overwrites
    // *arg. Only the library's own copies are freed: a pointer the target writes
    // into *arg is the target's (it may point to a static, an existing object, or
    // memory from plain new, which xdelete() can't free under DMQ_ALLOCATOR). A
    // non-blocking caller never sees it, so the target must not allocate into *arg.
    heap_arg_deleter(T** arg) : m_arg(arg), m_inner(arg ? *arg : nullptr) {}
    virtual ~heap_arg_deleter() {
        xdelete(m_inner);       // free the original xnew'd inner copy (may be nullptr)
        xdelete(m_arg);         // free the outer pointer storage
    }
private:
    T** m_arg;
    T*  m_inner;  // original value of *arg at dispatch time
};

// The three heap_copy_arg() overloads below make the heap copy for a pointer,
// pointer-to-pointer or reference argument and register a deleter for it in
// `heapArgs`; the deleter frees the copy when the message is destroyed. They are
// overloads (not one function with if constexpr) so the same overload is chosen for
// every argument type as when they were `tuple_append()`.
//
// Failure handling: BAD_ALLOC() never returns (DMQ_ASSERTS calls the noreturn
// FaultHandler, otherwise it throws std::bad_alloc), so code after it doesn't run.
// If heapArgs.push_back() throws, the local `deleter` going out of scope frees the copy.

/// @brief Heap-copy a pointer-to-pointer argument: the pointee and the pointer.
/// @return The heap copy (a `nullptr` inner pointer if `arg` or `*arg` is null).
template <typename Arg>
Arg** heap_copy_arg(xlist<std::shared_ptr<heap_arg_deleter_base>>& heapArgs, Arg** arg)
{
    Arg** heap_arg = nullptr;
    Arg** del_arg = nullptr;

    if (arg != nullptr && *arg != nullptr) {
        // Allocate memory for heap_arg and copy the value
        heap_arg = xnew<Arg*>();
        if (!heap_arg) {
            BAD_ALLOC();
        } else {
            *heap_arg = xnew<Arg>(**arg);
            if (!*heap_arg) {
                xdelete(heap_arg);
                BAD_ALLOC();
            } else {
                del_arg = heap_arg;
            }
        }
    }
    else {
        // If arg is nullptr or *arg is nullptr, create heap_arg as nullptr
        heap_arg = xnew<Arg*>(nullptr);
        if (!heap_arg) {
            BAD_ALLOC();
        } else {
            del_arg = heap_arg;
        }
    }

    auto deleter = xmake_shared<heap_arg_deleter<Arg**>>(del_arg);
    if (!deleter) {
        if (del_arg) {
            if (*del_arg) xdelete(*del_arg);
            xdelete(del_arg);
        }
        BAD_ALLOC();
    }
    heapArgs.push_back(deleter);
    return heap_arg;
}

/// @brief Heap-copy a pointer argument's pointee.
/// @return The heap copy, or `nullptr` if `arg` is null.
template <typename Arg>
Arg* heap_copy_arg(xlist<std::shared_ptr<heap_arg_deleter_base>>& heapArgs, Arg* arg)
{
    Arg* heap_arg = nullptr;
    Arg* del_arg = nullptr;
    if (arg != nullptr) {
        heap_arg = xnew<Arg>(*arg);
        if (!heap_arg) {
            BAD_ALLOC();
        } else {
            del_arg = heap_arg;
        }
    }
    auto deleter = xmake_shared<heap_arg_deleter<Arg*>>(del_arg);
    if (!deleter) {
        if (del_arg) {
            xdelete(del_arg);
        }
        BAD_ALLOC();
    }
    heapArgs.push_back(deleter);
    return heap_arg;
}

/// @brief Heap-copy a reference argument.
/// @return A reference to the heap copy.
template <typename Arg>
Arg& heap_copy_arg(xlist<std::shared_ptr<heap_arg_deleter_base>>& heapArgs, Arg& arg)
{
    Arg* heap_arg = xnew<Arg>(arg);
    Arg* del_arg = nullptr;
    if (!heap_arg) {
        BAD_ALLOC();
    } else {
        del_arg = heap_arg;
    }
    auto deleter = xmake_shared<heap_arg_deleter<Arg*>>(del_arg);
    if (!deleter) {
        if (del_arg) {
            xdelete(del_arg);
        }
        BAD_ALLOC();
    }
    heapArgs.push_back(deleter);
    return *heap_arg;
}

/// @brief A character type whose pointer usually means a string: an async call
/// would copy only the first character (see store_async_arg()).
template <typename T>
struct is_text_char : std::bool_constant<
    std::is_same_v<T, char> || std::is_same_v<T, wchar_t> ||
    std::is_same_v<T, char16_t> || std::is_same_v<T, char32_t>
#if defined(__cpp_char8_t)
    || std::is_same_v<T, char8_t>
#endif
    > {};

/// @brief Store one argument of a non-blocking async call. Chooses by `Param`, the
/// bound function's declared parameter type, not by how the argument arrives.
/// @details
/// - By-value parameter: returned as-is (moved). The message's `std::tuple<Args...>`
///   element holds its own copy, so a heap copy would only be copied again.
/// - Reference or pointer parameter: the caller's data is copied to the heap (freed
///   through `heapArgs` once the call is done) and a reference/pointer to that copy is
///   returned, using the `heap_copy_arg()` overloads above.
///
/// This replaced `make_tuple_heap()`, which heap-copied every argument, by-value ones
/// too. An earlier attempt to skip the copy for values added an `Arg&&` overload of
/// `tuple_append()` (now `heap_copy_arg()`), i.e. chose by the argument's value
/// category. It silently stopped applying when `make_tuple_heap()` began passing its
/// arguments on as lvalues, and was later removed. Deciding from `Param` with
/// `if constexpr` doesn't depend on overload resolution.
/// @tparam Param The declared parameter type of the bound function.
/// @param heapArgs The list of deleters for heap-allocated arguments.
/// @param arg The argument, forwarded as `Param`.
/// @return The value (by-value `Param`), or a reference/pointer to the heap copy.
template <typename Param, typename A>
decltype(auto) store_async_arg(xlist<std::shared_ptr<heap_arg_deleter_base>>& heapArgs, A&& arg)
{
    static_assert(!std::is_same<std::decay_t<Param>, void*>::value, "void* argument not allowed");
#if !defined(DMQ_ALLOW_ASYNC_CHAR_PTR)
    // A pointer argument's pointee is copied, one object: for a char* that's the
    // first character, not the string, and the target reads past it. (A blocking
    // async-wait call passes the pointer itself while the caller waits, so it's
    // fine there.) signed/unsigned char are allowed: uint8_t* is usually one byte.
    static_assert(!(std::is_pointer_v<std::decay_t<Param>> &&
                    is_text_char<std::remove_cv_t<std::remove_pointer_t<std::decay_t<Param>>>>::value),
        "char*/const char* argument in a non-blocking async call: only the first character "
        "is copied, not the string. Take std::string (or dmq::xstring) instead. Define "
        "DMQ_ALLOW_ASYNC_CHAR_PTR if one character by pointer is really what you mean.");
#endif
    if constexpr (std::is_reference_v<Param>) {
        // Pass as an lvalue so heap_copy_arg()'s Arg& overload makes the heap copy;
        // it returns a reference to that copy.
        auto& lv = arg;
        return heap_copy_arg(heapArgs, lv);
    } else if constexpr (std::is_pointer_v<Param>) {
        using Pointee = std::remove_pointer_t<Param>;
        static_assert(!(std::is_pointer_v<Pointee> && std::is_pointer_v<std::remove_pointer_t<Pointee>>),
            "Pointer-to-pointer-to-pointer (T***) arguments are not allowed on async delegates");
        auto& lv = arg;
        if constexpr (std::is_pointer_v<Pointee> && std::is_const_v<Pointee>) {
            // T* const*: no heap_copy_arg() overload deduces it as a pointer to
            // pointer (Arg** can't bind a const inner pointer), so Arg* would copy
            // only the inner pointer, an address on the caller's stack. Copy both
            // levels through the T** overload, which only reads them.
            using Inner = std::remove_pointer_t<std::remove_cv_t<Pointee>>;
            Inner** mutableArg = const_cast<Inner**>(static_cast<Param>(lv));
            Param heapPtr = heap_copy_arg(heapArgs, mutableArg);
            return heapPtr;
        } else {
            // Pointer and pointer-to-pointer: heap copy of the pointee, as before.
            Param heapPtr = heap_copy_arg(heapArgs, lv);
            return heapPtr;
        }
    } else {
        return std::forward<A>(arg);
    }
}

}

DMQ_OPTIMIZE_OFF

#endif
