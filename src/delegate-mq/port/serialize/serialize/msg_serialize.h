#ifndef MSG_SERIALIZE_H_
#define MSG_SERIALIZE_H_

/// @file msg_serialize.h
/// @see https://github.com/endurodave/MessageSerialize
/// @author David Lafreniere
/// @date 2024
///
/// @brief A robust, header-only C++ binary serialization library.
///
/// @details
/// This library provides a framework for marshaling C++ objects, primitives, and STL
/// containers into a byte buffer (dmq::ByteWriter) and demarshaling them back from one
/// (dmq::ByteReader). It is designed for network communication where binary compatibility
/// and protocol evolution are required.
///
/// DelegateMQ's copy of MessageSerialize: the standalone library works on std:: streams;
/// this one on dmq::ByteWriter / dmq::ByteReader, so it needs no iostreams (and none of
/// their code size: about 150 KB of flash on an ESP32-S3). Both always seek, which user
/// objects need (their size is filled in after they're written).
///
/// **Key Features:**
/// * **Single Header:** A self-contained, header-only library with no external dependencies
///   beyond the standard C++ library (STL).
/// * **Endianness Handling:** Wire format is little-endian. Automatic byte-swapping on
///   big-endian hosts ensures compatibility between mixed-endian architectures.
/// * **STL Container Support:** Native serialization for std::vector, std::list, std::map,
///   std::set, std::string, and std::wstring.
/// * **Protocol Versioning:** Supports "Forward/Backward Compatibility" by handling
///   size mismatches. If a received user-defined object is larger than expected (newer version),
///   the parser safely discards the extra data.
/// * **Type Safety:** Uses SFINAE and compile-time static assertions to prevent
///   serialization of unsupported types or unsafe pointers.
/// * **Deep Copying:** Supports serializing containers of pointers, automatically
///   allocating memory upon deserialization.
/// * **Error Handling:** Includes a callback-based error reporting mechanism for
///   buffer errors (overflow, truncated input), type mismatches, and boundary violations.
///
/// **Usage:**
/// User-defined classes must inherit from `serialize::I` and implement the `read()`
/// and `write()` methods.

#include <stdint.h>
#include <string.h>
#include <algorithm>
#include "delegate-mq/delegate/DelegateOpt.h"   // DMQ_ASSERT_TRUE, dmq::SERIALIZE_* limits
#include <limits>
#include <type_traits>
#include <new>
#if defined(DMQ_NO_RTTI)
    // No typeid: the parse handler gets the type's dmq::TypeId (DelegateCast.h)
    #define MSG_SERIALIZE_TYPE_ID(expr) dmq::TypeIdOf<decltype(expr)>()
#else
    #include <typeinfo>
    #define MSG_SERIALIZE_TYPE_ID(expr) typeid(expr)
#endif
#include <memory>
#include <array>
#include <vector>
#include <list>
#include <map>
#include <set>
#include <string>

namespace serialize_traits
{
    template <typename T>
    struct is_shared_ptr : std::false_type {};

    template <typename T>
    struct is_shared_ptr<std::shared_ptr<T>> : std::true_type {};

    template <typename U>
    struct is_unsupported_container : std::false_type {};
}

// Compile-time rejection of std containers this serializer doesn't support, so
// they fail with a clear message rather than deep in a template. Define
// DMQ_SERIALIZE_NO_CONTAINER_CHECK to skip it and the headers it includes
// (<deque>, <unordered_map>, ...), which an MCU build may not want.
#if !defined(DMQ_SERIALIZE_NO_CONTAINER_CHECK)

#include <deque>
#include <forward_list>
#include <queue>
#include <stack>
#include <unordered_set>
#include <unordered_map>

    template <typename T, typename Compare, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::multiset<T, Compare, Alloc>> : std::true_type {};

    template <typename U, typename V>
    struct serialize_traits::is_unsupported_container<std::pair<U, V>> : std::true_type {};

    template <typename T, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::deque<T, Alloc>> : std::true_type {};

    template <typename T, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::forward_list<T, Alloc>> : std::true_type {};

    template <typename T, typename Container, typename Compare>
    struct serialize_traits::is_unsupported_container<std::priority_queue<T, Container, Compare>> : std::true_type {};

    template <typename T, typename Container>
    struct serialize_traits::is_unsupported_container<std::queue<T, Container>> : std::true_type {};

    template <typename T, typename Container>
    struct serialize_traits::is_unsupported_container<std::stack<T, Container>> : std::true_type {};

    template <typename T, typename Hash, typename KeyEqual, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::unordered_set<T, Hash, KeyEqual, Alloc>> : std::true_type {};

    template <typename T, typename Hash, typename KeyEqual, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::unordered_multiset<T, Hash, KeyEqual, Alloc>> : std::true_type {};

    template <typename Key, typename T, typename Hash, typename KeyEqual, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::unordered_map<Key, T, Hash, KeyEqual, Alloc>> : std::true_type {};

    template <typename Key, typename T, typename Hash, typename KeyEqual, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::unordered_multimap<Key, T, Hash, KeyEqual, Alloc>> : std::true_type {};

    template <typename Key, typename T, typename Compare, typename Alloc>
    struct serialize_traits::is_unsupported_container<std::multimap<Key, T, Compare, Alloc>> : std::true_type {};
#endif  // !DMQ_SERIALIZE_NO_CONTAINER_CHECK

namespace serialize_traits
{
    /// True for a literal whose size differs between platforms and isn't on the
    /// wire: long double, wchar_t, and long / unsigned long where they aren't the
    /// platform's fixed-width type (int32_t is long on arm-none-eabi, int64_t is
    /// long on 64-bit Linux, and those stay allowed). Use the <cstdint> types.
    template <typename T, typename U = typename std::remove_cv<T>::type>
    struct is_platform_sized : std::integral_constant<bool,
        std::is_same<U, long double>::value ||
        std::is_same<U, wchar_t>::value ||
        ((std::is_same<U, long>::value || std::is_same<U, unsigned long>::value) &&
         !std::is_same<U, int32_t>::value && !std::is_same<U, uint32_t>::value &&
         !std::is_same<U, int64_t>::value && !std::is_same<U, uint64_t>::value)> {};

    /// The fewest bytes one container element takes on the wire, used to
    /// reject a count the remaining data can't hold before allocating for it:
    /// a literal is sizeof(T) bytes (no type tag inside a container), a
    /// pointer element a 1-byte null flag, anything else (string, container,
    /// serialize::I object) a type tag and a 16-bit size.
    template <typename T>
    constexpr size_t min_wire_bytes()
    {
        return std::is_pointer<T>::value ? 1 :
            (std::is_arithmetic<T>::value || std::is_enum<T>::value) ? sizeof(T) : 3;
    }
}

