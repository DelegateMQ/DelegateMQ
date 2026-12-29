#ifndef DMQ_STL_ALLOCATOR_H
#define DMQ_STL_ALLOCATOR_H

/// @file stl_allocator.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// @see https://github.com/endurodave/stl_allocator
/// David Lafreniere, 2024.
///
/// @brief STL allocator that takes memory from the xallocator fixed-block pools (xmalloc/xfree); the
/// allocator of xlist, xmap, xset, xqueue and xstring.

#include "xallocator.h"
#include "delegate-mq/delegate/DelegateOpt.h"
#include <cstddef>
#include <memory>       // std::allocator_traits
#include <type_traits>

namespace dmq {

/// Forward declaration for stl_allocator<void>
template <typename T>
class stl_allocator;

/// Specialization for `void`, but we no longer need to define `pointer` and `const_pointer`
template <>
class stl_allocator<void>
{
public:
	typedef void value_type;

	template <class U>
	struct rebind { typedef stl_allocator<U> other; };
};

/// @brief A standalone, stateless allocator over xmalloc()/xfree().
/// @details Not derived from std::allocator<T>: a derived allocator inherits
/// C++23's allocate_at_least(), which std::allocator_traits prefers and which
/// takes memory from ::operator new, memory deallocate() would then hand to
/// xfree(). Construction and destruction use std::allocator_traits' defaults.
/// Faults through BAD_ALLOC() when a pool is full or the size has no pool.
/// @tparam T the element type; its alignment can't exceed dmq::XALLOC_ALIGNMENT
template <typename T>
class stl_allocator
{
public:
	typedef T value_type;
	typedef size_t size_type;
	typedef ptrdiff_t difference_type;
	typedef T* pointer;
	typedef const T* const_pointer;
	typedef T& reference;
	typedef const T& const_reference;

	/// Stateless: any two instances are equal and may free each other's memory
	typedef std::true_type is_always_equal;
	typedef std::true_type propagate_on_container_move_assignment;

	/// Default constructor
	stl_allocator() noexcept {}

	/// Copy constructor
	template <class U>
	stl_allocator(const stl_allocator<U>&) noexcept {}

	/// Rebind struct
	template <class U>
	struct rebind { typedef stl_allocator<U> other; };

	/// The most elements one allocation can hold without overflowing the size
	size_type max_size() const noexcept
	{
		return static_cast<size_type>(-1) / sizeof(T);
	}

	/// Allocate room for n elements from the fixed-block pools
	/// @param[in] n - number of elements
	/// @return the memory; never null (a failure faults through BAD_ALLOC())
	pointer allocate(size_type n, const void* /*hint*/ = nullptr)
	{
		static_assert(alignof(T) <= XALLOC_ALIGNMENT,
			"stl_allocator: T is over-aligned for xallocator blocks (dmq::XALLOC_ALIGNMENT)");
		if (n > max_size())
			BAD_ALLOC();
		void* p = xmalloc(n * sizeof(T));
		if (!p) BAD_ALLOC();
		return static_cast<pointer>(p);
	}

	/// Return memory allocate() gave
	void deallocate(pointer p, size_type /*n*/) noexcept
	{
		xfree(p);
	}
};

/// Comparison operators for compatibility
template <typename T, typename U>
inline bool operator==(const stl_allocator<T>&, const stl_allocator<U>&) noexcept { return true; }

template <typename T, typename U>
inline bool operator!=(const stl_allocator<T>&, const stl_allocator<U>&) noexcept { return false; }

} // namespace dmq

#endif
