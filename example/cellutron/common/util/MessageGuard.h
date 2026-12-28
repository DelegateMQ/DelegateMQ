#ifndef MESSAGE_GUARD_H
#define MESSAGE_GUARD_H

#include "delegate-mq/extras/util/MonotonicGuard.h"
#include "messages/MessageBase.h"

namespace cellutron {

/// @brief Drops out-of-order or stale messages on one topic.
/// @details Accepts a message only if its seq is newer than the last accepted
///          one from the same sender boot. A message with a new boot id (the
///          publisher restarted and counts from 1 again) starts over, so a
///          restarted sender is never ignored.
/// @note NOT thread-safe. Use within a single named thread.
class MessageGuard {
public:
    bool IsNewer(const MessageBase& msg) {
        if (msg.boot != m_boot) {
            m_boot = msg.boot;
            m_guard.Reset();
        }
        return m_guard.IsNewer(msg.seq);
    }

private:
    uint32_t m_boot = 0;
    dmq::util::MonotonicGuard<uint32_t> m_guard;
};

} // namespace cellutron

#endif
