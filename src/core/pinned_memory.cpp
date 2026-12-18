#include "pinned_memory.h"

#include "cuda_driver.h"
#include "optix_context.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace denoiser {
namespace optix {
namespace {

struct Block
{
	void* pointer = nullptr;
	size_t capacity = 0;
	bool pinned = false;
};

// Free blocks waiting for reuse. An SRWLOCK, not std::mutex (see optix_context.h).
// Heap-allocated and never destroyed: freeing pinned memory at DLL unload would
// call into a driver that may already be gone.
SRWLOCK g_poolLock = SRWLOCK_INIT;
std::vector<Block>& pool()
{
	static std::vector<Block>* blocks = new std::vector<Block>();
	return *blocks;
}

struct PoolGuard
{
	PoolGuard() { AcquireSRWLockExclusive(&g_poolLock); }
	~PoolGuard() { ReleaseSRWLockExclusive(&g_poolLock); }
};

// The smallest free block that holds `bytes`, removed from the pool.
bool takePooled(size_t bytes, Block& found)
{
	PoolGuard guard;
	std::vector<Block>& blocks = pool();
	size_t best = blocks.size();
	for (size_t index = 0; index < blocks.size(); index++)
	{
		if (blocks[index].capacity < bytes)
			continue;
		if (best == blocks.size() || blocks[index].capacity < blocks[best].capacity)
			best = index;
	}
	if (best == blocks.size())
		return false;
	found = blocks[best];
	blocks.erase(blocks.begin() + best);
	return true;
}

Block allocate(size_t bytes)
{
	Block block;
	block.capacity = bytes;
	std::string error;
	const Context* active = context(error);
	if (active)
	{
		const cuda::Driver* driver = cuda::driver();
		driver->contextPush(active->cudaContext);
		block.pinned = driver->hostAllocate(&block.pointer, bytes) == CUDA_SUCCESS;
		CUcontext popped = nullptr;
		driver->contextPop(&popped);
	}
	if (!block.pinned)
		block.pointer = std::malloc(bytes);
	return block;
}

void destroy(const Block& block)
{
	if (!block.pinned)
	{
		std::free(block.pointer);
		return;
	}
	std::string error;
	const Context* active = context(error);
	const cuda::Driver* driver = cuda::driver();
	driver->contextPush(active->cudaContext);
	driver->hostFree(block.pointer);
	CUcontext popped = nullptr;
	driver->contextPop(&popped);
}

} // namespace

HostBuffer::HostBuffer(size_t bytes) : m_bytes(bytes)
{
	Block block;
	if (!takePooled(bytes, block))
		block = allocate(bytes);
	m_pointer = block.pointer;
	m_capacity = block.capacity;
	m_pinned = block.pinned;
}

HostBuffer::~HostBuffer()
{
	if (!m_pointer)
		return;
	PoolGuard guard;
	pool().push_back(Block{m_pointer, m_capacity, m_pinned});
}

HostBuffer::HostBuffer(HostBuffer&& other) noexcept
	: m_pointer(std::exchange(other.m_pointer, nullptr)), m_bytes(other.m_bytes),
	  m_capacity(other.m_capacity), m_pinned(other.m_pinned)
{
}

HostBuffer& HostBuffer::operator=(HostBuffer&& other) noexcept
{
	std::swap(m_pointer, other.m_pointer);
	std::swap(m_bytes, other.m_bytes);
	std::swap(m_capacity, other.m_capacity);
	std::swap(m_pinned, other.m_pinned);
	return *this;
}

void releasePooledHostMemory()
{
	std::vector<Block> freed;
	{
		PoolGuard guard;
		freed.swap(pool());
	}
	for (const Block& block : freed)
		destroy(block);
}

} // namespace optix
} // namespace denoiser
