#include "cuda_driver.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace denoiser {
namespace cuda {
namespace {

// Two steps so a cuda.h macro (cuMemAlloc -> cuMemAlloc_v2) expands before it
// becomes the exported symbol name.
#define DENOISER_STRINGIFY_EXPANDED(symbol) DENOISER_STRINGIFY(symbol)
#define DENOISER_STRINGIFY(symbol) #symbol

template <typename Function>
bool resolve(HMODULE library, const char* symbol, Function& target)
{
	target = reinterpret_cast<Function>(GetProcAddress(library, symbol));
	return target != nullptr;
}

#define DENOISER_RESOLVE(field, function) \
	resolve(library, DENOISER_STRINGIFY_EXPANDED(function), loaded.field)

Driver load()
{
	Driver loaded = {};
	HMODULE library = LoadLibraryA("nvcuda.dll");
	if (!library)
		return loaded;
	const bool complete =
		DENOISER_RESOLVE(init, cuInit) &&
		DENOISER_RESOLVE(deviceGet, cuDeviceGet) &&
		DENOISER_RESOLVE(primaryContextRetain, cuDevicePrimaryCtxRetain) &&
		DENOISER_RESOLVE(contextPush, cuCtxPushCurrent) &&
		DENOISER_RESOLVE(contextPop, cuCtxPopCurrent) &&
		DENOISER_RESOLVE(memoryInfo, cuMemGetInfo) &&
		DENOISER_RESOLVE(memoryAllocate, cuMemAlloc) &&
		DENOISER_RESOLVE(memoryFree, cuMemFree) &&
		DENOISER_RESOLVE(copyHostToDevice, cuMemcpyHtoD) &&
		DENOISER_RESOLVE(copyDeviceToHost, cuMemcpyDtoH) &&
		DENOISER_RESOLVE(copyDeviceToDevice, cuMemcpyDtoD) &&
		DENOISER_RESOLVE(memorySet, cuMemsetD8) &&
		DENOISER_RESOLVE(streamSynchronize, cuStreamSynchronize) &&
		DENOISER_RESOLVE(errorString, cuGetErrorString);
	if (!complete)
		loaded.init = nullptr;
	return loaded;
}

} // namespace

const Driver* driver()
{
	// A function-local static: initialised once, thread-safe, and not dependent on
	// global constructors running when Nuke loads the DLL.
	static const Driver loaded = load();
	return loaded.init ? &loaded : nullptr;
}

} // namespace cuda
} // namespace denoiser
