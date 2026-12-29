#ifndef DMQ_XALLOCATOR_H
#define DMQ_XALLOCATOR_H

/// @file xallocator.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// @see https://github.com/endurodave/xallocator
/// David Lafreniere, 2024.
///
/// @brief Fixed-block replacements for malloc, free and realloc (xmalloc, xfree, xrealloc), callable
/// from C and C++, and the XALLOCATOR macro that routes a class's new and delete to them.

#ifdef __cplusplus
#include <cstdint>
#include <cstddef>
#include <new>
#include "delegate-mq/delegate/DelegateSelect.h"
#else
#include <stdint.h>
#include <stddef.h>
#endif

#ifdef __cplusplus
/// AUTOMATIC_XALLOCATOR_INIT_DESTROY makes every C++ translation unit call
/// xalloc_init() and xalloc_destroy() automatically, through a static
/// XallocInitDestroy (one byte of RAM, a static constructor and an atexit
/// destructor per translation unit). On by default. An embedded system that
/// never exits can turn it off with DMQ_XALLOCATOR_NO_AUTO_INIT
/// (DelegateMQConfig.h) and call xalloc_init() at startup, before anything
/// allocates (dmq::Init() calls it); see xallocator.cpp for when that is safe.
#if !defined(DMQ_XALLOCATOR_NO_AUTO_INIT)
#define AUTOMATIC_XALLOCATOR_INIT_DESTROY
#endif
#ifdef AUTOMATIC_XALLOCATOR_INIT_DESTROY
/// If a C++ translation unit, create a static instance of XallocInitDestroy. Any C++
/// file including xallocator.h will have the xallocDestroy instance declared first
/// within the translation unit and thus will be constructed first. Destruction 
/// will occur in the reverse order so xallocInitDestroy is called last. This way,
/// any static user objects relying on xallocator will be destroyed first before 
/// xalloc_destroy() is called. 
/// Embedded systems that never exit can remove the XallocInitDestroy class entirely. 
namespace dmq {
class XallocInitDestroy
{
public:
	XallocInitDestroy();
	~XallocInitDestroy();
private:
	// Plain int32_t on every port: static construction and destruction run on
	// one thread, and ++/-- on a std::atomic needs libatomic on Cortex-M0 (no
	// LDREX/STREX), which arm-none-eabi doesn't ship
	static int32_t refCount;
};
} // namespace dmq
static dmq::XallocInitDestroy xallocInitDestroy;
#endif	// AUTOMATIC_XALLOCATOR_INIT_DESTROY
#endif	// __cplusplus

#ifdef __cplusplus
extern "C" {
#endif

#ifdef DMQ_ALLOCATOR_SAFEGUARDS
#define XALLOC_BLOCK_HEADER_SIZE 16
#define XALLOC_BLOCK_FOOTER_SIZE 4
#define XALLOC_MAGIC   0x414C4C4F  // "ALLO"
#define XALLOC_FREED   0xDEADBEEF
#define XALLOC_CANARY  0xAA55AA55
#else
#define XALLOC_BLOCK_HEADER_SIZE (sizeof(void*) > 4 ? 16 : 8)
#define XALLOC_BLOCK_FOOTER_SIZE 0
#endif

/// Forward declaration of Allocator class
#ifdef __cplusplus
namespace dmq {
    class Allocator;
}
#endif

/// This function must be called exactly one time before the operating system
/// threading starts. If using xallocator exclusively in C files within your application
/// code, you must call this function before the OS starts. If using C++, client code
/// does not call xalloc_init. Let XallocInitDestroy() call xalloc_init automatically. 
/// Embedded systems that never exit can call xalloc_init() manually at startup
/// and eliminate XallocInitDestroy usage. When the system is still single threaded at 
/// startup, the xallocator API does not need mutex protection.
void xalloc_init();

/// This function must be called once when the application exits.  Never call xalloc_destroy() 
/// manually except if using xallocator in a C-only application. If using xallocator 
/// exclusively in C files within your application code, you must call this function before 
/// the program exits. If using C++, ~XallocInitDestroy() must call xalloc_destroy automatically.
/// Embedded systems that never exit need not call this function at all. 
void xalloc_destroy();

/// Get an Allocator instance based upon the client's requested block size.
/// @param[in] size - the client's requested block size.
/// @return An Allocator instance that handles blocks of the requested size.
#ifdef __cplusplus
dmq::Allocator* xallocator_get_allocator(size_t size);
#endif

/// Allocate a block of memory
/// @param[in] size - the size of the block to allocate. 
void *xmalloc(size_t size);

/// Frees a previously xalloc allocated block
/// @param[in] ptr - a pointer to a previously allocated memory using xalloc.
void xfree(void* ptr);

/// Reallocates an existing xalloc block to a new size
/// @param[in] ptr - a pointer to a previously allocated memory using xalloc.
/// @param[in] size - the size of the new block
void *xrealloc(void *ptr, size_t size);	

/// Output allocator statistics to the standard output
void xalloc_stats();

/// One block size's usage (xalloc_get_pool_stats()).
typedef struct
{
    uint32_t blockSize;     ///< Bytes per block
    uint32_t blocksInUse;   ///< Blocks allocated now
    uint32_t peakBlocks;    ///< Most blocks in use at once since startup. Heap-backed:
                            ///< the blocks created so far, which may slightly exceed
                            ///< the true peak when threads allocate at once (never below it)
    uint32_t capacity;      ///< The pool's blocks (DMQ_XALLOC_POOL_<size>); 0 when
                            ///< blocks come from the heap (no fixed limit)
} XallocPoolStats;

/// Usage of each configured (static pools) or used-so-far (heap-backed) block
/// size, smallest first, including ones with nothing in use now: how close each
/// pool is to full. With static pools (DMQ_XALLOCATOR_STATIC_POOLS), a pool whose
/// peakBlocks reaches capacity faults on the next allocation, so a deployed
/// node can report its headroom (NodeReporter does, to dmq-monitor). Cheap:
/// copies counters under the allocator's lock.
/// @param[out] stats room for maxPools entries; dmq::XALLOC_MAX_POOLS
/// (DelegateOpt.h) holds every pool
/// @param[in] maxPools the number of entries stats has room for
/// @return the number of entries filled
size_t xalloc_get_pool_stats(XallocPoolStats* stats, size_t maxPools);

/// Print (printf), for each block size used so far, the most blocks in use at
/// once, as DelegateMQConfig.h lines for static pools:
/// @code
///   #define DMQ_XALLOCATOR_STATIC_POOLS
///   #define DMQ_XALLOC_POOL_64     12
/// @endcode
/// Run the application under its heaviest load, call this, then add headroom
/// to the numbers and build with them: every block then comes from static
/// memory, and the heap is never used. A full pool faults.
void xalloc_print_pool_config();

#ifdef __cplusplus
}

