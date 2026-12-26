#ifndef DMQ_XQUEUE_H
#define DMQ_XQUEUE_H

/// @file xqueue.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2024.
///
/// @brief xqueue: std::queue over a std::deque that allocates from the fixed-block pool
/// (stl_allocator).

#include "stl_allocator.h"
#include <queue>
#include <deque>

namespace dmq {
/// @tparam T element type
/// @tparam Container the underlying container, as std::queue's: the same
/// parameter as the std::queue fallback without DMQ_ALLOCATOR (DelegateOpt.h)
template <typename T, typename Container = std::deque<T, stl_allocator<T>>>
using xqueue = std::queue<T, Container>;

} // namespace dmq


#endif
