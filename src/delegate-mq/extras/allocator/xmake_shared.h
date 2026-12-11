#ifndef DMQ_XMAKE_SHARED_H
#define DMQ_XMAKE_SHARED_H

/// @file xmake_shared.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief xmake_shared: std::make_shared with the object and its control block from the fixed-block
/// pool.

#include "stl_allocator.h"
#include <memory>
#include <utility>

/// @brief Create a shared_ptr with both the object and control block allocated 
///        from the fixed-block pool.
namespace dmq {
    template <typename T, typename... Args>
    inline std::shared_ptr<T> xmake_shared(Args&&... args)
    {
        return std::allocate_shared<T>(stl_allocator<T>(), std::forward<Args>(args)...);
    }
}

#endif // DMQ_XMAKE_SHARED_H
