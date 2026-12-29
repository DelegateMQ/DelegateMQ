#ifndef DMQ_RAPIDJSON_SERIALIZER_H
#define DMQ_RAPIDJSON_SERIALIZER_H

/// @file RapidJsonSerializer.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Serialize callable argument data using RapidJSON for transport
/// to a remote. JSON is text, so endianness doesn't apply.
///
/// The signature takes exactly one argument (the message is one JSON document),
/// whose type provides:
/// @code
///   void Write(rapidjson::PrettyWriter<rapidjson::StringBuffer>& writer, const dmq::ByteWriter& os) const;
///   void Read(rapidjson::Document& doc, dmq::ByteReader& is);
/// @endcode
/// Read() calls `is.setfail()` on a missing or bad member. The parser is
/// iterative, so a deeply nested message can't overflow the stack.
///
/// Errors are reported through the writer/reader flags (and any exception
/// from an argument's Write()/Read() propagates); DelegateRemote reports them
/// as ERR_SERIALIZE / ERR_DESERIALIZE.

#include "delegate-mq/delegate/ISerializer.h"
#include "rapidjson/document.h"
#include "rapidjson/prettywriter.h"
#include "rapidjson/stringbuffer.h"

namespace dmq::serialization::rapidjson {

template <class R>
class Serializer; // Not defined

// Serialize all target function argument data using RapidJSON
template<class RetType, class... Args>
class Serializer<RetType(Args...)> : public dmq::ISerializer<RetType(Args...)>
{
    // Two arguments would write two root values (RAPIDJSON_ASSERT, or an
    // invalid document); none would write nothing, which the receiver rejects
    static_assert(sizeof...(Args) == 1,
        "rapidjson::Serializer takes exactly one argument: put several values in one struct");

public:
    // Write arguments into the buffer, replacing what it held: transports send
    // the whole buffer, so bytes left over from a longer previous message would
    // follow the JSON and fail the receiver's parse.
    virtual dmq::ByteWriter& Write(dmq::ByteWriter& os, const Args&... args) override {
        os.reset();
        ::rapidjson::StringBuffer sb;
        ::rapidjson::PrettyWriter<::rapidjson::StringBuffer> writer(sb);
        (args.Write(writer, os), ...);  // C++17 fold expression to write each argument
        if (writer.IsComplete())
            os.write(sb.GetString(), sb.GetSize());
        else
            os.setfail();
        return os;
    }

    // Read arguments from the received bytes: the rest of them are one JSON
    // document, parsed in place (no copy, no null terminator needed)
    virtual dmq::ByteReader& Read(dmq::ByteReader& is, Args&... args) override {
        const char* data = is.data() + is.tellg();
        const size_t size = is.remaining();
        if (size == 0 || !is.good())
        {
            is.setfail();
            return is;
        }

        // Parse JSON; a parse error fails the reader (ERR_DESERIALIZE)
        ::rapidjson::Document doc;
        // Iterative: the default recursive parser can overflow the stack on
        // deeply nested input ([[[[...)
        doc.Parse<::rapidjson::kParseIterativeFlag>(data, size);
        if (doc.HasParseError())
        {
            is.setfail();
            return is;
        }
        is.skip(size);

        // A const T& argument refers to DelegateRemote's own storage
        (dmq::detail::ReadTarget(args).Read(doc, is), ...);
        return is;
    }
};

} // namespace dmq::serialization::rapidjson


#endif // DMQ_RAPIDJSON_SERIALIZER_H
