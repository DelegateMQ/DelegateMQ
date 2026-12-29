#ifndef DMQ_ALLOCATOR_H
#define DMQ_ALLOCATOR_H

/// @file Allocator.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// @see https://github.com/endurodave/Allocator
/// David Lafreniere, 2024.
///
/// @brief Fixed-block memory allocator: blocks of one size from a static pool or the heap, allocated
/// and freed in constant time with no fragmentation.

#include "delegate-mq/delegate/DelegateOpt.h"
#include <cstdint>
#include <cstddef>
#include <stddef.h>

namespace dmq {

/// @see https://github.com/endurodave/Allocator
/// David Lafreniere
class Allocator
{
public:
    /// Constructor
    /// @param[in]  size - size of the fixed blocks
    /// @param[in]  objects - maximum number of object. If 0, new blocks are
	///		created off the heap as necessary.
	/// @param[in]	memory - pointer to a block of static memory for allocator or NULL 
	///		to obtain memory from global heap. If not NULL, the objects argument 
	///		defines the size of the memory block: BlockSize(size) x objects bytes.
	///	@param[in]	name - optional allocator name string.
    Allocator(size_t size, uint32_t objects=0, char* memory = NULL, const char* name=NULL);

    /// Destructor
    ~Allocator();

    // Owns its pool (heap-pool mode) and free list: a copy would free them twice
    Allocator(const Allocator&) = delete;
    Allocator& operator=(const Allocator&) = delete;

    /// The block size used for objects of 'size' bytes: room for the free-list
    /// pointer that a free block holds, rounded up to the pointer's alignment.
    static constexpr size_t BlockSize(size_t size)
    {
        return ((size < sizeof(long*) ? sizeof(long*) : size) + alignof(long*) - 1)
            / alignof(long*) * alignof(long*);
    }

    /// Get a pointer to a memory block. 
    /// @param[in]  size - size of the block to allocate
    /// @return     Returns pointer to the block. Otherwise NULL if unsuccessful.
    void* Allocate(size_t size);

    /// Get a block without faulting or using the heap: a free block, else an
    /// unused pool block. For xmalloc()'s static pools, which report a full
    /// pool by returning NULL (an extern "C" function must not throw).
    /// @return     A block, or NULL if the pool is full (or this allocator has
    ///             no pool and no free block).
    void* TryAllocate();

    /// Return a pointer to the memory pool.
    /// @param[in]  pBlock - block of memory deallocate (i.e push onto free-list)
    void Deallocate(void* pBlock);

    /// With DMQ_ALLOCATOR_SAFEGUARDS, fault unless pBlock is a block of this
    /// allocator's pool (a no-op otherwise, and for heap blocks). Reads only what
    /// the constructor set, so a caller runs it before taking its lock: a fault
    /// under the lock would deadlock a fault hook or log handler that allocates.
    /// Deallocate() checks again.
    /// @param[in]  pBlock - block about to be deallocated
    void CheckBlock(const void* pBlock) const;

    /// Update allocation stats when xmalloc bypasses Allocate() to avoid holding
    /// the global lock during heap allocation. Must be called under the global lock.
    /// @param[in] newBlock - true if a fresh block was obtained from the heap.
    void AccountAlloc(bool newBlock);

    /// Push a memory block onto head of free-list.
    /// @param[in]  pMemory - block of memory to push onto free-list
    void Push(void* pMemory);

    /// Pop a memory block from head of free-list.
    /// @return     Returns pointer to the block. Otherwise NULL if unsuccessful.
    void* Pop();

    /// Get the allocator name string.
    /// @return		A pointer to the allocator name or NULL if none was assigned.
    const char* GetName() { return m_name; }

    /// Gets the fixed block memory size, in bytes, handled by the allocator.
    /// @return		The fixed block size in bytes.
    size_t GetBlockSize() const { return m_blockSize; }

    /// Gets the maximum number of blocks created by the allocator.
    /// @return		The number of fixed memory blocks created.
    uint32_t GetBlockCount() { return m_blockCnt; }

    /// Gets the number of blocks in use.
    /// @return		The number of fixed memory blocks in use.
    uint32_t GetBlocksInUse() { return m_blocksInUse; }

    /// Gets the most blocks the allocator can hold: the pool's size, or 0 when
    /// blocks come from the heap as needed (no fixed limit).
    uint32_t GetMaxBlocks() const { return m_maxObjects; }

    /// Gets the total number of allocations for this allocator instance.
    /// @return		The total number of allocations.
    uint32_t GetAllocations() { return m_allocations; }

    /// Gets the total number of deallocations for this allocator instance.
    /// @return		The total number of deallocations.
    uint32_t GetDeallocations() { return m_deallocations; }
	
private:
    struct Block
    {
        Block* pNext;
    };

	enum AllocatorMode { HEAP_BLOCKS, HEAP_POOL, STATIC_POOL };

