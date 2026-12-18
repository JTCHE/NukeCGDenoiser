// Error checks and the device buffer shared by the OptiX session and denoiser.
#pragma once

#include "cuda_driver.h"

#include <optix.h>
#include <optix_stubs.h>

#include <stdexcept>
#include <string>

namespace denoiser {
namespace optix {

inline void check(OptixResult result, const char* call)
{
	if (result != OPTIX_SUCCESS)
		throw std::runtime_error(std::string(call) + ": " + optixGetErrorName(result));
}

inline void check(CUresult result, const char* call)
{
	if (result == CUDA_SUCCESS)
		return;
	const char* text = nullptr;
	cuda::driver()->errorString(result, &text);
	throw std::runtime_error(std::string(call) + ": " + (text ? text : "CUDA error"));
}

// One device allocation, freed with its owner. Copies run on the default stream.
class DeviceBuffer
{
public:
	DeviceBuffer() = default;
	~DeviceBuffer()
	{
		if (m_pointer)
			cuda::driver()->memoryFree(m_pointer);
	}
	DeviceBuffer(const DeviceBuffer&) = delete;
	DeviceBuffer& operator=(const DeviceBuffer&) = delete;

	void allocate(size_t bytes)
	{
		m_bytes = bytes;
		if (bytes > 0)
			check(cuda::driver()->memoryAllocate(&m_pointer, bytes), "cuMemAlloc");
	}

	CUdeviceptr pointer() const { return m_pointer; }
	size_t bytes() const { return m_bytes; }

	void upload(const float* host)
	{
		check(cuda::driver()->copyHostToDevice(m_pointer, host, m_bytes, nullptr), "cuMemcpyHtoDAsync");
	}
	void download(float* host) const
	{
		check(cuda::driver()->copyDeviceToHost(host, m_pointer, m_bytes, nullptr), "cuMemcpyDtoHAsync");
	}
	void copyFrom(const DeviceBuffer& source)
	{
		check(cuda::driver()->copyDeviceToDevice(m_pointer, source.m_pointer, source.m_bytes, nullptr),
			  "cuMemcpyDtoDAsync");
	}
	void clear() { check(cuda::driver()->memorySet(m_pointer, 0, m_bytes, nullptr), "cuMemsetD8Async"); }

private:
	CUdeviceptr m_pointer = 0;
	size_t m_bytes = 0;
};

} // namespace optix
} // namespace denoiser
