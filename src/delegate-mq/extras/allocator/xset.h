#ifndef DMQ_XSET_H
#define DMQ_XSET_H

/// @file xset.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2024.
///
/// @brief xset and xmultiset: std::set and std::multiset that allocate from the fixed-block pool
/// (stl_allocator).

#include "stl_allocator.h"
#include <set>

namespace dmq {
template <typename Key, typename Compare = std::less<Key>, typename Alloc = stl_allocator<Key>>
using xset = std::set<Key, Compare, Alloc>;

template <typename Key, typename Compare = std::less<Key>, typename Alloc = stl_allocator<Key>>
using xmultiset = std::multiset<Key, Compare, Alloc>;

} // namespace dmq


#endif