    const size_t m_blockSize;
    const size_t m_objectSize;
    const uint32_t m_maxObjects;
	AllocatorMode m_allocatorMode;
    Block* m_pHead;
    char* m_pPool;
    uint32_t m_poolIndex;
    uint32_t m_blockCnt;
    uint32_t m_blocksInUse;
    uint32_t m_allocations;
    uint32_t m_deallocations;
    const char* m_name;
};

/// The alignment of a static pool's memory: as ::operator new's (the heap
/// pools), which can exceed alignof(std::max_align_t) (MSVC x64: 16 and 8).
inline constexpr size_t ALLOCATOR_POOL_ALIGNMENT =
    (alignof(std::max_align_t) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) ?
    alignof(std::max_align_t) : __STDCPP_DEFAULT_NEW_ALIGNMENT__;

/// Template class to create external memory pool
template <class T, uint32_t Objects>
class AllocatorPool : public Allocator
{
public:
	AllocatorPool() : Allocator(sizeof(T), Objects, m_memory)
	{
	}
private:
	// One block per object, sized like the allocator's blocks (at least a
	// pointer, pointer-aligned), so a T smaller than a pointer can't overflow
	// the pool. Blocks are a multiple of the pointer alignment, so every block
	// stays aligned.
	alignas(ALLOCATOR_POOL_ALIGNMENT) char m_memory[Allocator::BlockSize(sizeof(T)) * Objects];
};

namespace detail {

/// @brief True once the RTOS can create and take a mutex. Before that only
/// startup code runs (static constructors; on ThreadX also
/// tx_application_define()), so the allocators skip their lock: creating or
/// taking an RTOS mutex then faults or misbehaves (CMSIS-RTOS2 before
/// osKernelStart(); ThreadX during initialization; FreeRTOS before the
/// scheduler starts, where a mutex's critical section leaves interrupts
/// masked until it does; Zephyr before the kernel). Once true it stays true.
inline bool AllocatorLockUsable() noexcept
{
#if defined(DMQ_THREAD_CMSIS_RTOS2) && !defined(__ZEPHYR__)
    // As CmsisRtos2Thread.cpp's KernelRunning(): Zephyr's CMSIS layer has no
    // osKernelGetState(), and its kernel already runs before main()
    return osKernelGetState() == osKernelRunning;
#elif defined(DMQ_THREAD_THREADX)
    // Single core: _tx_thread_system_state starts at TX_INITIALIZE_IN_PROGRESS,
    // so IsThreadXInitializing() covers static constructors. SMP: the state is
    // a zero-initialized array until tx_kernel_enter(), so state 0 also needs
    // a current thread (there is none before the kernel runs)
    if (dmq::os::detail::IsThreadXInitializing())
        return false;
    return dmq::os::detail::ThreadXSystemState() != 0 || tx_thread_identify() != nullptr;
#elif defined(DMQ_THREAD_FREERTOS) && \
    ((defined(INCLUDE_xTaskGetSchedulerState) && (INCLUDE_xTaskGetSchedulerState == 1)) || \
     (defined(configUSE_TIMERS) && (configUSE_TIMERS == 1)))
    // As FreeRTOSThread.cpp, which requires xTaskGetSchedulerState()
    return xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
#elif defined(DMQ_THREAD_ZEPHYR)
    return !k_is_pre_kernel();
#else
    return true;
#endif
}

/// @brief Locks a DECLARE_ALLOCATOR class's mutex for a scope, once the RTOS
/// can use one (AllocatorLockUsable()).
class AllocatorLockGuard
{
public:
    explicit AllocatorLockGuard(dmq::Mutex& (*getMutex)()) :
        m_mutex(AllocatorLockUsable() ? &getMutex() : nullptr)
    {
        if (m_mutex)
            m_mutex->lock();
    }
    ~AllocatorLockGuard()
    {
        if (m_mutex)
            m_mutex->unlock();
    }
    AllocatorLockGuard(const AllocatorLockGuard&) = delete;
    AllocatorLockGuard& operator=(const AllocatorLockGuard&) = delete;
private:
    dmq::Mutex* m_mutex;
};

} // namespace detail

} // namespace dmq

/// macro to provide header file interface
/// The mutex is created on first use (an Immortal, never destroyed), not by a
/// static constructor: an RTOS mutex can't be created before the kernel starts.
#define DECLARE_ALLOCATOR \
    public: \
        void* operator new(size_t size) { \
            dmq::detail::AllocatorLockGuard lock(&_allocatorMutex); \
            return _allocator.Allocate(size); \
        } \
        void operator delete(void* pObject) { \
            _allocator.CheckBlock(pObject); \
            dmq::detail::AllocatorLockGuard lock(&_allocatorMutex); \
            _allocator.Deallocate(pObject); \
        } \
    private: \
        static dmq::Mutex& _allocatorMutex() { \
            static dmq::detail::Immortal<dmq::Mutex> s_mutex; \
            return s_mutex.Get(); \
        } \
        static dmq::Allocator _allocator;

/// macro to provide source file interface
#define IMPLEMENT_ALLOCATOR(class, objects, memory) \
	dmq::Allocator class::_allocator(sizeof(class), objects, memory, #class);

#endif



