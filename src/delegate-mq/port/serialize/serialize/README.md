# MessageSerialize

A robust, header-only C++ binary serialization library designed for DelegateMQ. It provides a simple yet powerful framework for marshaling C++ objects, primitives, and STL containers into a byte buffer (`dmq::ByteWriter`) and back (`dmq::ByteReader`). The standalone [MessageSerialize](https://github.com/endurodave/MessageSerialize) library works on `std::` streams; this copy uses DelegateMQ's byte buffers, so it needs no iostreams.

## Features

- **Header-Only**: No external dependencies beyond the C++ Standard Library.
- **Endianness Aware**: Uses a little-endian wire format. Automatically handles byte-swapping on big-endian hosts.
- **STL Support**: Native support for `std::vector`, `std::array`, `std::list`, `std::map`, `std::set`, `std::string`, and `std::wstring`, including nested containers (e.g. `std::vector<std::vector<int>>`, `std::map<std::string, std::list<int>>`).
- **Custom Allocators**: Fully compatible with custom allocators, including DelegateMQ's `xstring`, `xlist`, `xmap` and `xset`. Declare message fields with these types and `DMQ_ALLOCATOR` switches them between the fixed-block allocator and the heap, with no serializer changes.
- **Versioning**: Supports forward and backward compatibility for user-defined objects.
- **Type Safety**: Uses compile-time checks to ensure only supported types are serialized (see [Supported Types](#supported-types)).
- **Pointer Support**: Supports serializing containers of pointers with automatic memory allocation during deserialization.

## Buffers

- **Writing**: `write()` appends to a `dmq::ByteWriter`. It backfills each user-defined object's size with `seekp()`, which a `ByteWriter` always supports. The writer grows up to `DMQ_MAX_MESSAGE_SIZE`; a write past it fails the writer (`fail()`, `overflowed()`).
- **Reading**: `read()` reads from a `dmq::ByteReader`, a view of received bytes that doesn't copy them. Reading past the end fails the reader. Check `good()` after reading.

## Malformed Input

`read()` treats received bytes as untrusted: a truncated, corrupt or hostile message fails the reader (`fail()`) and never leaves uninitialized values behind.

- Every read is bounded by the end of the data and by the end of the `serialize::I` object it is in. A field that would run past either fails (`STREAM_ERROR` at the end of the data, `INVALID_INPUT` at an object's end) instead of reading the next object's bytes.
- A string or container count is checked against the bytes that remain, at the smallest size an element can take, before anything is allocated for it (the same two errors).
- A container whose object ends before its count is reached, an object size smaller than its 2-byte size field, a `bool` byte other than 0 or 1, and a repeated key in a map of pointers fail with `INVALID_INPUT`.
- A failed read of a pointer container deletes the objects it allocated (also when an exception is thrown), and a failed container read leaves the container empty; a `std::array` keeps the elements read before the failure.
- The first failure is reported once (`getLastError()`, the error handler); later reads on the failed reader return without another report.

Only a whole field may be missing at the end of an object: that is how an older sender's smaller object is read (see [Versioning](#versioning--compatibility)).

## Limits

Set in `DelegateMQConfig.h` (defaults in `DelegateMQConfig_Default.h`). They apply on write and on read, so a received message can't make the receiver allocate more than this. Exceeding one fails the write or read (the writer or reader reports `fail()`) with the error shown.

| Setting | Default | Limits | Error |
|---|---|---|---|
| `DMQ_SERIALIZE_MAX_STRING_SIZE` | 1024 | String length in characters (bytes for a `std::string`, 2-byte characters for a `std::wstring`), not counting a terminator (none is sent); at most 65535, and at least 32 in a build with the DataBus (its diagnostic packets) | `STRING_TOO_LONG` |
| `DMQ_SERIALIZE_MAX_CONTAINER_SIZE` | 64 | Elements in a vector, list, set or map; at most 65535 | `CONTAINER_TOO_MANY` |
| `DMQ_SERIALIZE_MAX_NESTING` | 5 | Depth of `serialize::I` objects nested inside each other, checked on read | `NESTING_TOO_DEEP` |

## Supported Types

- **Literals**: the fixed-width integers (`int32_t`, `uint64_t`, ...), `char`, `bool` (one byte, 0 or 1), `float`, `double` and enums. `long`, `unsigned long`, `long double` and `wchar_t` fail to compile: their size differs between platforms (`long` is 4 bytes on Windows and 32-bit ARM, 8 on 64-bit Linux) and isn't on the wire, so a mixed pair of nodes would misread every field after one. `long` is allowed where it is the platform's `int32_t` or `int64_t`. `size_t` can't be told apart from those types: use `uint32_t` or `uint64_t` for a field that holds one.
- **C arrays** (`int a[4]`, `MyData a[2]`) fail to compile: use `std::array`. A `char` buffer is read with `read(is, buf, sizeof(buf))` and written with `write(os, buf)`, as a string.
- **Strings**: `std::string`, `xstring`, `std::wstring` (two bytes per character on the wire: writing a character above U+FFFF, possible where `wchar_t` is 4 bytes, fails with `INVALID_INPUT`), `char*`.
- **Containers**: `std::vector`, `std::array`, `std::list`, `std::map`, `std::set` and their `x` versions, by value or (except `std::array`) by pointer to a `serialize::I` type. `std::vector<bool>` writes each element with its own type tag (2 bytes), unlike every other container, so it can't be read as a `std::array<bool, N>`. Other standard containers (`std::deque`, `std::unordered_map`, `std::multimap`, ...) fail to compile; define `DMQ_SERIALIZE_NO_CONTAINER_CHECK` to skip that check and the headers it includes.
- **User-defined types** that inherit from `serialize::I`.

## Basic Usage

### Serializing Primitives

```cpp
#include "delegate-mq/port/serialize/serialize/msg_serialize.h"

serialize ms;
int value = 123;
dmq::ByteWriter os;

// Write into the byte buffer
ms.write(os, value);

// Read back from it
int outValue;
dmq::ByteReader is(os);
ms.read(is, outValue);
```

### Custom Serializable Objects

User-defined types must inherit from `serialize::I` and implement the `read()` and `write()` methods.

```cpp
struct MyData : public serialize::I {
    int id = 0;
    std::string name;

    // Serialize object into the byte buffer
    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override {
        ms.write(os, id);
        ms.write(os, name);
        return os;
    }

    // Deserialize object from the received bytes
    dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override {
        ms.read(is, id);
        ms.read(is, name);
        return is;
    }
};
```

### STL Containers and Custom Allocators

The library handles standard containers and those using custom allocators (like fixed-block pools) automatically.

```cpp
dmq::xlist<int> myList = {1, 2, 3};
dmq::ByteWriter os;
serialize ms;

ms.write(os, myList);

dmq::xlist<int> outList;
dmq::ByteReader is(os);
ms.read(is, outList);
```

### Choosing Containers on Embedded Targets

What a message type's fields allocate matters more on an MCU than how they're serialized. With `DMQ_ALLOCATOR`, memory comes from fixed-block pools, one pool per power-of-two block size, and blocks are kept for reuse rather than returned to the heap.

| Field type | Allocation | Embedded use |
|---|---|---|
| `std::array<T, N>`, `char[N]` | None | **Best.** Fixed size, no heap and no pool. |
| `xlist`, `xmap`, `xset` | One same-size node per element, from one fixed-block pool | **Good.** Freed nodes are reused exactly. |
| `xstring` | One block sized to the string, from a fixed-block pool | **Good**, bounded by `DMQ_SERIALIZE_MAX_STRING_SIZE`. |
| `std::vector` | One contiguous block that is reallocated larger as it grows | **Host-side only.** Each growth step needs a new, larger block size, so a vector touches several pools and each keeps its blocks. In static-pool mode the largest block is 16384 bytes. |

- On the MCU, declare message fields with `std::array`, `xlist`/`xmap`/`xset` and `xstring`. On desktop or gateway nodes, `std::vector` is fine.
- `std::array<T, N>` deliberately uses the vector type marker rather than a separate array type, so its bytes match a vector's (marker, count, elements) and one node can use `std::vector<T>` while the other uses `std::array<T, N>` for the same field. The count on the wire catches a mismatch: reading into a `std::array` fails with `INVALID_INPUT` unless exactly `N` elements arrive, and a list, set or map fails with `TYPE_MISMATCH`. As with vectors, the marker identifies the container kind, not the element type.
- Reading into a `std::vector` reserves the received count first, so it makes one allocation of the final size rather than regrowing per element.

## Advanced Features

### Versioning & Compatibility

When serializing objects derived from `serialize::I`, the library records the object size in the buffer.
- **Forward Compatibility**: If a receiver gets a newer (larger) version of an object, it reads what it knows and safely skips the remaining bytes.
- **Backward Compatibility**: If a receiver gets an older (smaller) version, it reads the available data and leaves the remaining members at their default values.

### Pointer Containers

When serializing `std::vector<T*>`, `std::list<T*>`, `std::set<T*>` or `std::map<K, V*>`, the library:
1.  Writes a boolean flag for each element indicating if it's null.
2.  For non-null elements, it serializes the pointed-to object.
3.  During deserialization, it calls `new T` to recreate the objects (`BAD_ALLOC()` if that fails). If the read fails part way, it deletes the objects it created and leaves the container empty.

*Note: The caller is responsible for managing the memory of objects created during pointer container deserialization.*
