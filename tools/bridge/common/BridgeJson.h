// BridgeJson.h
// @see https://github.com/DelegateMQ/DelegateMQ
// Minimal flat-JSON writer and reader for JsonTopics converters (shared by all
// JSON bridges: MQTT, and later WebSocket/Foxglove).
//
// Covers what dashboards and home-automation tools exchange over MQTT: one
// object of string, number and boolean fields, e.g.
//   {"state":"RUNNING","rpm":1500,"active":true}
// Nested objects and arrays are not supported by Reader; use a full JSON
// library (e.g. RapidJSON) in your converter for those.
//
// Numbers are written and parsed in the classic "C" locale regardless of the
// process locale: snprintf/strtod follow setlocale(), so an application (or a
// framework such as Qt) running with e.g. a German locale would otherwise
// write "1,23", which is invalid JSON. Streams imbued with
// std::locale::classic() are locale-independent on every compiler, unlike
// floating-point std::to_chars/from_chars, which older libc++ lacks.

#ifndef BRIDGE_JSON_H
#define BRIDGE_JSON_H

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>
#include <string>
#include <type_traits>

namespace bridgejson {

/// @brief Builds one flat JSON object: Writer().Add("a", 1).Add("b", "x").Str()
class Writer {
public:
    Writer& Add(const char* key, const std::string& value) {
        Key(key);
        Quote(value);
        return *this;
    }
    Writer& Add(const char* key, const char* value) { return Add(key, std::string(value)); }
    Writer& Add(const char* key, bool value) {
        Key(key);
        m_json += value ? "true" : "false";
        return *this;
    }
    /// Any number type (int, unsigned, int64_t, size_t, float, double, ...).
    /// @param decimals Digits after the decimal point; < 0: an integer is
    /// written exactly, a floating-point value with up to 10 significant digits.
    template <typename T, typename std::enable_if<std::is_arithmetic<T>::value
        && !std::is_same<T, bool>::value, int>::type = 0>
    Writer& Add(const char* key, T value, int decimals = -1) {
        if (std::is_integral<T>::value && decimals < 0) {
            Key(key);
            if (std::is_signed<T>::value)
                m_json += std::to_string(static_cast<long long>(value));
            else
                m_json += std::to_string(static_cast<unsigned long long>(value));
            return *this;
        }
        return AddDouble(key, static_cast<double>(value), decimals);
    }
    /// An enum as its number
    template <typename T, typename std::enable_if<std::is_enum<T>::value, int>::type = 0>
    Writer& Add(const char* key, T value, int decimals = -1) {
        return Add(key, static_cast<typename std::underlying_type<T>::type>(value), decimals);
    }

    std::string Str() const { return m_json + "}"; }

private:
    Writer& AddDouble(const char* key, double value, int decimals) {
        Key(key);
        if (!std::isfinite(value)) {
            m_json += "null";       // JSON has no NaN/Inf
            return *this;
        }
        std::ostringstream ss;
        ss.imbue(std::locale::classic());   // always '.', whatever setlocale() says
        if (decimals >= 0)
            ss << std::fixed << std::setprecision(decimals) << value;
        else
            ss << std::setprecision(10) << value;
        m_json += ss.str();
        return *this;
    }
    void Key(const char* key) {
        m_json += m_json.size() > 1 ? "," : "";
        Quote(key);
        m_json += ':';
    }
    /// Length of the valid UTF-8 sequence starting at s[i], or 0 if invalid
    /// (overlong, surrogate, above U+10FFFF or cut short)
    static size_t Utf8Len(const std::string& s, size_t i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len;
        unsigned cp;
        if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; }
        else return 0;
        if (i + len > s.size()) return 0;
        for (size_t k = 1; k < len; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)))
            || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)))
            return 0;
        return len;
    }
    /// JSON must be valid UTF-8: a byte that doesn't start a valid sequence
    /// is written as U+FFFD
    void Quote(const std::string& s) {
        m_json += '"';
        for (size_t i = 0; i < s.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c >= 0x80) {
                const size_t len = Utf8Len(s, i);
                if (len == 0) {
                    m_json += "\xEF\xBF\xBD";
                } else {
                    m_json.append(s, i, len);
                    i += len - 1;
                }
                continue;
            }
            switch (c) {
                case '"':  m_json += "\\\""; break;
                case '\\': m_json += "\\\\"; break;
                case '\n': m_json += "\\n"; break;
                case '\r': m_json += "\\r"; break;
                case '\t': m_json += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", c);
                        m_json += buf;
                    } else {
                        m_json += static_cast<char>(c);
                    }
            }
        }
        m_json += '"';
    }
    std::string m_json = "{";
};

