#include "optix_denoiser.h"

#include "cuda_driver.h"
#include "optix_context.h"

#include <optix_denoiser_tiling.h>
#include <optix_stubs.h>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace denoiser {
namespace optix {
namespace {

// Share of the free GPU memory the denoiser may take when no limit is set. The rest
// is headroom for the driver and other GPU work (a renderer may be running).
constexpr double kFreeMemoryShare = 0.9;
// Tile edges tried, largest first, when the whole image does not fit.
constexpr unsigned kTileSizes[] = {2048, 1024, 512, 256, 128};

void check(OptixResult result, const char* call)
{
	if (result != OPTIX_SUCCESS)
		throw std::runtime_error(std::string(call) + ": " + optixGetErrorName(result));
}

void check(CUresult result, const char* call)
{
	if (result == CUDA_SUCCESS)
		return;
	const char* text = nullptr;
	cuda::driver()->errorString(result, &text);
	throw std::runtime_error(std::string(call) + ": " + (text ? text : "CUDA error"));
}

// One device allocation, freed on scope exit.
class DeviceBuffer
{
public:
	explicit DeviceBuffer(size_t bytes) : m_bytes(bytes)
	{
		if (bytes > 0)
			check(cuda::driver()->memoryAllocate(&m_pointer, bytes), "cuMemAlloc");
	}
	~DeviceBuffer()
	{
		if (m_pointer)
			cuda::driver()->memoryFree(m_pointer);
	}
	DeviceBuffer(const DeviceBuffer&) = delete;
	DeviceBuffer& operator=(const DeviceBuffer&) = delete;

	CUdeviceptr pointer() const { return m_pointer; }
	size_t bytes() const { return m_bytes; }

