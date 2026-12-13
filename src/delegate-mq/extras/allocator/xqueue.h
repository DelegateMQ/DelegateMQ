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
template <typename T, typename Alloc = stl_allocator<T>>
using xqueue = std::queue<T, std::deque<T, Alloc>>;

} // namespace dmq


#endif

