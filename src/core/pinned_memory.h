// Page-locked (pinned) host memory for the OptiX transfers.
//
// The GPU copies pinned memory by DMA, about twice as fast as pageable memory, and
// the copies can run asynchronously. Pinning costs milliseconds per allocation, so
// freed blocks go back to a pool and the next frame of the same size reuses them.
// Without a CUDA driver the buffer is ordinary heap memory.
#pragma once

#include <cstddef>

namespace denoiser {
namespace optix {

class HostBuffer
{
public:
	HostBuffer() = default;
	explicit HostBuffer(size_t bytes);
	~HostBuffer();
	HostBuffer(const HostBuffer&) = delete;
	HostBuffer& operator=(const HostBuffer&) = delete;
	HostBuffer(HostBuffer&& other) noexcept;
	HostBuffer& operator=(HostBuffer&& other) noexcept;

	float* data() const { return static_cast<float*>(m_pointer); }
	size_t bytes() const { return m_bytes; }

private:
	void* m_pointer = nullptr;
	size_t m_bytes = 0;
	size_t m_capacity = 0;
	bool m_pinned = false;
};

// Frees every pooled block not in use. Called when the denoiser goes idle.
void releasePooledHostMemory();

} // namespace optix
} // namespace denoiser
