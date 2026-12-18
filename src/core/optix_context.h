// Single source of truth for the OptiX device context.
//
// Process-global, like the OIDN device: one CUDA primary context and one OptiX
// context shared by every Denoiser node. Created on first use, never torn down
// (the driver releases both at process exit).
#pragma once

#include <optix.h>

#include <string>

namespace denoiser {
namespace optix {

struct Context
{
	CUcontext cudaContext = nullptr;
	OptixDeviceContext optixContext = nullptr;
};

// The context, created on the first call. On failure returns nullptr and puts the
// reason in `error`; later calls retry, so a driver installed mid-session is found.
const Context* context(std::string& error);

// Every OptiX call goes through one GPU queue anyway; serialising whole denoises
// keeps concurrent Nuke renders from fighting over VRAM. Hold one for the duration.
// An SRWLOCK, not std::mutex: a std::mutex built with VS 17.10+ crashes when the
// host (Nuke) has already loaded an older msvcp140.dll.
struct Lock
{
	Lock();
	~Lock();
	Lock(const Lock&) = delete;
	Lock& operator=(const Lock&) = delete;
};

} // namespace optix
} // namespace denoiser
