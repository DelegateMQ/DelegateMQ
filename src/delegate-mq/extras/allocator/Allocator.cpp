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
			m_pPool = new char[m_blockSize * m_maxObjects];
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
                // Get the pointer to the new handler
                std::new_handler handler = std::set_new_handler(0);
                std::set_new_handler(handler);

                while (!pBlock)
                {
                    if (handler)
                    {
                        (*handler)();
                        pBlock = Pop();
                    }
                    else
                    {
                        BAD_ALLOC();
                    }
                }
            }
        }
        else
        {
        	m_blockCnt++;
            pBlock = static_cast<void*>(new char[m_blockSize]);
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

#ifdef DMQ_ALLOCATOR_SAFEGUARDS
	if (m_allocatorMode == STATIC_POOL || m_allocatorMode == HEAP_POOL)
	{
		// Check that pBlock is within the pool range
		char* pCharBlock = static_cast<char*>(pBlock);
		DMQ_ASSERT_TRUE(pCharBlock >= m_pPool && pCharBlock < (m_pPool + (m_blockSize * m_maxObjects)));

		// Check that pBlock is aligned on a block boundary
		DMQ_ASSERT_TRUE((static_cast<size_t>(pCharBlock - m_pPool) % m_blockSize) == 0);
	}
#endif

    Push(pBlock);
	m_blocksInUse--;
	m_deallocations++;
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
