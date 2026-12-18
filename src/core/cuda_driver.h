// The CUDA driver API, loaded from nvcuda.dll at run time.
//
// Linking nvcuda.lib would stop the plugin from loading at all on a machine with
// no NVIDIA driver. Loading by hand keeps the OIDN devices working there; only
// the OptiX device reports itself unavailable.
//
// cuda.h is used for the types and signatures only. Nothing links against it.
#pragma once

#include <cuda.h>

namespace denoiser {
namespace cuda {

// Only the calls the OptiX denoiser makes.
struct Driver
{
	decltype(&::cuInit) init;
	decltype(&::cuDeviceGet) deviceGet;
	decltype(&::cuDevicePrimaryCtxRetain) primaryContextRetain;
	decltype(&::cuCtxPushCurrent) contextPush;
	decltype(&::cuCtxPopCurrent) contextPop;
	decltype(&::cuMemGetInfo) memoryInfo;
	decltype(&::cuMemAlloc) memoryAllocate;
	decltype(&::cuMemFree) memoryFree;
	decltype(&::cuMemAllocHost) hostAllocate;
	decltype(&::cuMemFreeHost) hostFree;
	decltype(&::cuMemcpyHtoDAsync) copyHostToDevice;
	decltype(&::cuMemcpyDtoHAsync) copyDeviceToHost;
	decltype(&::cuMemcpyDtoDAsync) copyDeviceToDevice;
	decltype(&::cuMemsetD8Async) memorySet;
	decltype(&::cuStreamSynchronize) streamSynchronize;
	decltype(&::cuGetErrorString) errorString;
};

// The loaded driver, or nullptr when nvcuda.dll or one of its symbols is missing.
// Loads once; safe to call from any thread.
const Driver* driver();

} // namespace cuda
} // namespace denoiser