/// @brief Parses one flat JSON object and gives typed access to its fields.
class Reader {
public:
    /// @return false if text isn't a flat JSON object.
    bool Parse(const std::string& text) {
        m_fields.clear();
        m_pos = 0;
        m_text = &text;
        SkipWs();
        if (!Consume('{')) return false;
        SkipWs();
        if (Consume('}')) return AtEnd();
        for (;;) {
            std::string key;
            SkipWs();
            if (!ParseString(key)) return false;
            SkipWs();
            if (!Consume(':')) return false;
            SkipWs();
            Value v;
            if (!ParseValue(v)) return false;
            m_fields[key] = v;
            SkipWs();
            if (Consume(',')) continue;
            if (Consume('}')) return AtEnd();
            return false;
        }
    }

    bool Has(const char* key) const { return m_fields.count(key) != 0; }

    bool GetString(const char* key, std::string& out) const {
        auto it = m_fields.find(key);
        if (it == m_fields.end() || it->second.type != Type::STRING) return false;
        out = it->second.str;
        return true;
    }
    bool GetNumber(const char* key, double& out) const {
        auto it = m_fields.find(key);
        if (it == m_fields.end() || it->second.type != Type::NUMBER) return false;
        out = it->second.num;
        return true;
    }
    bool GetBool(const char* key, bool& out) const {
        auto it = m_fields.find(key);
        if (it == m_fields.end() || it->second.type != Type::BOOL) return false;
        out = it->second.b;
        return true;
    }

private:
    enum class Type { STRING, NUMBER, BOOL, NUL };
    struct Value {
        Type type = Type::NUL;
        std::string str;
        double num = 0;
        bool b = false;
    };

    char Peek() const { return m_pos < m_text->size() ? (*m_text)[m_pos] : '\0'; }
    bool Consume(char c) {
        if (Peek() != c) return false;
        ++m_pos;
        return true;
    }
    void SkipWs() {
        while (m_pos < m_text->size() && (Peek() == ' ' || Peek() == '\t' || Peek() == '\n' || Peek() == '\r'))
            ++m_pos;
    }
    bool AtEnd() {
        SkipWs();
        return m_pos == m_text->size();
    }
    bool Literal(const char* word) {
        size_t n = std::char_traits<char>::length(word);
        if (m_text->compare(m_pos, n, word) != 0) return false;
        m_pos += n;
        return true;
    }
    bool ParseString(std::string& out) {
        if (!Consume('"')) return false;
        out.clear();
        while (m_pos < m_text->size()) {
            char c = (*m_text)[m_pos++];
            if (c == '"') return true;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (m_pos >= m_text->size()) return false;
            char e = (*m_text)[m_pos++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    // Exactly four hex digits; a surrogate pair becomes one
                    // code point. Code point 0 and a lone surrogate are refused: a
                    // NUL would cut the string short in a c_str() comparison.
                    unsigned cp = 0;
                    if (!Hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        unsigned low = 0;
                        if (m_pos + 2 > m_text->size() || (*m_text)[m_pos] != '\\' || (*m_text)[m_pos + 1] != 'u')
                            return false;
                        m_pos += 2;
                        if (!Hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if ((cp >= 0xDC00 && cp <= 0xDFFF) || cp == 0) {
                        return false;
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool Hex4(unsigned& cp) {
        if (m_pos + 4 > m_text->size()) return false;
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            char h = (*m_text)[m_pos++];
            unsigned d;
            if (h >= '0' && h <= '9') d = static_cast<unsigned>(h - '0');
            else if (h >= 'a' && h <= 'f') d = static_cast<unsigned>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') d = static_cast<unsigned>(h - 'A' + 10);
            else return false;
            cp = cp * 16 + d;
        }
        return true;
    }
    static void AppendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool ParseValue(Value& v) {
        char c = Peek();
        if (c == '"') {
            v.type = Type::STRING;
            return ParseString(v.str);
        }
        if (Literal("true")) { v.type = Type::BOOL; v.b = true; return true; }
        if (Literal("false")) { v.type = Type::BOOL; v.b = false; return true; }
        if (Literal("null")) { v.type = Type::NUL; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            // Take the JSON number token, then parse it in the classic locale
            // (strtod would expect ',' as the decimal point under some locales).
            size_t end = m_pos;
            while (end < m_text->size() && std::string("+-.eE0123456789").find((*m_text)[end]) != std::string::npos)
                ++end;
            std::istringstream ss(m_text->substr(m_pos, end - m_pos));
            ss.imbue(std::locale::classic());
            ss >> v.num;
            if (ss.fail() || ss.peek() != std::char_traits<char>::eof()) return false;
            m_pos = end;
            v.type = Type::NUMBER;
            return true;
        }
        return false;   // nested object or array
    }

    std::map<std::string, Value> m_fields;
    const std::string* m_text = nullptr;
    size_t m_pos = 0;
};

} // namespace bridgejson

#endif // BRIDGE_JSON_H