/// @brief The serialize class binary serializes and deserializes C++ objects.
/// @details Each class need to implement the serialize::I abstract interface
/// to allow binary serialization into a dmq::ByteWriter. A default constructor is required
/// for the serialized object. Most container elements can be stored by value or
/// by pointer. C++ containers supported are:
///
///     vector
///     array (std::array, uses the VECTOR type so it interoperates with vector)
///     list
///     map
///     set
///     string
///     wstring
///     char[]
///
/// Always check the byte reader or byte writer to ensure no errors
/// before using data. e.g.
///
/// if (ss.good())
///     // Do something with input or output data
///
/// This serialization class is not thread safe and a serialize instance should
/// only be accessed from a single task.
///
/// The serialize class support receiving objects that have more or less data fields
/// than what is currently being parsed. If more data is received after parsing an
/// object, the extra data is discarded. If less data is received, the parsing of the
/// extra data fields does not occur. This supports the protocol changing by adding new
/// data elements to an object. Once the protocol is released at a particular version,
/// new data elements can be added but existing ones cannot be removed/changed.
///
/// @note The size field of a user-defined object is backfilled with
///       dmq::ByteWriter::seekp() after the object is written; every ByteWriter
///       supports that, so there is no seekability requirement as with streams.
class serialize
{
public:
    /// @brief Abstract interface that all serialized user defined classes inherit.
    class I
    {
    public:
        virtual ~I() = default;

        /// Inheriting class implements the write function. Write each
        /// class member to the byte writer. Write in the same order as read().
        /// Each level within the hierarchy must implement. Ensure base
        /// write() implementation is called if necessary.
        /// @param[in] ms - the message serialize instance
        /// @param[in] os - the byte writer
        /// @return The byte writer
        virtual dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) = 0;

