// The OptiX denoiser and its GPU memory, kept between frames.
//
// Creating the denoiser, sizing it and running its setup costs 40 to 70 ms, more
// than the denoise itself, so one session lives across frames and renders and is
// rebuilt only when the image size, the model or the guides change. After
// kIdleReleaseSeconds without a denoise it frees its GPU memory and the pooled
// pinned host memory, so an idle Nuke does not hold VRAM a renderer needs.
#pragma once

#include "optix_resources.h"

namespace denoiser {
namespace optix {

struct SessionKey
{
	OptixDenoiserModelKind kind = OPTIX_DENOISER_MODEL_KIND_AOV;
	bool albedo = false;
	bool normal = false;
	bool denoiseAlpha = false;
	unsigned width = 0;
	unsigned height = 0;
	size_t memoryLimitBytes = 0;

	bool operator==(const SessionKey& other) const;
};

struct Session
{
	SessionKey key;
	OptixDenoiser handle = nullptr;
	unsigned colorPixelBytes = 0;
	OptixPixelFormat colorFormat = OPTIX_PIXEL_FORMAT_FLOAT3;
	unsigned guideLayerPixelBytes = 0;
	// Tiling: tileWidth == width means the whole image in one pass.
	unsigned tileWidth = 0;
	unsigned tileHeight = 0;
	unsigned overlap = 0;
	bool tiled = false;

	DeviceBuffer input;
	DeviceBuffer output;
	DeviceBuffer previousOutput;
	DeviceBuffer albedo;
	DeviceBuffer normal;
	DeviceBuffer flow;
	DeviceBuffer previousGuideLayer;
	DeviceBuffer outputGuideLayer;
	DeviceBuffer intensity;
	DeviceBuffer averageColor;
	DeviceBuffer state;
	DeviceBuffer scratch;

	~Session();
};

// The session for `key`, built or rebuilt as needed. The caller holds optix::Lock
// and has the CUDA context current. Throws on failure, leaving no session.
Session& session(const SessionKey& key, OptixDeviceContext optixContext);

// Drops the session, e.g. after a failed denoise left it in an unknown state.
void dropSession();

// Restarts the idle countdown. Call after every denoise, still holding the Lock.
void scheduleIdleRelease();

} // namespace optix
} // namespace denoiser
