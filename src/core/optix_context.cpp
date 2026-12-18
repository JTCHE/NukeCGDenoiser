#include "optix_context.h"

#include "cuda_driver.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <optix_function_table_definition.h>
#include <optix_stubs.h>

namespace denoiser {
namespace optix {

namespace {

// Statically initialised: no constructor has to run before first use.
SRWLOCK g_denoiseLock = SRWLOCK_INIT;
SRWLOCK g_createLock = SRWLOCK_INIT;

struct CreateGuard
{
	CreateGuard() { AcquireSRWLockExclusive(&g_createLock); }
	~CreateGuard() { ReleaseSRWLockExclusive(&g_createLock); }
};

} // namespace

Lock::Lock() { AcquireSRWLockExclusive(&g_denoiseLock); }
Lock::~Lock() { ReleaseSRWLockExclusive(&g_denoiseLock); }

const Context* context(std::string& error)
{
	static Context created;
	CreateGuard guard;
	if (created.optixContext)
		return &created;

	const cuda::Driver* driver = cuda::driver();
	if (!driver)
	{
		error = "nvcuda.dll not found (no NVIDIA driver)";
		return nullptr;
	}
	CUdevice device = 0;
	if (driver->init(0) != CUDA_SUCCESS || driver->deviceGet(&device, 0) != CUDA_SUCCESS)
	{
		error = "no CUDA device";
		return nullptr;
	}
	CUcontext cudaContext = nullptr;
	if (driver->primaryContextRetain(&cudaContext, device) != CUDA_SUCCESS)
	{
		error = "cannot retain the CUDA primary context";
		return nullptr;
	}
	const OptixResult initResult = optixInit();
	if (initResult != OPTIX_SUCCESS)
	{
		error = std::string("optixInit failed (driver too old for OptiX ABI ") +
				std::to_string(OPTIX_ABI_VERSION) + "), code " + std::to_string((int)initResult);
		return nullptr;
	}
	OptixDeviceContextOptions options = {};
	OptixDeviceContext optixContext = nullptr;
	driver->contextPush(cudaContext);
	const OptixResult createResult = optixDeviceContextCreate(cudaContext, &options, &optixContext);
	CUcontext popped = nullptr;
	driver->contextPop(&popped);
	if (createResult != OPTIX_SUCCESS)
	{
		error = std::string("optixDeviceContextCreate failed: ") + optixGetErrorName(createResult);
		return nullptr;
	}
	created.cudaContext = cudaContext;
	created.optixContext = optixContext;
	return &created;
}

} // namespace optix
} // namespace denoiser