        /// Inheriting class implements the read function. Read each
        /// class member from the byte reader. Read in the same order as write().
        /// Each level within the hierarchy must implement. Ensure base
        /// read() implementation is called if necessary.
        /// @param[in] ms - the message serialize instance
        /// @param[in] is - the byte reader
        /// @return The byte reader
        virtual dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) = 0;
    };

    enum class Type
    {
        UNKNOWN = 0,
        LITERAL = 1,
        STRING = 8,
        WSTRING = 9,
        VECTOR = 20,
        MAP = 21,
        LIST = 22,
        SET = 23,
        ENDIAN = 30,
        USER_DEFINED = 31,
    };

    enum class ParsingError
    {
        NONE,
        TYPE_MISMATCH,
        STREAM_ERROR,
        NON_SEEKABLE_STREAM,    // Unused: dmq::ByteWriter/ByteReader always seek (kept so the codes don't shift)
        STRING_TOO_LONG,
        CONTAINER_TOO_MANY,
        INVALID_INPUT,
        END_OF_FILE,
        NESTING_TOO_DEEP        // USER_DEFINED nesting exceeded MAX_PARSE_STACK_DEPTH
    };

    serialize() = default;
    ~serialize() = default;

    /// Returns true if the host is little-endian.
    /// @return Returns true if little-endian.
    static bool LE()
    {
        const uint16_t n = 1;
        return (*reinterpret_cast<const uint8_t*>(&n) == 1);
    }

    /// Read endian from the byte reader.
    /// @param[in] is - byte reader
    /// @param[out] littleEndian - set to true if data was written on a little-endian host
    /// @return The byte reader.
    dmq::ByteReader& readEndian(dmq::ByteReader& is, bool& littleEndian)
    {
        if (check_stop_parse(is))
            return is;
        if (read_type(is, Type::ENDIAN))
            read_bool(is, littleEndian);
        return is;
    }

    /// Write current CPU endian to the byte writer.
    /// @param[in] os - byte writer
    void writeEndian(dmq::ByteWriter& os)
    {
        const uint8_t littleEndian = LE() ? 1 : 0;
        write_type(os, Type::ENDIAN);
        write_internal(os, reinterpret_cast<const char*>(&littleEndian), sizeof(littleEndian));
    }

    /// Read a user defined object implementing the serialize::I interface from a byte reader.
    /// Normally the sender and receiver object is the same size. However, if a newer version of
    /// the object is introduced on one side the sizes will differ. If received object is smaller
    /// than sent object, the extra data in the sent object is discarded.
    /// @param[in] is - the byte reader
    /// @param[in] t_ - the object to read
    /// @return The byte reader
    dmq::ByteReader& read(dmq::ByteReader& is, I* t_)
    {
        if (check_stop_parse(is))
            return is;

        if (check_pointer(is, t_))
        {
            if (read_type(is, Type::USER_DEFINED))
            {
                uint16_t size = 0;
                const size_t startPos = is.tellg();

                if (!read_u16(is, size))    // cut short inside the size field
                    return is;

                // The size counts its own 2 bytes, so less is malformed. And it
                // must fit in the data (compared as a remaining count, so
                // startPos + size can't overflow).
                if (size < sizeof(uint16_t) || size > is.size() - startPos) {
                    raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                    is.setfail();
                    return is;
                }

                const size_t targetStopPos = startPos + size;

                // Bounds check: ensure size does not exceed parent object's bounds
                if (stopParsePosIdx > 0 && targetStopPos > stopParsePosStack[stopParsePosIdx - 1]) {
                    raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                    is.setfail();
                    return is;
                }

                parseStatus(MSG_SERIALIZE_TYPE_ID(*t_), size);

                // Save the stop parsing position to prevent parsing overrun
                if (!push_stop_parse_pos(targetStopPos)) {
                    raiseError(ParsingError::NESTING_TOO_DEEP, __LINE__, __FILE__);
                    is.setfail();
                    return is;
                }

                {
                    // Pops even if the object's read() throws, so a reused
                    // serialize instance isn't left with a stale frame
                    StopParseGuard frame{ *this };
                    t_->read(*this, is);
                }

                if (is.good())
                {
                    // Every read inside the object is bounded by its end
                    // (frame_remaining()), so it can't have read past it.
                    const size_t endPos = is.tellg();
                    if (endPos > targetStopPos)
                    {
                        raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                        is.setfail();
                        return is;
                    }
                    // A newer sender's larger object: skip the fields this
                    // receiver doesn't know.
                    if (endPos < targetStopPos)
                        is.skip(targetStopPos - endPos);
                }
                return is;
            }
        }
        return is;
    }

    /// Read a std::string from a byte reader.
    /// @param[in] is - the byte reader
    /// @param[in] s - the string to read
    /// @return The byte reader
    template <typename Traits, typename Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::basic_string<char, Traits, Alloc>& s)
    {
        if (check_stop_parse(is))
            return is;

        if (read_type(is, Type::STRING))
        {
            uint16_t size = 0;
            s.clear();
            if (read_u16(is, size) && check_slength(is, size))
            {
                s.resize(size);
                parseStatus(MSG_SERIALIZE_TYPE_ID(s), s.size());
                read_internal(is, &s[0], size, true);
            }
        }
        return is;
    }

    /// Read a std::wstring from a byte reader.
    /// @param[in] is - the byte reader
    /// @param[in] s - the string to read
    /// @return The byte reader
    template <typename Traits, typename Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::basic_string<wchar_t, Traits, Alloc>& s)
    {
        if (check_stop_parse(is))
            return is;

        if (read_type(is, Type::WSTRING))
        {
            uint16_t size = 0;
            s.clear();
            if (read_u16(is, size) && check_slength(is, size, WCHAR_SIZE))
            {
                s.resize(size);
                parseStatus(MSG_SERIALIZE_TYPE_ID(s), s.size());
                for (uint16_t ii = 0; ii < size && is.good(); ii++)
                {
                    uint16_t c = 0;
                    read_internal(is, reinterpret_cast<char*>(&c), WCHAR_SIZE);
                    s[ii] = static_cast<wchar_t>(c);
                }
            }
        }
        return is;
    }

    /// Read a character string from a byte reader.
    /// @param[in] is - the byte reader
    /// @param[in] str - the character string to read into
    /// @param[in] maxLen - the capacity of str in bytes (including null terminator)
    /// @return The byte reader
    dmq::ByteReader& read(dmq::ByteReader& is, char* str, size_t maxLen)
    {
        if (check_stop_parse(is))
            return is;

        if (read_type(is, Type::STRING))
        {
            uint16_t size = 0;
            if (!read_u16(is, size) || !check_pointer(is, str))
                return is;
            if (maxLen == 0)
            {
                raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
                is.setfail();
                return is;
            }
            // Leave str a valid (empty) C string on every early return below.
            // An empty std::string is sent with size 0 and no bytes.
            str[0] = '\0';
            if (size == 0)
                return is;
            if (!check_slength(is, size))
                return is;
            if (size > maxLen)
            {
                raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
                is.setfail();
                return is;
            }
            parseStatus(MSG_SERIALIZE_TYPE_ID(str), size);
            read_internal(is, str, size, true);

            // Truncated input: read_internal() failed (and reported it), so str
            // holds nothing valid
            if (!is.good())
            {
                str[0] = '\0';
                return is;
            }

            // Strings go out without a terminator (older versions sent one with
            // a const char*). Terminate here if the data didn't, failing if
            // there's no room.
            if (str[size - 1] != '\0')
            {
                if (size < maxLen)
                {
                    str[size] = '\0';
                }
                else
                {
                    str[maxLen - 1] = '\0';
                    raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
                    is.setfail();
                }
            }
        }
        return is;
    }

    /// Read a vector<bool> container from a byte reader. The vector<bool> items are
    /// stored differently and therefore need special handling to serialize.
    /// Unlike other specializations of vector, std::vector<bool> does not manage a
    /// dynamic array of bool objects. Instead, it is supposed to pack the boolean
    /// values into a single bit each.
    /// @param[in] is - the byte reader
    /// @param[in] container - the vector container to read into
    /// @return The byte reader
    /// @note Each element goes out as a tagged literal (2 bytes), unlike a
    /// std::array<bool, N> or a vector of another element type (untagged), so a
    /// vector<bool> field can't be read as a std::array<bool, N> on the other side.
    template <class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::vector<bool, Alloc>& container)
    {
        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::VECTOR))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, 2))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                // One allocation of the final size instead of regrowing per element.
                container.reserve(size);
                for (uint16_t i = 0; i < size; ++i)
                {
                    bool t = false;
                    if (!begin_element(is) || !read_type(is, Type::LITERAL) || !read_bool(is, t))
                        break;
                    container.push_back(t);
                }
                if (!is.good())
                    container.clear();
            }
        }
        return is;
    }

    /// Write a user defined object implementing the serialize::I interface to a byte writer.
    /// @note The object size is backfilled with os.seekp() after writing.
    /// @param[in] os - the byte writer
    /// @param[in] t_ - the object to write
    /// @return The byte writer
    dmq::ByteWriter& write(dmq::ByteWriter& os, I* t_)
    {
        if (check_pointer(os, t_))
        {
            uint16_t elementSize = 0;

            write_type(os, Type::USER_DEFINED);
            const size_t elementSizePos = os.tellp();
            write(os, elementSize, false);

            // Write user defined object
            t_->write(*this, os);

            if (os.good())
            {
                // Backfill the object size
                const size_t currentPos = os.tellp();
                os.seekp(elementSizePos);
                auto sizeDiff = currentPos - elementSizePos;
                if (sizeDiff > UINT16_MAX) {
                    raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                    os.setfail();
                    return os;
                }
                elementSize = static_cast<uint16_t>(sizeDiff);
                write(os, elementSize, false);
                os.seekp(currentPos);
            }
            return os;
        }
        return os;
    }

    /// Write a const std::string to a byte writer.
    /// @param[in] os - the byte writer
    /// @param[in] s - the string to write
    /// @return The byte writer
    template <typename Traits, typename Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::basic_string<char, Traits, Alloc>& s)
    {
        if (s.size() > MAX_STRING_SIZE) {
            raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(s.size());
        write_type(os, Type::STRING);
        write(os, size, false);
        if (check_stream(os) && check_slength(os, size))
        {
            write_internal(os, s.c_str(), size, true);
        }
        return os;
    }

    /// Write a std::string to a byte writer.
    /// @param[in] os - the byte writer
    /// @param[in] s - the string to write
    /// @return The byte writer
    template <typename Traits, typename Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::basic_string<char, Traits, Alloc>& s)
    {
        return write(os, static_cast<const std::basic_string<char, Traits, Alloc>&>(s));
    }

    /// Write a const std::wstring to a byte writer.
    /// @param[in] os - the byte writer
    /// @param[in] s - the string to write
    /// @return The byte writer
    template <typename Traits, typename Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::basic_string<wchar_t, Traits, Alloc>& s)
    {
        if (s.size() > MAX_STRING_SIZE) {
            raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        // Two bytes per character on the wire (UCS-2). Where wchar_t is 4 bytes
        // (Linux, arm-none-eabi) a character above U+FFFF doesn't fit: fail
        // rather than send it with its high bits dropped.
        if constexpr (sizeof(wchar_t) > WCHAR_SIZE)
        {
            for (const wchar_t ch : s)
            {
                if (static_cast<typename std::make_unsigned<wchar_t>::type>(ch) > 0xFFFFu)
                {
                    raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                    os.setfail();
                    return os;
                }
            }
        }
        uint16_t size = static_cast<uint16_t>(s.size());
        write_type(os, Type::WSTRING);
        write(os, size, false);
        if (check_stream(os) && check_slength(os, size))
        {
            for (uint16_t ii = 0; ii < size; ii++)
            {
                const uint16_t c = static_cast<uint16_t>(s[ii]);
                write_internal(os, reinterpret_cast<const char*>(&c), WCHAR_SIZE);
            }
        }
        return os;
    }

    /// Write a std::wstring to a byte writer.
    /// @param[in] os - the byte writer
    /// @param[in] s - the string to write
    /// @return The byte writer
    template <typename Traits, typename Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::basic_string<wchar_t, Traits, Alloc>& s)
    {
        return write(os, static_cast<const std::basic_string<wchar_t, Traits, Alloc>&>(s));
    }

    /// Write a character string to a byte writer.
    /// @param[in] os - the byte writer
    /// @param[in] str - the character string to write.
    /// @return The byte writer
    dmq::ByteWriter& write(dmq::ByteWriter& os, char* str)
    {
        return write(os, static_cast<const char*>(str));
    }

    /// Write a const character string to a byte writer.
    /// @param[in] os - the byte writer
    /// @param[in] str - the character string to write.
    /// @return The byte writer
    dmq::ByteWriter& write(dmq::ByteWriter& os, const char* str)
    {
        if (check_pointer(os, str))
        {
            // Check before narrowing: a length over 65535 would wrap the 16-bit
            // size and silently send a truncated string.
            const size_t len = strlen(str);
            if (len > MAX_STRING_SIZE)
            {
                raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
                os.setfail();
                return os;
            }
            // No terminator on the wire, the same as std::string: the reader
            // adds one for a char buffer, and a std::string keeps every byte.
            uint16_t size = static_cast<uint16_t>(len);
            write_type(os, Type::STRING);
            write(os, size, false);
            if (check_stream(os) && check_slength(os, size))
            {
                write_internal(os, str, size, true);
            }
        }
        return os;
    }

    /// Write a vector<bool> container to a byte writer. The vector<bool> items are
    /// stored differently and therefore need special handling to serialize.
    /// Unlike other specializations of vector, std::vector<bool> does not manage a
    /// dynamic array of bool objects. Instead, it is supposed to pack the boolean
    /// values into a single bit each.
    /// @param[in] os - the byte writer
    /// @param[in] container - the vector container to write
    /// @return The byte writer
    template <class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::vector<bool, Alloc>& container)
    {
        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::VECTOR);
        write(os, size, false);
        if (check_stream(os) && check_container_size(os, size))
        {
            for (const bool c : container)
            {
                write(os, c);
            }
        }
        return os;
    }

    /// Read an object from a byte reader.
    /// @param[in] is - the byte reader
    /// @param[in] t_ - the object to read into
    /// @param[in] readPrependedType - true to read and check the type tag that
    /// write() put before the value; false when the caller already handled it
    /// @return The byte reader
    template<typename T>
    dmq::ByteReader& read(dmq::ByteReader& is, T& t_, bool readPrependedType = true)
    {
        check_literal_type<T>();

        if (check_stop_parse(is))
            return is;

        if constexpr (std::is_class<T>::value)
        {
            // T may be const-qualified when called from a const context; the
            // static_assert above guarantees T derives from serialize::I.
            read(is, static_cast<serialize::I*>(const_cast<std::remove_const_t<T>*>(&t_)));
            return is;
        }
        else
        {
            if (readPrependedType)
            {
                if (!read_type(is, Type::LITERAL))
                    return is;
                parseStatus(MSG_SERIALIZE_TYPE_ID(t_), sizeof(t_));
            }
            if constexpr (std::is_same<std::remove_cv_t<T>, bool>::value)
                read_bool(is, const_cast<bool&>(t_));
            else
                read_internal(is, reinterpret_cast<char*>(const_cast<std::remove_cv_t<T>*>(&t_)), sizeof(t_));
            return is;
        }
    }

    /// Write an object to a byte writer.
    /// @param[in] os - the byte writer
    /// @param[in] t_ - the object to write
    /// @param[in] prependType - true to write a type tag before the value, which
    /// read() checks; false when the caller writes it (e.g. a container's size)
    /// @return The byte writer
    template<typename T>
    dmq::ByteWriter& write(dmq::ByteWriter& os, T& t_, bool prependType = true)
    {
        check_literal_type<T>();

        if constexpr (std::is_class<T>::value)
        {
            // T may be const-qualified when called from a const context; the
            // static_assert above guarantees T derives from serialize::I.
            return write(os, static_cast<serialize::I*>(const_cast<std::remove_const_t<T>*>(&t_)));
        }
        else
        {
            if (prependType)
                write_type(os, Type::LITERAL);
            if constexpr (std::is_same<std::remove_cv_t<T>, bool>::value)
            {
                // One byte, 0 or 1, whatever the compiler's bool representation
                const uint8_t b = t_ ? 1 : 0;
                return write_internal(os, reinterpret_cast<const char*>(&b), sizeof(b));
            }
            else
            {
                return write_internal(os, reinterpret_cast<const char*>(&t_), sizeof(t_));
            }
        }
    }

    /// Write a vector container to a byte writer. The items in vector are stored
    /// by value.
    /// @param[in] os - the byte writer
    /// @param[in] container - the vector container to write
    /// @return The byte writer
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::vector<T, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<T>::value, "Type T must not be a shared_ptr type");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::VECTOR);
        write(os, size, false);
        if (check_stream(os) && check_container_size(os, size))
        {
            for (const auto& item : container)
            {
                write_element(os, item);
            }
        }
        return os;
    }

    /// Read into a vector container from a byte reader. Items in vector are stored
    /// by value.
    /// @param[in] is - the byte reader
    /// @param[in] container - the vector container to read into
    /// @return The byte reader
    template <class T, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::vector<T, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<T>::value, "Type T must not be a shared_ptr type");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::VECTOR))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, serialize_traits::min_wire_bytes<T>()))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                // One allocation of the final size instead of regrowing per element.
                container.reserve(size);
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    T t{};
                    read_element(is, t);
                    if (!is.good())
                        break;
                    container.push_back(std::move(t));
                }
                if (!is.good())
                    container.clear();
            }
        }
        return is;
    }

    /// Write a vector container to a byte writer. The items in vector are stored
    /// by pointer.
    /// @param[in] os - the byte writer
    /// @param[in] container - the vector container to write
    /// @return The byte writer
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::vector<T*, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, T>::value, "Type T must be derived from serialize::I");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::VECTOR);
        write(os, size, false);

        if (check_stream(os) && check_container_size(os, size))
        {
            for (auto* ptr : container)
            {
                if (ptr != nullptr)
                {
                    bool notNULL = true;
                    write(os, notNULL, false);

                    auto* i = static_cast<I*>(ptr);
                    write(os, i);
                }
                else
                {
                    bool notNULL = false;
                    write(os, notNULL, false);
                }
            }

        }
        return os;
    }

    /// Read into a vector container from a byte reader. Items in vector stored
    /// by pointer. Operator new called to create object instances.
    /// @param[in] is - the byte reader
    /// @param[in] container - the vector container to read into
    /// @return The byte reader
    template <class T, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::vector<T*, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, T>::value, "Type T must be derived from serialize::I");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::VECTOR))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, 1))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                // Frees what this read allocated if it fails or throws
                FreeOnFail<std::remove_reference_t<decltype(container)>> guard{ &container };
                // One allocation of the final size instead of regrowing per element.
                container.reserve(size);
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    std::unique_ptr<T> object;
                    if (!read_pointer_element(is, object))
                        break;
                    container.push_back(object.get());
                    object.release();
                }
                if (is.good())
                    guard.c = nullptr;   // keep them: the read succeeded
            }
        }
        return is;
    }

    /// Write a map container to a byte writer. The items in map are stored
    /// by value.
    /// @param[in] os - the byte writer
    /// @param[in] container - the map container to write
    /// @return The byte writer
    template <class K, class V, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::map<K, V, P, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<V>::value, "Type V must not be a shared_ptr type");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::MAP);
        write(os, size, false);
        if (check_stream(os) && check_container_size(os, size))
        {
            for (const auto& entry : container)
            {
                write_element(os, entry.first);
                write_element(os, entry.second);
            }
        }
        return os;
    }

    /// Read into a map container from a byte reader. Items in map are stored
    /// by value.
    /// @param[in] is - the byte reader
    /// @param[in] container - the map container to read into
    /// @return The byte reader
    template <class K, class V, class P, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::map<K, V, P, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<V>::value, "Type V must not be a shared_ptr type");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::MAP))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, serialize_traits::min_wire_bytes<K>() + serialize_traits::min_wire_bytes<V>()))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    K key{};
                    read_element(is, key);
                    if (!begin_element(is))
                        break;
                    V value{};
                    read_element(is, value);
                    if (!is.good())
                        break;
                    container[key] = std::move(value);
                }
                if (!is.good())
                    container.clear();
            }
        }
        return is;
    }

    /// Write a map container to a byte writer. The items in map are stored
    /// by pointer.
    /// @param[in] os - the byte writer
    /// @param[in] container - the map container to write
    /// @return The byte writer
    template <class K, class V, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::map<K, V*, P, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, V>::value, "Type V must be derived from serialize::I");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::MAP);
        write(os, size, false);

        if (check_stream(os) && check_container_size(os, size))
        {
            for (const auto& entry : container)
            {
                write_element(os, entry.first);

                if (entry.second != nullptr)
                {
                    bool notNULL = true;
                    write(os, notNULL, false);

                    auto* i = static_cast<I*>(entry.second);
                    write(os, i);
                }
                else
                {
                    bool notNULL = false;
                    write(os, notNULL, false);
                }
            }
        }
        return os;
    }

    /// Read into a map container from a byte reader. Items in map stored
    /// by pointer. Operator new called to create object instances.
    /// @param[in] is - the byte reader
    /// @param[in] container - the map container to read into
    /// @return The byte reader
    template <class K, class V, class P, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::map<K, V*, P, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, V>::value, "Type V must be derived from serialize::I");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::MAP))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, serialize_traits::min_wire_bytes<K>() + 1))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                // Frees what this read allocated if it fails or throws
                FreeOnFail<std::remove_reference_t<decltype(container)>> guard{ &container };
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    K key{};
                    read_element(is, key);
                    if (!begin_element(is))
                        break;
                    // A repeated key would replace (and leak) the object already stored
                    if (container.find(key) != container.end())
                    {
                        raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                        is.setfail();
                        break;
                    }
                    std::unique_ptr<V> object;
                    if (!read_pointer_element(is, object))
                        break;
                    container.emplace(key, object.get());
                    object.release();
                }
                if (is.good())
                    guard.c = nullptr;   // keep them: the read succeeded
            }
        }
        return is;
    }

    /// Write a set container to a byte writer. The items in set are stored
    /// by value.
    /// @param[in] os - the byte writer
    /// @param[in] container - the set container to write
    /// @return The byte writer
    template <class T, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::set<T, P, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<T>::value, "Type T must not be a shared_ptr type");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::SET);
        write(os, size, false);

        if (check_stream(os) && check_container_size(os, size))
        {
            for (const auto& item : container)
            {
                write_element(os, item);
            }
        }
        return os;
    }

    /// Read into a set container from a byte reader. Items in set are stored
    /// by value.
    /// @param[in] is - the byte reader
    /// @param[in] container - the set container to read into
    /// @return The byte reader
    template <class T, class P, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::set<T, P, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<T>::value, "Type T must not be a shared_ptr type");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::SET))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, serialize_traits::min_wire_bytes<T>()))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    T t{};
                    read_element(is, t);
                    if (!is.good())
                        break;
                    container.insert(std::move(t));
                }
                if (!is.good())
                    container.clear();
            }
        }
        return is;
    }

    /// Write a set container to a byte writer. The items in set are stored
    /// by pointer.
    /// @param[in] os - the byte writer
    /// @param[in] container - the set container to write
    /// @return The byte writer
    template <class T, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::set<T*, P, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, T>::value, "Type T must be derived from serialize::I");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::SET);
        write(os, size, false);
        if (check_stream(os) && check_container_size(os, size))
        {
            for (auto ptr : container)
            {
                if (ptr != nullptr)
                {
                    bool notNULL = true;
                    write(os, notNULL, false);

                    auto* i = static_cast<I*>(ptr);
                    write(os, i);
                }
                else
                {
                    bool notNULL = false;
                    write(os, notNULL, false);
                }
            }
        }
        return os;
    }

    /// Read into a set container from a byte reader. Items in set stored
    /// by pointer. Operator new called to create object instances.
    /// @param[in] is - the byte reader
    /// @param[in] container - the set container to read into
    /// @return The byte reader
    template <class T, class P, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::set<T*, P, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, T>::value, "Type T must be derived from serialize::I");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::SET))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, 1))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                // Frees what this read allocated if it fails or throws
                FreeOnFail<std::remove_reference_t<decltype(container)>> guard{ &container };
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    std::unique_ptr<T> object;
                    if (!read_pointer_element(is, object))
                        break;
                    // A set ordered by value (not by pointer) can refuse one
                    if (object && !container.insert(object.get()).second)
                    {
                        raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                        is.setfail();
                        break;
                    }
                    if (!object)
                        container.insert(nullptr);
                    object.release();
                }
                if (is.good())
                    guard.c = nullptr;   // keep them: the read succeeded
            }
        }
        return is;
    }

    /// Write a list container to a byte writer. The items in list are stored
    /// by value.
    /// @param[in] os - the byte writer
    /// @param[in] container - the list container to write
    /// @return The byte writer
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::list<T, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<T>::value, "Type T must not be a shared_ptr type");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::LIST);
        write(os, size, false);

        if (check_stream(os) && check_container_size(os, size))
        {
            for (const auto& item : container)
            {
                write_element(os, item);
            }
        }
        return os;
    }

    /// Read into a list container from a byte reader. Items in list are stored
    /// by value.
    /// @param[in] is - the byte reader
    /// @param[in] container - the list container to read into
    /// @return The byte reader
    template <class T, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::list<T, Alloc>& container)
    {
        static_assert(!serialize_traits::is_shared_ptr<T>::value, "Type T must not be a shared_ptr type");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::LIST))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, serialize_traits::min_wire_bytes<T>()))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    T t{};
                    read_element(is, t);
                    if (!is.good())
                        break;
                    container.push_back(std::move(t));
                }
                if (!is.good())
                    container.clear();
            }
        }
        return is;
    }

    /// Write a list container to a byte writer. The items in list are stored
    /// by pointer.
    /// @param[in] os - the byte writer
    /// @param[in] container - the list container to write
    /// @return The byte writer
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::list<T*, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, T>::value, "Type T must be derived from serialize::I");

        if (container.size() > MAX_CONTAINER_SIZE) {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            os.setfail();
            return os;
        }
        uint16_t size = static_cast<uint16_t>(container.size());
        write_type(os, Type::LIST);
        write(os, size, false);

        if (check_stream(os) && check_container_size(os, size))
        {
            for (auto* ptr : container)
            {
                if (ptr != nullptr)
                {
                    bool notNULL = true;
                    write(os, notNULL, false);

                    auto* i = static_cast<I*>(ptr);
                    write(os, i);
                }
                else
                {
                    bool notNULL = false;
                    write(os, notNULL, false);
                }
            }
        }
        return os;
    }

    /// Read into a list container from a byte reader. Items in list stored
    /// by pointer. Operator new called to create object instances.
    /// @param[in] is - the byte reader
    /// @param[in] container - the list container to read into
    /// @return The byte reader
    template <class T, class Alloc>
    dmq::ByteReader& read(dmq::ByteReader& is, std::list<T*, Alloc>& container)
    {
        static_assert(std::is_base_of<serialize::I, T>::value, "Type T must be derived from serialize::I");

        if (check_stop_parse(is))
            return is;

        container.clear();
        if (read_type(is, Type::LIST))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, 1))
            {
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                // Frees what this read allocated if it fails or throws
                FreeOnFail<std::remove_reference_t<decltype(container)>> guard{ &container };
                for (uint16_t i = 0; i < size; ++i)
                {
                    if (!begin_element(is))
                        break;
                    std::unique_ptr<T> object;
                    if (!read_pointer_element(is, object))
                        break;
                    container.push_back(object.get());
                    object.release();
                }
                if (is.good())
                    guard.c = nullptr;   // keep them: the read succeeded
            }
        }
        return is;
    }

    /// Write a std::array. Uses the VECTOR type marker on purpose (no separate ARRAY
    /// type), so the bytes match a std::vector and one side can declare the field as
    /// std::vector<T> while the other uses std::array<T, N>. The element count on the
    /// wire is what catches a mismatch: the array read requires exactly N. A fixed-size
    /// array needs no allocation, which suits fixed-block / no-heap targets.
    /// @param[in] os - the byte writer
    /// @param[in] container - the array to write
    /// @return The byte writer
    template <class T, size_t N>
    dmq::ByteWriter& write(dmq::ByteWriter& os, const std::array<T, N>& container)
    {
        static_assert(N <= MAX_CONTAINER_SIZE, "std::array larger than DMQ_SERIALIZE_MAX_CONTAINER_SIZE");
        static_assert(!std::is_pointer<T>::value, "std::array of pointers is not supported");
        write_type(os, Type::VECTOR);
        uint16_t size = static_cast<uint16_t>(N);
        write(os, size, false);
        if (check_stream(os))
        {
            for (const auto& item : container)
                write_element(os, item);
        }
        return os;
    }

    /// Read into a std::array. Accepts the VECTOR type marker, so it reads data
    /// written from a std::vector or a std::array. The received element count must
    /// equal N; otherwise the read fails (INVALID_INPUT) and the array is unchanged.
    /// A list, set or map fails with TYPE_MISMATCH.
    /// @param[in] is - the byte reader
    /// @param[in] container - the array to read into
    /// @return The byte reader
    template <class T, size_t N>
    dmq::ByteReader& read(dmq::ByteReader& is, std::array<T, N>& container)
    {
        static_assert(N <= MAX_CONTAINER_SIZE, "std::array larger than DMQ_SERIALIZE_MAX_CONTAINER_SIZE");
        static_assert(!std::is_pointer<T>::value, "std::array of pointers is not supported");

        if (check_stop_parse(is))
            return is;

        if (read_type(is, Type::VECTOR))
        {
            uint16_t size = 0;
            if (read_u16(is, size) && check_container_size(is, size, serialize_traits::min_wire_bytes<T>()))
            {
                if (size != N)
                {
                    raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                    is.setfail();
                    return is;
                }
                parseStatus(MSG_SERIALIZE_TYPE_ID(container), size);
                for (auto& item : container)
                {
                    if (!begin_element(is))
                        break;
                    read_element(is, item);
                    if (!is.good())
                        break;
                }
            }
        }
        return is;
    }

    // Non-const containers forward to the const overloads above. Without these,
    // a non-const container binds better to the generic write(os, T&, bool)
    // template than to a const overload, and fails its static_assert.
    template <class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::vector<bool, Alloc>& container)
    {
        return write(os, static_cast<const std::vector<bool, Alloc>&>(container));
    }
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::vector<T, Alloc>& container)
    {
        return write(os, static_cast<const std::vector<T, Alloc>&>(container));
    }
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::vector<T*, Alloc>& container)
    {
        return write(os, static_cast<const std::vector<T*, Alloc>&>(container));
    }
    template <class K, class V, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::map<K, V, P, Alloc>& container)
    {
        return write(os, static_cast<const std::map<K, V, P, Alloc>&>(container));
    }
    template <class K, class V, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::map<K, V*, P, Alloc>& container)
    {
        return write(os, static_cast<const std::map<K, V*, P, Alloc>&>(container));
    }
    template <class T, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::set<T, P, Alloc>& container)
    {
        return write(os, static_cast<const std::set<T, P, Alloc>&>(container));
    }
    template <class T, class P, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::set<T*, P, Alloc>& container)
    {
        return write(os, static_cast<const std::set<T*, P, Alloc>&>(container));
    }
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::list<T, Alloc>& container)
    {
        return write(os, static_cast<const std::list<T, Alloc>&>(container));
    }
    template <class T, class Alloc>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::list<T*, Alloc>& container)
    {
        return write(os, static_cast<const std::list<T*, Alloc>&>(container));
    }

    template <class T, size_t N>
    dmq::ByteWriter& write(dmq::ByteWriter& os, std::array<T, N>& container)
    {
        return write(os, static_cast<const std::array<T, N>&>(container));
    }

    typedef void (*ErrorHandler)(ParsingError error, int line, const char* file);
    void setErrorHandler(ErrorHandler error_handler_)
    {
        error_handler = error_handler_;
    }

    ParsingError getLastError() const { return lastError; }
    void clearLastError() { lastError = ParsingError::NONE; }

