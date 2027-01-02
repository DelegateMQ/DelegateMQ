#ifndef DMQ_DUPLICATE_FILTER_H
#define DMQ_DUPLICATE_FILTER_H

/// @file DuplicateFilter.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief DuplicateFilter: recognizes a retried message whose original already
/// arrived, by its sender's node ID, remote ID and sequence number
/// (docs/WIRE-PROTOCOL.md §4.3).

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/IDispatcher.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace dmq::util {

/// @brief Receive-side duplicate filter, keyed on (sender node ID, remote ID).
/// @details A retry reuses its original sequence number, so a number heard
/// recently from the same sender on the same remote ID is a duplicate. Sequence
/// numbers are per sender, so a history is kept per (node ID, remote ID);
/// senders that leave their node ID unset (0) share one history per remote ID.
/// An entry expires after the expiry window, which covers the sender's whole
/// retry window: an older match is a restarted sender reusing the number, not
/// a retry.
///
/// DataBus `Participant`, `RemoteDispatcher` and the interop DLL use it. An
/// application that runs its own receive loop for a plain remote delegate or
/// `RemoteChannel` can call Check() before it invokes the endpoint.
///
/// @note Not thread-safe: the owner serializes calls.
/// @note Each history holds the last dmq::SEQ_HISTORY_SIZE (DMQ_SEQ_HISTORY_SIZE,
/// default 8) numbers, so a retry is caught only if fewer than that many newer
/// messages on the same ID arrived since the original. With the default 2 s
/// ACK timeout that is about 4 msg/s per ID; raise DMQ_SEQ_HISTORY_SIZE to at
/// least (msg/s per ID x ACK timeout) for reliable IDs faster than that.
/// @note At most dmq::SEQ_HISTORY_MAX_KEYS (DMQ_SEQ_HISTORY_MAX_KEYS, default
/// 64) histories are kept. When the table is full, the one heard from least
/// recently makes room; Check() sets Result::evicted if that one was still
/// inside the expiry window, since a retry on it can now be delivered twice.
/// The caller reports it.
/// @note RAM: a history is allocated for each sender and remote ID heard. At
/// the default size it is 104 bytes plus a map node on a 32-bit MCU, which with
/// DMQ_ALLOCATOR takes a 256-byte block: up to 16 KB for 64 of them. With
/// DMQ_XALLOCATOR_STATIC_POOLS, size DMQ_XALLOC_POOL_256 for the histories in
/// use, lower DMQ_SEQ_HISTORY_MAX_KEYS, or turn the filter off.
/// @note Keep `expiry < 65536 / (per-sender msg/s)` so a high-rate sender's
/// 16-bit numbers don't wrap within the window (a wrapped number would be
/// taken for a duplicate).
class DuplicateFilter {
public:
    /// @brief What Check() found.
    struct Result {
        bool duplicate = false;     ///< Seen within the window: don't deliver it
        bool evicted = false;       ///< A live history was dropped to make room (report it)
    };

    /// @param[in] expiry How long a sequence number is remembered. Zero turns
    /// the filter off: nothing is a duplicate, and nothing is recorded or
    /// allocated.
    explicit DuplicateFilter(dmq::Duration expiry = dmq::SEQ_HISTORY_EXPIRY) : m_expiry(expiry) {}

    /// @brief Sets how long a sequence number is remembered (zero: off).
    void SetExpiry(dmq::Duration expiry) noexcept { m_expiry = expiry; }
    dmq::Duration GetExpiry() const noexcept { return m_expiry; }

    /// @brief Checks one received message and records it if it is new.
    /// @param[in] nodeId The header's sender node ID.
    /// @param[in] id The header's remote ID.
    /// @param[in] seq The header's sequence number.
    /// @param[in] now The receive time (dmq::Clock::now()).
    Result Check(uint8_t nodeId, dmq::DelegateRemoteId id, uint16_t seq, dmq::TimePoint now) {
        Result result;
        if (m_expiry <= dmq::Duration::zero())
            return result;      // off: no history, so no allocation
        SeqHistory& history = HistoryFor(Key(nodeId, id), now, result.evicted);
        result.duplicate = history.IsDuplicate(seq, now, m_expiry);
        return result;
    }

    /// @brief Forgets every history.
    void Clear() { m_history.clear(); }

private:
    static uint32_t Key(uint8_t nodeId, dmq::DelegateRemoteId id) {
        return (static_cast<uint32_t>(nodeId) << 16) | id;
    }

    struct SeqHistory {
        static constexpr size_t SIZE = dmq::SEQ_HISTORY_SIZE;
        std::array<uint16_t, SIZE> buffer{};
        std::array<dmq::TimePoint, SIZE> received{};
        std::array<bool, SIZE> valid{};
        size_t head = 0;
        dmq::TimePoint lastHeard{};             // the newest message, duplicate or not

        bool IsDuplicate(uint16_t seq, dmq::TimePoint now, dmq::Duration expiry) {
            lastHeard = now;
            for (size_t i = 0; i < SIZE; ++i) {
                if (valid[i] && buffer[i] == seq) {
                    if (now - received[i] < expiry)
                        return true;
                    // Expired: a new message reusing the number. Recorded at
                    // the head below, as the newest entry (refreshed in place it
                    // would keep its old position and be evicted first, and a
                    // retry of this message would pass); one slot per number.
                    valid[i] = false;
                    break;
                }
            }
            buffer[head] = seq;
            received[head] = now;
            valid[head] = true;
            head = (head + 1) % SIZE;
            return false;
        }
    };

    /// The history for `key`, added if new. The node ID comes from the network,
    /// so without a cap a sender varying it would grow the table with every
    /// message. When full, the least recently heard entry makes room; if it was
    /// heard within the expiry window, `evicted` is set.
    SeqHistory& HistoryFor(uint32_t key, dmq::TimePoint now, bool& evicted) {
        auto found = m_history.find(key);
        if (found != m_history.end())
            return found->second;
        if (m_history.size() >= dmq::SEQ_HISTORY_MAX_KEYS) {
            auto oldest = m_history.begin();
            for (auto it = m_history.begin(); it != m_history.end(); ++it) {
                if (it->second.lastHeard < oldest->second.lastHeard)
                    oldest = it;
            }
            // An expired one holds nothing a retry could still match
            if (now - oldest->second.lastHeard < m_expiry)
                evicted = true;
            m_history.erase(oldest);
        }
        return m_history[key];
    }

    dmq::Duration m_expiry;
    dmq::xmap<uint32_t, SeqHistory> m_history;
};

} // namespace dmq::util

#endif // DMQ_DUPLICATE_FILTER_H
