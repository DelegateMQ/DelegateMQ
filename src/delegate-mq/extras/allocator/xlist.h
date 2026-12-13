#ifndef DMQ_XLIST_H
#define DMQ_XLIST_H

/// @file xlist.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2024.
///
/// @brief xlist: std::list that allocates from the fixed-block pool (stl_allocator).

#include "stl_allocator.h"
#include <list>

namespace dmq {
    template <typename T, typename Alloc = stl_allocator<T>>
    using xlist = std::list<T, Alloc>;
}


#endif
	
