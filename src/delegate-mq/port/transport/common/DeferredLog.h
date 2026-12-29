#ifndef DMQ_TRANSPORT_DEFERRED_LOG_H
#define DMQ_TRANSPORT_DEFERRED_LOG_H

/// @file DeferredLog.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Log lines and an ACK failure report a transport records under its
/// locks and emits once they are released.
///
/// A log handler or error handler may lock, dispatch or call back into the
/// transport (Close() from an error handler), so a transport never logs or
/// reports while holding its own locks. Declare a DeferredLog before the lock
/// guards: locals are destroyed in reverse order, so its destructor runs after
/// the guards have unlocked, and emits what was recorded.
///
/// @code
/// int Receive(...) {
///     DeferredLog log("MyTransport");                // first: destroyed last
///     const std::lock_guard<std::mutex> lock(m_mutex);
///     if (bad) { log.Err("bad header (%d)", n); return -1; }
///     ...
/// }   // lock released, then the line is logged
/// @endcode
///
/// No heap: the lines are fixed-size char buffers (a longer line is cut short).
///
/// A log or error handler that throws (a desktop build with exceptions) makes
/// the destructor throw, so the exception leaves the transport's call as it
/// would have from a direct DMQ_LOG_* call.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#if defined(__GNUC__) || defined(__clang__)
    #define DMQ_DEFERRED_LOG_FORMAT __attribute__((format(__printf__, 2, 3)))
    #define DMQ_DEFERRED_LOG_VFORMAT __attribute__((format(__printf__, 3, 0)))
#else
    #define DMQ_DEFERRED_LOG_FORMAT
    #define DMQ_DEFERRED_LOG_VFORMAT
#endif

namespace dmq::transport {

/// @brief Records up to MaxLines log lines (later ones are counted, not kept)
/// and one ACK failure, and emits them when destroyed.
template <size_t MaxLines = 3, size_t LineLen = 120>
class DeferredLog
{
    static_assert(MaxLines > 0 && LineLen > 1, "DeferredLog needs room for a line");

public:
    /// @param[in] tag the log tag and the error report's name; must outlive this object
    explicit DeferredLog(const char* tag) : m_tag(tag) {}

    /// Emits what is left. noexcept(false): a throwing handler's exception propagates.
    ~DeferredLog() noexcept(false) { Emit(); }

    DeferredLog(const DeferredLog&) = delete;
    DeferredLog& operator=(const DeferredLog&) = delete;

    DMQ_DEFERRED_LOG_FORMAT void Err(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        Add(LEVEL_ERR, fmt, args);
        va_end(args);
    }

    DMQ_DEFERRED_LOG_FORMAT void Wrn(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        Add(LEVEL_WRN, fmt, args);
        va_end(args);
    }

    DMQ_DEFERRED_LOG_FORMAT void Inf(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        Add(LEVEL_INF, fmt, args);
        va_end(args);
    }

    /// Report TRANSPORT_ERR_ACK_FAILED (ReportAckFailed()) once the locks are released.
    void AckFailed(uint16_t seqNum, int result)
    {
        m_ackFailed = true;
        m_ackSeq = seqNum;
        m_ackResult = result;
    }

    /// Emit what was recorded now (the destructor then emits nothing more).
    void Emit()
    {
        for (size_t i = 0; i < m_count; ++i) {
            if (m_level[i] == LEVEL_ERR) { DMQ_LOG_ERR(m_tag, "%s", m_text[i]); }
            else if (m_level[i] == LEVEL_WRN) { DMQ_LOG_WRN(m_tag, "%s", m_text[i]); }
            else { DMQ_LOG_INF(m_tag, "%s", m_text[i]); }
        }
        if (m_lost > 0) {
            DMQ_LOG_WRN(m_tag, "%u more log lines dropped", static_cast<unsigned>(m_lost));
        }
        m_count = 0;
        m_lost = 0;
        if (m_ackFailed) {
            m_ackFailed = false;
            ReportAckFailed(m_ackSeq, m_ackResult, m_tag);
        }
    }

private:
    enum : uint8_t { LEVEL_INF, LEVEL_WRN, LEVEL_ERR };

    DMQ_DEFERRED_LOG_VFORMAT void Add(uint8_t level, const char* fmt, va_list args)
    {
        if (m_count >= MaxLines) {
            ++m_lost;
            return;
        }
        // Cut short if longer; an encoding error leaves an empty line
        if (std::vsnprintf(m_text[m_count], LineLen, fmt, args) < 0)
            m_text[m_count][0] = '\0';
        m_level[m_count] = level;
        ++m_count;
    }

    const char* m_tag;
    char m_text[MaxLines][LineLen];
    uint8_t m_level[MaxLines] = {};
    size_t m_count = 0;
    size_t m_lost = 0;
    bool m_ackFailed = false;
    uint16_t m_ackSeq = 0;
    int m_ackResult = 0;
};

} // namespace dmq::transport

#undef DMQ_DEFERRED_LOG_FORMAT
#undef DMQ_DEFERRED_LOG_VFORMAT

#endif // DMQ_TRANSPORT_DEFERRED_LOG_H
