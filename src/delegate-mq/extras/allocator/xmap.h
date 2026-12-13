#ifndef DMQ_XMAP_H
#define DMQ_XMAP_H

/// @file xmap.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2024.
///
/// @brief xmap and xmultimap: std::map and std::multimap that allocate from the fixed-block pool
/// (stl_allocator).

#include "stl_allocator.h"
#include <map>

namespace dmq {
template <typename Key, typename Value, typename Alloc = stl_allocator<std::pair<const Key, Value>>>
using xmap = std::map<Key, Value, std::less<Key>, Alloc>;

template <typename Key, typename Value, typename Alloc = stl_allocator<std::pair<const Key, Value>>>
using xmultimap = std::multimap<Key, Value, std::less<Key>, Alloc>;

} // namespace dmq


#endif