namespace dmq {
/// The alignment every xmalloc() block is guaranteed: the block header size,
/// or the pools' and the heap's base alignment if smaller (the larger of
/// alignof(std::max_align_t) and ::operator new's, as
/// dmq::ALLOCATOR_POOL_ALIGNMENT in Allocator.h). 8 on 32-bit targets, 16 on
/// 64-bit ones. A type that needs more (alignas(32), AVX vectors) can't use the
/// fixed-block allocator: xnew, stl_allocator and XALLOCATOR reject it at
/// compile time.
inline constexpr size_t XALLOC_ALIGNMENT =
    (static_cast<size_t>(XALLOC_BLOCK_HEADER_SIZE) <
        ((alignof(std::max_align_t) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) ? alignof(std::max_align_t) : __STDCPP_DEFAULT_NEW_ALIGNMENT__)) ?
    static_cast<size_t>(XALLOC_BLOCK_HEADER_SIZE) :
    ((alignof(std::max_align_t) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) ? alignof(std::max_align_t) : __STDCPP_DEFAULT_NEW_ALIGNMENT__);
} // namespace dmq

namespace dmq::detail {
/// Initialize xallocator pools (if static) and its internal mutex.
/// Called by dmq::Init(); must run after RTOS kernel init.
void InitXallocator();
} // namespace dmq::detail

#ifdef DMQ_ALLOCATOR
    // Macro to overload new/delete with xalloc/xfree. Add macro to any class to enable
    // fixed-block memory allocation. Add to a base class provides fixed-block memory
    // for the base and all derived classes.
    //
    // While std::make_shared is usually recommended for standard C++, in a fixed-block
    // memory architecture, explicit 'new' is required to trigger the overloaded operator.
    //
    // Example:
    //   class MyMsg {
    //       XALLOCATOR
    //   };
    //
    //   // BAD: Allocates global memory (Bypasses XALLOCATOR)
    //   auto msg = std::make_shared<MyMsg>();
    //
    //   // GOOD: Allocates fixed-block memory (Uses XALLOCATOR)
    //   std::shared_ptr<MyMsg> msg(new MyMsg());
    //
    // An over-aligned class (alignas() above dmq::XALLOC_ALIGNMENT) fails to
    // compile: C++17 picks the aligned operator new for it, which is deleted
    // here, instead of silently using the unaligned one.
    //
    // Outside the extern "C" block above: DelegateOpt.h (BAD_ALLOC()) holds C++
    // templates.
    #include "delegate-mq/delegate/DelegateOpt.h"
    #define XALLOCATOR \
        public: \
            void* operator new(size_t size) { \
                void* p = xmalloc(size); \
                if (!p) BAD_ALLOC(); \
                return p; \
            } \
            void* operator new(size_t /*size*/, void* mem) noexcept { \
                return mem; \
            } \
            /* noexcept: only a non-throwing allocation function may return */ \
            /* null. Without it the compiler may drop new(std::nothrow)'s */ \
            /* null check and construct at address 0 when a pool is full. */ \
            void* operator new(size_t size, const std::nothrow_t& /*nt*/) noexcept { \
                return xmalloc(size); \
            } \
            void* operator new[](size_t size) { \
                void* p = xmalloc(size); \
                if (!p) BAD_ALLOC(); \
                return p; \
            } \
            void operator delete(void* pObject) { \
                xfree(pObject); \
            } \
            void operator delete(void* pObject, const std::nothrow_t& /*nt*/) noexcept { \
                xfree(pObject); \
            } \
            void operator delete[](void* pData) { \
                xfree(pData); \
            } \
            void* operator new(size_t, std::align_val_t) = delete; \
            void* operator new[](size_t, std::align_val_t) = delete; \
            void* operator new(size_t, std::align_val_t, const std::nothrow_t&) noexcept = delete; \
            void* operator new[](size_t, std::align_val_t, const std::nothrow_t&) noexcept = delete;
#endif  // DMQ_ALLOCATOR
#endif  // __cplusplus

#endif
