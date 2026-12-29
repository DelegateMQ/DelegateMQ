// Compiles to nothing unless DMQ_ALLOCATOR is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_ALLOCATOR)

#include "Allocator.h"
#include "delegate-mq/delegate/DelegateOpt.h"
#include <new>

namespace dmq {

//------------------------------------------------------------------------------
// Constructor
//------------------------------------------------------------------------------
Allocator::Allocator(size_t size, uint32_t objects, char* memory, const char* name) :
    m_blockSize(BlockSize(size)),
    m_objectSize(size),
    m_maxObjects(objects),
    m_pHead(NULL),
    m_poolIndex(0),
    m_blockCnt(0),
    m_blocksInUse(0),
    m_allocations(0),
    m_deallocations(0),
    m_name(name)
{
    // BlockSize() wraps for a size near SIZE_MAX, and the pool size can overflow
    DMQ_ASSERT_TRUE(m_blockSize >= size);
    DMQ_ASSERT_TRUE(m_maxObjects == 0 || m_blockSize <= static_cast<size_t>(-1) / m_maxObjects);

    // If using a fixed memory pool
	if (m_maxObjects)
	{
		// If caller provided an external memory pool
		if (memory)
		{
			m_pPool = memory;
			m_allocatorMode = STATIC_POOL;
		}
		else
		{
			m_pPool = new (std::nothrow) char[m_blockSize * m_maxObjects];
			if (!m_pPool)
				BAD_ALLOC();
			m_allocatorMode = HEAP_POOL;
		}
	}
	else
	{
		m_pPool = NULL;
		m_allocatorMode = HEAP_BLOCKS;
	}
}

//------------------------------------------------------------------------------
// Destructor
//------------------------------------------------------------------------------
Allocator::~Allocator()
{
	// If using pool then destroy it, otherwise traverse free-list and 
	// destroy each individual block
	if (m_allocatorMode == HEAP_POOL)
		delete [] m_pPool;
	else if (m_allocatorMode == HEAP_BLOCKS)
	{
		while(m_pHead)
			delete [] static_cast<char*>(Pop());
	}
}

//------------------------------------------------------------------------------
// Allocate
//------------------------------------------------------------------------------
void* Allocator::Allocate([[maybe_unused]] size_t size)
{
    DMQ_ASSERT_TRUE(size <= m_objectSize);
	
    // If can't obtain existing block then get a new one
    void* pBlock = Pop();
    if (!pBlock)
    {
        // If using a pool method then get block from pool,
        // otherwise using dynamic so get block from heap
        if (m_maxObjects)
        {
            // If we have not exceeded the pool maximum
            if(m_poolIndex < m_maxObjects)
            {
                pBlock = static_cast<void*>(m_pPool + (m_poolIndex++ * m_blockSize));
                m_blockCnt++;
            }
            else
            {
                // Pool full. Not std::get_new_handler(): a global new-handler
                // frees heap memory, never a block of this pool, so looping on
                // it could spin forever (under DECLARE_ALLOCATOR's lock)
                BAD_ALLOC();
            }
        }
        else
        {
            pBlock = static_cast<void*>(new (std::nothrow) char[m_blockSize]);
            if (!pBlock)
                BAD_ALLOC();
            m_blockCnt++;
        }
    }

    if (pBlock)
    {
        m_blocksInUse++;
        m_allocations++;
    }
	
    return pBlock;
}

//------------------------------------------------------------------------------
// Deallocate
//------------------------------------------------------------------------------
void Allocator::Deallocate(void* pBlock)
{
	// delete of a null pointer may call operator delete(NULL) (DECLARE_ALLOCATOR)
	if (!pBlock)
		return;

	CheckBlock(pBlock);

    Push(pBlock);
	m_blocksInUse--;
	m_deallocations++;
}

//------------------------------------------------------------------------------
// CheckBlock
//------------------------------------------------------------------------------
void Allocator::CheckBlock([[maybe_unused]] const void* pBlock) const
{
#ifdef DMQ_ALLOCATOR_SAFEGUARDS
	if (pBlock && (m_allocatorMode == STATIC_POOL || m_allocatorMode == HEAP_POOL))
	{
		// Check that pBlock is within the pool range
		const char* pCharBlock = static_cast<const char*>(pBlock);
		DMQ_ASSERT_TRUE(pCharBlock >= m_pPool && pCharBlock < (m_pPool + (m_blockSize * m_maxObjects)));

		// Check that pBlock is aligned on a block boundary
		DMQ_ASSERT_TRUE((static_cast<size_t>(pCharBlock - m_pPool) % m_blockSize) == 0);
	}
#endif
}

//------------------------------------------------------------------------------
// TryAllocate
//------------------------------------------------------------------------------
void* Allocator::TryAllocate()
{
    void* pBlock = Pop();
    if (!pBlock && m_maxObjects && m_poolIndex < m_maxObjects)
    {
        pBlock = static_cast<void*>(m_pPool + (m_poolIndex++ * m_blockSize));
        m_blockCnt++;
    }
    if (pBlock)
    {
        m_blocksInUse++;
        m_allocations++;
    }
    return pBlock;
}

//------------------------------------------------------------------------------
// AccountAlloc
//------------------------------------------------------------------------------
void Allocator::AccountAlloc(bool newBlock)
{
    if (newBlock) m_blockCnt++;
    m_blocksInUse++;
    m_allocations++;
}

//------------------------------------------------------------------------------
// Push
//------------------------------------------------------------------------------
void Allocator::Push(void* pMemory)
{
    Block* pBlock = static_cast<Block*>(pMemory);
    pBlock->pNext = m_pHead;
    m_pHead = pBlock;
}

//------------------------------------------------------------------------------
// Pop
//------------------------------------------------------------------------------
void* Allocator::Pop()
{
    Block* pBlock = NULL;

    if (m_pHead)
    {
        pBlock = m_pHead;
        m_pHead = m_pHead->pNext;
    }

    return static_cast<void*>(pBlock);
}

} // namespace dmq

#endif // DMQ_ALLOCATOR