#if defined(DMQ_NO_RTTI)
    typedef void (*ParseHandler)(dmq::TypeId typeId, size_t size);
#else
    typedef void (*ParseHandler)(const std::type_info& typeId, size_t size);
#endif
    void setParseHandler(ParseHandler parse_handler_)
    {
        parse_handler = parse_handler_;
    }

private:
    /// Write/read one container element (or map key). Strings and nested
    /// containers go to their own overloads (with their type prefix and size);
    /// everything else to write()/read() without a type prefix. A 3-argument
    /// write(os, x, false) on a string or container would pick the generic
    /// template instead, which only handles literals and serialize::I types.
    template <typename C, typename Traits, typename Alloc>
    dmq::ByteWriter& write_element(dmq::ByteWriter& os, const std::basic_string<C, Traits, Alloc>& s)
    {
        return write(os, s);
    }

    template <class T, class Alloc>
    dmq::ByteWriter& write_element(dmq::ByteWriter& os, const std::vector<T, Alloc>& c)
    {
        return write(os, c);
    }

    template <class T, class Alloc>
    dmq::ByteWriter& write_element(dmq::ByteWriter& os, const std::list<T, Alloc>& c)
    {
        return write(os, c);
    }

    template <class T, class P, class Alloc>
    dmq::ByteWriter& write_element(dmq::ByteWriter& os, const std::set<T, P, Alloc>& c)
    {
        return write(os, c);
    }

    template <class K, class V, class P, class Alloc>
    dmq::ByteWriter& write_element(dmq::ByteWriter& os, const std::map<K, V, P, Alloc>& c)
    {
        return write(os, c);
    }

    template <class T, size_t N>
    dmq::ByteWriter& write_element(dmq::ByteWriter& os, const std::array<T, N>& c)
    {
        return write(os, c);
    }

    template <typename T>
    dmq::ByteWriter& write_element(dmq::ByteWriter& os, const T& t_)
    {
        return write(os, t_, false);
    }

    template <typename C, typename Traits, typename Alloc>
    dmq::ByteReader& read_element(dmq::ByteReader& is, std::basic_string<C, Traits, Alloc>& s)
    {
        return read(is, s);
    }

    template <class T, class Alloc>
    dmq::ByteReader& read_element(dmq::ByteReader& is, std::vector<T, Alloc>& c)
    {
        return read(is, c);
    }

    template <class T, class Alloc>
    dmq::ByteReader& read_element(dmq::ByteReader& is, std::list<T, Alloc>& c)
    {
        return read(is, c);
    }

    template <class T, class P, class Alloc>
    dmq::ByteReader& read_element(dmq::ByteReader& is, std::set<T, P, Alloc>& c)
    {
        return read(is, c);
    }

    template <class K, class V, class P, class Alloc>
    dmq::ByteReader& read_element(dmq::ByteReader& is, std::map<K, V, P, Alloc>& c)
    {
        return read(is, c);
    }

    template <class T, size_t N>
    dmq::ByteReader& read_element(dmq::ByteReader& is, std::array<T, N>& c)
    {
        return read(is, c);
    }

    template <typename T>
    dmq::ByteReader& read_element(dmq::ByteReader& is, T& t_)
    {
        return read(is, t_, false);
    }

    /// Read from the byte reader into caller's character buffer.
    /// Wire format is little-endian. On a big-endian host the bytes are reversed
    /// after the read so that multi-byte values are correctly stored in memory.
    /// @param[in] is - byte reader
    /// @param[out] p - buffer to receive the bytes
    /// @param[in] size - number of bytes to read
    /// @param[in] no_swap - true suppresses byte-order reversal (used for char arrays)
    /// @return The byte reader.
    /// Every read after a field's start goes through here, bounded by the end
    /// of the data and of the enclosing object: a field that doesn't fit fails
    /// (STREAM_ERROR when the data ends, INVALID_INPUT when it would run into
    /// the next object). Only a field's start may be past the object's end,
    /// which check_stop_parse() treats as a field an older sender didn't send.
    dmq::ByteReader& read_internal(dmq::ByteReader& is, char* p, uint32_t size, bool no_swap = false)
    {
        if (!is.good())
            return is;

        if (!check_pointer(is, p))
            return is;

        if (size > frame_remaining(is))
        {
            raiseError(size > is.remaining() ? ParsingError::STREAM_ERROR : ParsingError::INVALID_INPUT,
                __LINE__, __FILE__);
            is.setfail();
            return is;
        }

        // Single read for all bytes, then reverse in-place when host is big-endian
        is.read(p, size);
        if (!LE() && !no_swap && size > 1)
            std::reverse(p, p + size);

        return is;
    }

    /// Bytes left before the end of the data or of the object being read
    size_t frame_remaining(const dmq::ByteReader& is) const
    {
        const size_t remaining = is.remaining();
        if (stopParsePosIdx == 0)
            return remaining;
        const size_t stopPos = stopParsePosStack[stopParsePosIdx - 1];
        const size_t pos = is.tellg();
        const size_t inFrame = stopPos > pos ? stopPos - pos : 0;
        return inFrame < remaining ? inFrame : remaining;
    }

    /// A 16-bit size or count that belongs to a field already started
    bool read_u16(dmq::ByteReader& is, uint16_t& value)
    {
        read_internal(is, reinterpret_cast<char*>(&value), sizeof(value));
        return is.good();
    }

    /// A bool on the wire is one byte, 0 or 1; anything else is malformed
    /// (copying it into a bool would be undefined behavior)
    bool read_bool(dmq::ByteReader& is, bool& value)
    {
        uint8_t byte = 0;
        read_internal(is, reinterpret_cast<char*>(&byte), sizeof(byte));
        if (!is.good())
            return false;
        if (byte > 1)
        {
            raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
        value = (byte != 0);
        return true;
    }

    /// Before each element of a container: the container's count promised it,
    /// so the object ending first is malformed, not an older sender (whose
    /// missing fields are whole fields, see check_stop_parse())
    bool begin_element(dmq::ByteReader& is)
    {
        if (!is.good())
            return false;
        if (stopParsePosIdx > 0 && is.tellg() >= stopParsePosStack[stopParsePosIdx - 1])
        {
            raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
        return true;
    }

    /// One element of a pointer container: its null flag, then the object,
    /// allocated with operator new. On failure (or a throw) it is freed;
    /// the caller releases it once its container holds it.
    template <class T>
    bool read_pointer_element(dmq::ByteReader& is, std::unique_ptr<T>& object)
    {
        object.reset();
        bool notNULL = false;
        if (!read_bool(is, notNULL))
            return false;
        if (!notNULL)
            return true;
        // The flag promised an object: the enclosing object ending here is
        // malformed (read(I*) would otherwise skip it as a missing field)
        if (!begin_element(is))
            return false;
        object.reset(new (std::nothrow) T);
        if (!object)
        {
            BAD_ALLOC();
            is.setfail();   // BAD_ALLOC() faults or throws; never reached
            return false;
        }
        read(is, static_cast<I*>(object.get()));
        if (!is.good())
        {
            object.reset();
            return false;
        }
        return true;
    }

    /// Frees a pointer container's objects when a read fails or throws,
    /// unless dismissed (c = nullptr) once the read succeeded
    template <class C>
    struct FreeOnFail
    {
        C* c;
        ~FreeOnFail() { if (c) free_pointers(*c); }
    };

    /// Pops the stop-parse position pushed for an object, even on a throw
    struct StopParseGuard
    {
        serialize& ms;
        ~StopParseGuard() { ms.pop_stop_parse_pos(); }
    };

    template <class C>
    static void free_pointers(C& container)
    {
        for (auto* p : container)
            delete p;
        container.clear();
    }

    template <class K, class V, class P, class Alloc>
    static void free_pointers(std::map<K, V*, P, Alloc>& container)
    {
        for (auto& entry : container)
            delete entry.second;
        container.clear();
    }

    /// The types the generic read()/write() accept: literals of a fixed size,
    /// and classes derived from serialize::I
    template <typename T>
    static constexpr void check_literal_type()
    {
        static_assert(!serialize_traits::is_unsupported_container<std::remove_cv_t<T>>::value, "Unsupported C++ container type");
        static_assert(!std::is_pointer<T>::value,
            "T cannot be a pointer. Use values instead (a container of serialize::I pointers is supported).");
        static_assert(!std::is_array<T>::value,
            "C arrays are not supported: use std::array, or read(is, buf, sizeof(buf)) for a char buffer.");
        static_assert(!std::is_class<T>::value || std::is_base_of<serialize::I, std::remove_cv_t<T>>::value,
            "T must inherit from serialize::I");
        static_assert(!serialize_traits::is_platform_sized<T>::value,
            "long, unsigned long, long double and wchar_t differ in size between platforms: use the <cstdint> fixed-width types.");
    }

    /// Write bytes from caller's buffer to the byte writer.
    /// Wire format is little-endian. On a big-endian host the bytes are reversed
    /// before writing so that multi-byte values appear in little-endian order on the wire.
    /// @param[in] os - byte writer
    /// @param[in] p - bytes to write
    /// @param[in] size - number of bytes to write
    /// @param[in] no_swap - true suppresses byte-order reversal (used for char arrays)
    /// @return The byte writer.
    dmq::ByteWriter& write_internal(dmq::ByteWriter& os, const char* p, uint32_t size, bool no_swap = false)
    {
        if (!check_pointer(os, p))
            return os;

        if (!LE() && !no_swap && size > 1)
        {
            if (size > 8)
            {
                raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
                os.setfail();
                return os;
            }

            // Reverse bytes into a small stack buffer then write in a single call.
            // Primitives are at most 8 bytes (double / int64_t).
            char tmp[8];
            for (uint32_t i = 0; i < size; ++i)
                tmp[i] = p[size - 1 - i];
            os.write(tmp, size);
        }
        else
        {
            os.write(p, size);
        }
        return os;
    }

    // Maximum sizes allowed by parser (DMQ_SERIALIZE_* in DelegateMQConfig.h)
    static constexpr uint16_t MAX_STRING_SIZE = dmq::SERIALIZE_MAX_STRING_SIZE;
    static constexpr uint16_t MAX_CONTAINER_SIZE = dmq::SERIALIZE_MAX_CONTAINER_SIZE;

    // A wstring character is 2 bytes on the wire on every platform (UCS-2)
    static constexpr uint32_t WCHAR_SIZE = 2;

    // LIFO stack used to track stop-parse positions for versioned object reads.
    static constexpr size_t MAX_PARSE_STACK_DEPTH = dmq::SERIALIZE_MAX_NESTING;
    std::array<size_t, MAX_PARSE_STACK_DEPTH> stopParsePosStack{};
    size_t stopParsePosIdx = 0;

    ErrorHandler error_handler = nullptr;
    ParsingError lastError = ParsingError::NONE;
    void raiseError(ParsingError error, int line, const char* file)
    {
        lastError = error;
        if (error_handler)
            error_handler(error, line, file);
    }

    ParseHandler parse_handler = nullptr;
#if defined(DMQ_NO_RTTI)
    void parseStatus(dmq::TypeId typeId, size_t size = 0) const
#else
    void parseStatus(const std::type_info& typeId, size_t size = 0) const
#endif
    {
        if (parse_handler)
            parse_handler(typeId, size);
    }

    void write_type(dmq::ByteWriter& os, Type type_)
    {
        uint8_t type = static_cast<uint8_t>(type_);
        write_internal(os, reinterpret_cast<const char*>(&type), sizeof(type));
    }

    bool read_type(dmq::ByteReader& is, Type type_)
    {
        // Check for the end of the data before attempting the cast
        auto peeked = is.peek();
        if (peeked == dmq::ByteReader::END_OF_DATA)
        {
            raiseError(ParsingError::END_OF_FILE, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
        Type type = static_cast<Type>(peeked);
        if (type == type_)
        {
            uint8_t typeByte = 0;
            read_internal(is, reinterpret_cast<char*>(&typeByte), sizeof(typeByte));
            return is.good();
        }
        else
        {
            raiseError(ParsingError::TYPE_MISMATCH, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
    }

    // A dmq::ByteReader or dmq::ByteWriter
    template <typename Stream>
    bool check_stream(Stream& stream)
    {
        if (!stream.good())
        {
            raiseError(ParsingError::STREAM_ERROR, __LINE__, __FILE__);
            stream.setfail();
        }
        return stream.good();
    }

    // Write-side string length check (dmq::ByteWriter)
    template <typename Stream>
    bool check_slength(Stream& stream, size_t stringSize)
    {
        bool sizeOk = stringSize <= MAX_STRING_SIZE;
        if (!sizeOk)
        {
            raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
            stream.setfail();
        }
        if (stringSize == 0)
            return false;
        return sizeOk;
    }

    // Read-side string length check: also requires enough unread bytes, in the
    // data and in the enclosing object, before s.resize(size) allocates.
    bool check_slength(dmq::ByteReader& is, size_t stringSize, size_t elemBytes = 1)
    {
        bool sizeOk = stringSize <= MAX_STRING_SIZE;
        if (!sizeOk)
        {
            raiseError(ParsingError::STRING_TOO_LONG, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
        if (stringSize == 0)
            return false;
        if (stringSize > frame_remaining(is) / elemBytes)
        {
            // As read_internal(): the end of the data, or of the enclosing object
            raiseError(stringSize > is.remaining() / elemBytes ? ParsingError::STREAM_ERROR
                                                               : ParsingError::INVALID_INPUT, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
        return true;
    }

    // Write-side container size check (dmq::ByteWriter)
    template <typename Stream>
    bool check_container_size(Stream& stream, size_t containerSize)
    {
        bool sizeOk = containerSize <= MAX_CONTAINER_SIZE;
        if (!sizeOk)
        {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            stream.setfail();
        }
        return sizeOk;
    }

    // Read-side container size check: each element takes at least minBytes on
    // the wire (serialize_traits::min_wire_bytes()), so reject a count the rest
    // of the data and of the enclosing object can't hold, before reserve()
    // allocates for it.
    bool check_container_size(dmq::ByteReader& is, size_t containerSize, size_t minBytes)
    {
        bool sizeOk = containerSize <= MAX_CONTAINER_SIZE;
        if (!sizeOk)
        {
            raiseError(ParsingError::CONTAINER_TOO_MANY, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
        if (containerSize > frame_remaining(is) / minBytes)
        {
            // As read_internal(): the end of the data, or of the enclosing object
            raiseError(containerSize > is.remaining() / minBytes ? ParsingError::STREAM_ERROR
                                                                 : ParsingError::INVALID_INPUT, __LINE__, __FILE__);
            is.setfail();
            return false;
        }
        return true;
    }

    // A dmq::ByteReader or dmq::ByteWriter
    template <typename Stream>
    bool check_pointer(Stream& stream, const void* ptr)
    {
        if (!ptr)
        {
            raiseError(ParsingError::INVALID_INPUT, __LINE__, __FILE__);
            stream.setfail();
        }
        return ptr != nullptr;
    }

    // Returns false if the stack is full (nesting too deep) instead of faulting —
    // reachable from remote/untrusted input (deserializing a USER_DEFINED object
    // nested more than MAX_PARSE_STACK_DEPTH levels deep), so a malformed message
    // must fail that one parse, not hard-fault the process. Caller must not call
    // pop_stop_parse_pos() for a push that returned false.
    bool push_stop_parse_pos(size_t stopParsePos)
    {
        if (stopParsePosIdx >= MAX_PARSE_STACK_DEPTH)
            return false;
        stopParsePosStack[stopParsePosIdx++] = stopParsePos;
        return true;
    }

    // Every call site pairs this 1:1 with a push_stop_parse_pos() that returned
    // true, so an empty stack here means internal state corruption, not malformed
    // input — stays a hard fault.
    size_t pop_stop_parse_pos()
    {
        DMQ_ASSERT_TRUE(stopParsePosIdx > 0);
        return stopParsePosStack[--stopParsePosIdx];
    }

    /// At the start of a field: true to skip it, because the reader already
    /// failed (reported once, where it failed) or the enclosing object ends
    /// here (an older sender's smaller object: the field keeps its value).
    bool check_stop_parse(dmq::ByteReader& is)
    {
        if (!is.good())
            return true;
        if (stopParsePosIdx > 0)
        {
            size_t stopParsePos = stopParsePosStack[stopParsePosIdx - 1];
            if (is.tellg() >= stopParsePos)
            {
                return true;
            }
        }
        return false;
    }
};

#endif // MSG_SERIALIZE_H_