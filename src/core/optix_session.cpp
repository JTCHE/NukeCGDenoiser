#include "optix_session.h"

#include "idle_timer.h"
#include "optix_context.h"
#include "pinned_memory.h"

#include <algorithm>
#include <chrono>
#include <string>

namespace denoiser {
namespace optix {
namespace {

// Share of the free GPU memory the denoiser may take when no limit is set. The rest
// is headroom for the driver and other GPU work (a renderer may be running).
constexpr double kFreeMemoryShare = 0.9;
// Tile edges tried, largest first, when the whole image does not fit.
constexpr unsigned kTileSizes[] = {2048, 1024, 512, 256, 128};
constexpr unsigned kIdleReleaseSeconds = 30;

// A raw pointer, never destroyed at exit: freeing GPU memory at DLL unload would
// call into a driver that may already be gone.
Session* g_session = nullptr;
std::chrono::steady_clock::time_point g_lastUsed;

// The whole image if it fits in `budget`, else the largest tile that does.
// Fills the tiling fields of `target` and returns the state and scratch sizes.
void plan(Session& target, size_t minimumScratch, size_t budget,
		  size_t& stateBytes, size_t& scratchBytes)
{
	const unsigned width = target.key.width;
	const unsigned height = target.key.height;
	OptixDenoiserSizes sizes = {};
	check(optixDenoiserComputeMemoryResources(target.handle, width, height, &sizes),
		  "optixDenoiserComputeMemoryResources");
	target.tileWidth = width;
	target.tileHeight = height;
	target.overlap = sizes.overlapWindowSizeInPixels;
	target.tiled = false;
	stateBytes = sizes.stateSizeInBytes;
	scratchBytes = std::max(sizes.withoutOverlapScratchSizeInBytes, minimumScratch);
	if (stateBytes + scratchBytes <= budget)
		return;

	for (unsigned tile : kTileSizes)
	{
		if (tile >= std::max(width, height))
			continue;
		check(optixDenoiserComputeMemoryResources(target.handle, tile, tile, &sizes),
			  "optixDenoiserComputeMemoryResources");
		target.tileWidth = std::min(tile, width);
		target.tileHeight = std::min(tile, height);
		target.overlap = sizes.overlapWindowSizeInPixels;
		target.tiled = true;
		stateBytes = sizes.stateSizeInBytes;
		scratchBytes = std::max(sizes.withOverlapScratchSizeInBytes, minimumScratch);
		if (stateBytes + scratchBytes <= budget)
			return;
	}
	throw std::runtime_error("not enough GPU memory, even for the smallest tile");
}

void build(Session& target, OptixDeviceContext optixContext)
{
	const SessionKey& key = target.key;
	const bool temporal = key.kind == OPTIX_DENOISER_MODEL_KIND_TEMPORAL_AOV;
	const size_t pixels = (size_t)key.width * key.height;

	OptixDenoiserOptions options = {};
	options.guideAlbedo = key.albedo ? 1 : 0;
	options.guideNormal = key.normal ? 1 : 0;
	options.denoiseAlpha = key.denoiseAlpha ? OPTIX_DENOISER_ALPHA_MODE_DENOISE
											: OPTIX_DENOISER_ALPHA_MODE_COPY;
	check(optixDenoiserCreate(optixContext, key.kind, &options, &target.handle), "optixDenoiserCreate");

	// Whole-image sizes: intensity and average colour always run on the whole image,
	// so tiles stay consistent, and internal guide layers are whole-image buffers.
	OptixDenoiserSizes wholeSizes = {};
	check(optixDenoiserComputeMemoryResources(target.handle, key.width, key.height, &wholeSizes),
		  "optixDenoiserComputeMemoryResources");
	const size_t measureScratch = std::max(wholeSizes.computeIntensitySizeInBytes,
										   wholeSizes.computeAverageColorSizeInBytes);
	target.guideLayerPixelBytes = (unsigned)wholeSizes.internalGuideLayerPixelSizeInBytes;
	// No alpha to denoise: three channels, a quarter less to pack and move.
	target.colorFormat = key.denoiseAlpha ? OPTIX_PIXEL_FORMAT_FLOAT4 : OPTIX_PIXEL_FORMAT_FLOAT3;
	target.colorPixelBytes = key.denoiseAlpha ? 16 : 12;

	size_t freeBytes = 0;
	size_t totalBytes = 0;
	check(cuda::driver()->memoryInfo(&freeBytes, &totalBytes), "cuMemGetInfo");

	target.input.allocate(pixels * target.colorPixelBytes);
	target.output.allocate(pixels * target.colorPixelBytes);
	target.previousOutput.allocate(temporal ? pixels * target.colorPixelBytes : 0);
	target.albedo.allocate(key.albedo ? pixels * 3 * sizeof(float) : 0);
	target.normal.allocate(key.normal ? pixels * 3 * sizeof(float) : 0);
	target.flow.allocate(temporal ? pixels * 2 * sizeof(float) : 0);
	target.previousGuideLayer.allocate(temporal ? pixels * target.guideLayerPixelBytes : 0);
	target.outputGuideLayer.allocate(temporal ? pixels * target.guideLayerPixelBytes : 0);
	target.intensity.allocate(sizeof(float));
	target.averageColor.allocate(3 * sizeof(float));

	const size_t imageBytes = target.input.bytes() + target.output.bytes() + target.previousOutput.bytes() +
							  target.albedo.bytes() + target.normal.bytes() + target.flow.bytes() +
							  target.previousGuideLayer.bytes() + target.outputGuideLayer.bytes();
	size_t budget = (size_t)(freeBytes * kFreeMemoryShare);
	if (key.memoryLimitBytes > 0)
		budget = std::min(budget, key.memoryLimitBytes);
	budget = budget > imageBytes ? budget - imageBytes : 0;

	size_t stateBytes = 0;
	size_t scratchBytes = 0;
	plan(target, measureScratch, budget, stateBytes, scratchBytes);
	target.state.allocate(stateBytes);
	target.scratch.allocate(scratchBytes);
	const unsigned setupWidth = target.tiled ? std::min(target.tileWidth + 2 * target.overlap, key.width) : key.width;
	const unsigned setupHeight = target.tiled ? std::min(target.tileHeight + 2 * target.overlap, key.height) : key.height;
	check(optixDenoiserSetup(target.handle, nullptr, setupWidth, setupHeight,
							 target.state.pointer(), target.state.bytes(),
							 target.scratch.pointer(), target.scratch.bytes()),
		  "optixDenoiserSetup");
}

void releaseWhenIdle()
{
	Lock guard;
	// A denoise that ran while this waited for the Lock restarted the countdown.
	if (!g_session || std::chrono::steady_clock::now() - g_lastUsed < std::chrono::seconds(kIdleReleaseSeconds))
		return;
	std::string error;
	const Context* active = context(error);
	cuda::driver()->contextPush(active->cudaContext);
	dropSession();
	CUcontext popped = nullptr;
	cuda::driver()->contextPop(&popped);
	releasePooledHostMemory();
}

} // namespace

bool SessionKey::operator==(const SessionKey& other) const
{
	return kind == other.kind && albedo == other.albedo && normal == other.normal &&
		   denoiseAlpha == other.denoiseAlpha && width == other.width && height == other.height &&
		   memoryLimitBytes == other.memoryLimitBytes;
}

Session::~Session()
{
	if (handle)
		optixDenoiserDestroy(handle);
}

Session& session(const SessionKey& key, OptixDeviceContext optixContext)
{
	if (g_session && g_session->key == key)
		return *g_session;
	// Free the old session first: its memory counts against the new budget.
	dropSession();
	Session* created = new Session();
	created->key = key;
	try
	{
		build(*created, optixContext);
	}
	catch (...)
	{
		delete created;
		throw;
	}
	g_session = created;
	return *g_session;
}

void dropSession()
{
	delete g_session;
	g_session = nullptr;
}

void scheduleIdleRelease()
{
	// Never destroyed, like the session it releases.
	static IdleTimer* timer = new IdleTimer(releaseWhenIdle);
	g_lastUsed = std::chrono::steady_clock::now();
	timer->restart(kIdleReleaseSeconds);
}

} // namespace optix
} // namespace denoiser
