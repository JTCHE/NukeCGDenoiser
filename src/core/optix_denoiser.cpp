#include "optix_denoiser.h"

#include "optix_context.h"
#include "optix_session.h"
#include "stage_timer.h"

#include <optix_denoiser_tiling.h>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace denoiser {
namespace optix {
namespace {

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

// Waits for the queued copies on every exit, so no copy outlives the caller's buffers.
struct StreamDrain
{
	~StreamDrain() { cuda::driver()->streamSynchronize(nullptr); }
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

void run(const std::vector<Frame>& frames, unsigned width, unsigned height,
		 const Settings& settings, float* output, Report& report)
{
	StageTimer timer("optix core");
	// Profiling only: waits for the GPU so each stage gets its own time.
	auto mark = [&timer](const char* stage)
	{
		if (!timer.enabled())
			return;
		cuda::driver()->streamSynchronize(nullptr);
		timer.mark(stage);
	};

	std::string error;
	const Context* active = context(error);
	if (!active)
		throw std::runtime_error(error);
	Lock guard;
	ContextScope scope(active->cudaContext);
	StreamDrain drain;

	SessionKey key;
	key.kind = frames.size() > 1 ? OPTIX_DENOISER_MODEL_KIND_TEMPORAL_AOV : OPTIX_DENOISER_MODEL_KIND_AOV;
	key.albedo = frames[0].albedo != nullptr;
	key.normal = frames[0].normal != nullptr;
	key.denoiseAlpha = settings.denoiseAlpha;
	key.width = width;
	key.height = height;
	key.memoryLimitBytes = settings.memoryLimitBytes;
	Session& current = session(key, active->optixContext);
	report.tileSize = current.tiled ? current.tileWidth : 0;
	const bool temporal = key.kind == OPTIX_DENOISER_MODEL_KIND_TEMPORAL_AOV;
	mark("session");

	OptixDenoiserLayer layer = {};
	layer.input = image(current.input.pointer(), width, height, current.colorFormat, current.colorPixelBytes);
	layer.output = image(current.output.pointer(), width, height, current.colorFormat, current.colorPixelBytes);
	if (temporal)
		layer.previousOutput = image(current.previousOutput.pointer(), width, height,
									 current.colorFormat, current.colorPixelBytes);

	OptixDenoiserGuideLayer guide = {};
	if (key.albedo)
		guide.albedo = image(current.albedo.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT3, 12);
	if (key.normal)
		guide.normal = image(current.normal.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT3, 12);
	if (temporal)
	{
		guide.flow = image(current.flow.pointer(), width, height, OPTIX_PIXEL_FORMAT_FLOAT2, 8);
		guide.previousOutputInternalGuideLayer = image(current.previousGuideLayer.pointer(), width, height,
													   OPTIX_PIXEL_FORMAT_INTERNAL_GUIDE_LAYER,
													   current.guideLayerPixelBytes);
		guide.outputInternalGuideLayer = image(current.outputGuideLayer.pointer(), width, height,
											   OPTIX_PIXEL_FORMAT_INTERNAL_GUIDE_LAYER,
											   current.guideLayerPixelBytes);
	}

	OptixDenoiserParams parameters = {};
	parameters.hdrIntensity = current.intensity.pointer();
	parameters.hdrAverageColor = current.averageColor.pointer();

	for (size_t index = 0; index < frames.size(); index++)
	{
		if (settings.cancelled && settings.cancelled())
			return;
		const Frame& frame = frames[index];
		const bool last = index + 1 == frames.size();
		current.input.upload(frame.color);
		if (key.albedo)
			current.albedo.upload(frame.albedo);
		if (key.normal)
			current.normal.upload(frame.normal);
		if (temporal)
		{
			// The first frame of a chain has no history: OptiX wants its own input as
			// the previous output and the previous layers flagged unused.
			if (index == 0)
				current.previousOutput.copyFrom(current.input);
			if (index > 0 && frame.flow)
				current.flow.upload(frame.flow);
			else
				current.flow.clear();
			parameters.temporalModeUsePreviousLayers = index > 0 ? 1 : 0;
		}
		mark("upload");
		check(optixDenoiserComputeIntensity(current.handle, nullptr, &layer.input, current.intensity.pointer(),
											current.scratch.pointer(), current.scratch.bytes()),
			  "optixDenoiserComputeIntensity");
		check(optixDenoiserComputeAverageColor(current.handle, nullptr, &layer.input,
											   current.averageColor.pointer(), current.scratch.pointer(),
											   current.scratch.bytes()),
			  "optixDenoiserComputeAverageColor");
		mark("measure");

		const int runs = last ? std::max(settings.runs, 1) : 1;
		for (int runIndex = 0; runIndex < runs; runIndex++)
		{
			if (settings.cancelled && settings.cancelled())
				return;
			check(optixUtilDenoiserInvokeTiled(current.handle, nullptr, &parameters,
											   current.state.pointer(), current.state.bytes(), &guide, &layer, 1,
											   current.scratch.pointer(), current.scratch.bytes(),
											   current.overlap, current.tileWidth, current.tileHeight),
				  "optixDenoiserInvoke");
		}
		mark("invoke");
		if (temporal && !last)
		{
			current.previousOutput.copyFrom(current.output);
			std::swap(guide.previousOutputInternalGuideLayer, guide.outputInternalGuideLayer);
		}
	}
	current.output.download(output);
	check(cuda::driver()->streamSynchronize(nullptr), "cuStreamSynchronize");
	mark("download");
	scheduleIdleRelease();
}

} // namespace

unsigned colorChannels(const Settings& settings)
{
	return settings.denoiseAlpha ? 4 : 3;
}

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
		std::string ignored;
		const Context* active = context(ignored);
		Lock guard;
		ContextScope scope(active->cudaContext);
		dropSession();
	}
	return report;
}

} // namespace optix
} // namespace denoiser