	void upload(const float* host)
	{
		check(cuda::driver()->copyHostToDevice(m_pointer, host, m_bytes), "cuMemcpyHtoD");
	}
	void clear() { check(cuda::driver()->memorySet(m_pointer, 0, m_bytes), "cuMemsetD8"); }

private:
	CUdeviceptr m_pointer = 0;
	size_t m_bytes = 0;
};

// Pushes the CUDA context for the scope; OptiX and the driver calls need it current.
struct ContextScope
{
	explicit ContextScope(CUcontext context) { cuda::driver()->contextPush(context); }
	~ContextScope()
	{
		CUcontext popped = nullptr;
		cuda::driver()->contextPop(&popped);
	}
};

struct DenoiserHandle
{
	OptixDenoiser handle = nullptr;
	~DenoiserHandle()
	{
		if (handle)
			optixDenoiserDestroy(handle);
	}
};

OptixImage2D image(CUdeviceptr data, unsigned width, unsigned height,
				   OptixPixelFormat format, unsigned pixelBytes)
{
	OptixImage2D result = {};
	result.data = data;
	result.width = width;
	result.height = height;
	result.rowStrideInBytes = width * pixelBytes;
	result.pixelStrideInBytes = pixelBytes;
	result.format = format;
	return result;
}

// How the image is cut and how much state and scratch that costs.
struct Plan
{
	unsigned tileWidth = 0;
	unsigned tileHeight = 0;
	unsigned overlap = 0;
	unsigned setupWidth = 0;
	unsigned setupHeight = 0;
	size_t stateBytes = 0;
	size_t scratchBytes = 0;
	bool tiled = false;
};

// The whole image if it fits in `budget`, else the largest tile that does.
Plan plan(OptixDenoiser handle, unsigned width, unsigned height,
		  size_t minimumScratch, size_t budget)
{
	Plan result;
	OptixDenoiserSizes sizes = {};
	check(optixDenoiserComputeMemoryResources(handle, width, height, &sizes),
		  "optixDenoiserComputeMemoryResources");
	result.tileWidth = width;
	result.tileHeight = height;
	result.overlap = sizes.overlapWindowSizeInPixels;
	result.setupWidth = width;
	result.setupHeight = height;
	result.stateBytes = sizes.stateSizeInBytes;
	result.scratchBytes = std::max(sizes.withoutOverlapScratchSizeInBytes, minimumScratch);
	if (result.stateBytes + result.scratchBytes <= budget)
		return result;

	for (unsigned tile : kTileSizes)
	{
		if (tile >= std::max(width, height))
			continue;
		check(optixDenoiserComputeMemoryResources(handle, tile, tile, &sizes),
			  "optixDenoiserComputeMemoryResources");
		result.tileWidth = std::min(tile, width);
		result.tileHeight = std::min(tile, height);
		result.overlap = sizes.overlapWindowSizeInPixels;
		result.setupWidth = std::min(result.tileWidth + 2 * result.overlap, width);
		result.setupHeight = std::min(result.tileHeight + 2 * result.overlap, height);
		result.stateBytes = sizes.stateSizeInBytes;
		result.scratchBytes = std::max(sizes.withOverlapScratchSizeInBytes, minimumScratch);
		result.tiled = true;
		if (result.stateBytes + result.scratchBytes <= budget)
			return result;
	}
	throw std::runtime_error("not enough GPU memory, even for the smallest tile");
}

void copyDevice(const DeviceBuffer& target, const DeviceBuffer& source)
{
	check(cuda::driver()->copyDeviceToDevice(target.pointer(), source.pointer(), source.bytes()),
		  "cuMemcpyDtoD");
}

void run(const std::vector<Frame>& frames, unsigned width, unsigned height,
		 const Settings& settings, float* output, Report& report)
{
	const bool temporal = frames.size() > 1;
	const bool useAlbedo = frames[0].albedo != nullptr;
	const bool useNormal = frames[0].normal != nullptr;
	const size_t pixels = (size_t)width * height;

	std::string error;
	const Context* active = context(error);
	if (!active)
		throw std::runtime_error(error);
	Lock guard;
	ContextScope scope(active->cudaContext);

	OptixDenoiserOptions options = {};
	options.guideAlbedo = useAlbedo ? 1 : 0;
	options.guideNormal = useNormal ? 1 : 0;
	options.denoiseAlpha = settings.denoiseAlpha ? OPTIX_DENOISER_ALPHA_MODE_DENOISE
												 : OPTIX_DENOISER_ALPHA_MODE_COPY;
	DenoiserHandle denoiser;
	const OptixDenoiserModelKind kind = temporal ? OPTIX_DENOISER_MODEL_KIND_TEMPORAL_AOV
												 : OPTIX_DENOISER_MODEL_KIND_AOV;
	check(optixDenoiserCreate(active->optixContext, kind, &options, &denoiser.handle),
		  "optixDenoiserCreate");

	// Whole-image sizes: intensity and average colour always run on the whole image,
	// so tiles stay consistent, and internal guide layers are whole-image buffers.
	OptixDenoiserSizes wholeSizes = {};
	check(optixDenoiserComputeMemoryResources(denoiser.handle, width, height, &wholeSizes),
		  "optixDenoiserComputeMemoryResources");
	const size_t measureScratch = std::max(wholeSizes.computeIntensitySizeInBytes,
										   wholeSizes.computeAverageColorSizeInBytes);
	const unsigned guideLayerPixelBytes = (unsigned)wholeSizes.internalGuideLayerPixelSizeInBytes;

	size_t freeBytes = 0;
	size_t totalBytes = 0;
	check(cuda::driver()->memoryInfo(&freeBytes, &totalBytes), "cuMemGetInfo");

	DeviceBuffer input(pixels * 4 * sizeof(float));
	DeviceBuffer denoised(pixels * 4 * sizeof(float));
	DeviceBuffer previousOutput(temporal ? pixels * 4 * sizeof(float) : 0);
	DeviceBuffer albedo(useAlbedo ? pixels * 3 * sizeof(float) : 0);
	DeviceBuffer normal(useNormal ? pixels * 3 * sizeof(float) : 0);
	DeviceBuffer flow(temporal ? pixels * 2 * sizeof(float) : 0);
	DeviceBuffer previousGuideLayer(temporal ? pixels * guideLayerPixelBytes : 0);
	DeviceBuffer outputGuideLayer(temporal ? pixels * guideLayerPixelBytes : 0);
	DeviceBuffer intensity(sizeof(float));
	DeviceBuffer averageColor(3 * sizeof(float));

	const size_t imageBytes = input.bytes() + denoised.bytes() + previousOutput.bytes() +
							  albedo.bytes() + normal.bytes() + flow.bytes() +
							  previousGuideLayer.bytes() + outputGuideLayer.bytes();
	size_t budget = (size_t)(freeBytes * kFreeMemoryShare);
	if (settings.memoryLimitBytes > 0)
		budget = std::min(budget, settings.memoryLimitBytes);
	budget = budget > imageBytes ? budget - imageBytes : 0;

	const Plan cut = plan(denoiser.handle, width, height, measureScratch, budget);
	report.tileSize = cut.tiled ? cut.tileWidth : 0;
	DeviceBuffer state(cut.stateBytes);
	DeviceBuffer scratch(cut.scratchBytes);
	check(optixDenoiserSetup(denoiser.handle, nullptr, cut.setupWidth, cut.setupHeight,
							 state.pointer(), state.bytes(), scratch.pointer(), scratch.bytes()),
		  "optixDenoiserSetup");

	OptixDenoiserLayer layer = {};
	layer.input = image(input.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT4, 16);
	layer.output = image(denoised.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT4, 16);
	if (temporal)
		layer.previousOutput = image(previousOutput.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT4, 16);

	OptixDenoiserGuideLayer guide = {};
	if (useAlbedo)
		guide.albedo = image(albedo.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT3, 12);
	if (useNormal)
		guide.normal = image(normal.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT3, 12);
	if (temporal)
	{
		guide.flow = image(flow.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT2, 8);
		guide.previousOutputInternalGuideLayer = image(previousGuideLayer.pointer(), width, height,
													   OPTIX_PIXEL_FORMAT_INTERNAL_GUIDE_LAYER,
													   guideLayerPixelBytes);
		guide.outputInternalGuideLayer = image(outputGuideLayer.pointer(), width, height,
											   OPTIX_PIXEL_FORMAT_INTERNAL_GUIDE_LAYER,
											   guideLayerPixelBytes);
	}

	OptixDenoiserParams parameters = {};
	parameters.hdrIntensity = intensity.pointer();
	parameters.hdrAverageColor = averageColor.pointer();

	for (size_t index = 0; index < frames.size(); index++)
	{
		if (settings.cancelled && settings.cancelled())
			return;
		const Frame& frame = frames[index];
		const bool last = index + 1 == frames.size();
		input.upload(frame.color);
		if (useAlbedo)
			albedo.upload(frame.albedo);
		if (useNormal)
			normal.upload(frame.normal);
		if (temporal)
		{
			// The first frame of a chain has no history: OptiX wants its own input as
			// the previous output and the previous layers flagged unused.
			if (index == 0)
				copyDevice(previousOutput, input);
			if (index > 0 && frame.flow)
				flow.upload(frame.flow);
			else
				flow.clear();
			parameters.temporalModeUsePreviousLayers = index > 0 ? 1 : 0;
		}
		check(optixDenoiserComputeIntensity(denoiser.handle, nullptr, &layer.input, intensity.pointer(),
											scratch.pointer(), scratch.bytes()),
			  "optixDenoiserComputeIntensity");
		check(optixDenoiserComputeAverageColor(denoiser.handle, nullptr, &layer.input,
											   averageColor.pointer(), scratch.pointer(), scratch.bytes()),
			  "optixDenoiserComputeAverageColor");

		const int runs = last ? std::max(settings.runs, 1) : 1;
		for (int runIndex = 0; runIndex < runs; runIndex++)
		{
			if (settings.cancelled && settings.cancelled())
				return;
			check(optixUtilDenoiserInvokeTiled(denoiser.handle, nullptr, &parameters,
											   state.pointer(), state.bytes(), &guide, &layer, 1,
											   scratch.pointer(), scratch.bytes(), cut.overlap,
											   cut.tileWidth, cut.tileHeight),
				  "optixDenoiserInvoke");
		}
		if (temporal && !last)
		{
			copyDevice(previousOutput, denoised);
			std::swap(guide.previousOutputInternalGuideLayer, guide.outputInternalGuideLayer);
		}
	}
	check(cuda::driver()->streamSynchronize(nullptr), "cuStreamSynchronize");
	check(cuda::driver()->copyDeviceToHost(output, denoised.pointer(), denoised.bytes()),
		  "cuMemcpyDtoH");
}

} // namespace

Report denoise(const std::vector<Frame>& frames, unsigned width, unsigned height,
			   const Settings& settings, float* output)
{
	Report report;
	if (frames.empty() || !frames.back().color || !output || width == 0 || height == 0)
	{
		report.error = "nothing to denoise";
		return report;
	}
	if (!context(report.error))
	{
		report.unavailable = true;
		return report;
	}
	try
	{
		run(frames, width, height, settings, output, report);
	}
	catch (const std::exception& e)
	{
		report.error = e.what();
	}
	return report;
}

} // namespace optix
} // namespace denoiser
