#ifndef MESSAGE_BASE_H
#define MESSAGE_BASE_H

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>

namespace cellutron {

/// @brief Base class for all Cellutron messages.
/// @details Stamps every message with the sender's boot id and a process-local
///          monotonic uint32_t sequence number at construction time. Receivers
///          hold a MessageGuard (util/MessageGuard.h) and call
///          guard.IsNewer(msg) to silently discard stale or reordered arrivals.
///
///          The primary scenario this guards against is the DataBus LVC rewind:
///          when a subscriber connects to a Last Value Cache topic, it may receive
///          a fresh live value followed by an older cached value delivered slightly
///          late. IsNewer() detects and drops the stale cached value automatically.
///
/// @note The counter is per-process and not synchronized across CPUs, so it is
///       only meaningful for single-publisher-per-topic scenarios. A restarted
///       publisher counts from 1 again; its new boot id tells MessageGuard to
///       start over, so its messages aren't dropped as stale.
struct MessageBase : public serialize::I
{
    XALLOCATOR
    uint32_t boot = 0;
    uint32_t seq = 0;

    MessageBase() : boot(BootId()), seq(NextSeq()) {}

    virtual dmq::ByteReader& read(serialize& ms, dmq::ByteReader& is) override {
        ms.read(is, boot);
        return ms.read(is, seq);
    }

    virtual dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override {
        ms.write(os, boot);
        return ms.write(os, seq);
    }

private:
    static uint32_t NextSeq() {
        static std::atomic<uint32_t> s_seq{1};
        return s_seq.fetch_add(1, std::memory_order_relaxed);
    }

    /// Identifies this run of the process: the wall clock at the first message.
    /// Each node runs on a PC here; on hardware, use a hardware random number
    /// or a boot counter kept in flash.
    static uint32_t BootId() {
        static const uint32_t s_boot = [] {
            const auto t = static_cast<uint64_t>(
                std::chrono::system_clock::now().time_since_epoch().count());
            const auto id = static_cast<uint32_t>(t ^ (t >> 32));
            return id != 0 ? id : 1u;
        }();
        return s_boot;
    }
};

} // namespace cellutron

#endif
