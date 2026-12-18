// Copyright (c) 2021-2026 Mateusz Wojt
//
// Nuke glue for the OptiX device: fetches the frames, hands them to
// core/optix_denoiser and writes the result. No OIDN here.

#include "denoiser.h"

#include "core/channel_io.h"
#include "core/limits.h"
#include "core/temporal.h"

#ifdef DENOISER_HAS_OPTIX
#include "core/optix_denoiser.h"
#endif

#include <algorithm>
#include <chrono>
#include <iostream>
#include <vector>

using namespace denoiser;

#ifdef DENOISER_HAS_OPTIX

namespace {

// Host copies of one frame's inputs; the optix::Frame points into them.
struct FrameBuffers
{
	std::vector<float> color;
	std::vector<float> albedo;
	std::vector<float> normal;
	std::vector<float> flow;
};

} // namespace

// The OIDN temporal stage on an RGBA buffer: applyTemporal() works on RGB.
void DenoiserIop::accumulateColor(float *rgba, const Box &format,
								  unsigned int width, unsigned int height)
{
	const size_t pixelCount = (size_t)width * height;
	std::vector<float> rgb(pixelCount * 3);
	for (size_t pixel = 0; pixel < pixelCount; pixel++)
		std::copy(rgba + pixel * 4, rgba + pixel * 4 + 3, rgb.data() + pixel * 3);
	applyTemporal(rgb.data(), format, width, height);
	for (size_t pixel = 0; pixel < pixelCount; pixel++)
		std::copy(rgb.data() + pixel * 3, rgb.data() + pixel * 3 + 3, rgba + pixel * 4);
}

bool DenoiserIop::renderOptix(ImagePlane &plane)
{
	const Box imageFormat = info().format();
	const unsigned int width = imageFormat.w();
	const unsigned int height = imageFormat.h();
	const size_t pixelCount = (size_t)width * height;

	const bool hasAlbedoInput = (node_inputs() > 1 && input(1) != nullptr);
	const bool hasNormalInput = (node_inputs() > 2 && input(2) != nullptr);
	const bool useAlbedo = hasAlbedoInput || (m_albedoChannels.size() > 0);
	const bool useNormal = hasNormalInput || (m_normalChannels.size() > 0);
	const Channel alphaChannel = beautyAlphaChannel();
	// Native = OptiX's own temporal model over past frames. Otherwise temporal runs
	// as for OIDN: t-N..t+N accumulated on the host, then OptiX denoises spatially.
	// The accumulation measured better (temporal_suite radius 3: 0.0203 vs 0.0320).
	const bool useFlow = temporalActive() && m_bOptixNativeTemporal;
	const bool accumulate = temporalActive() && !m_bOptixNativeTemporal;
	const int motionChannelCount = std::min((int)m_motionChannels.size(), kMaxMotionChannels);

	// Split offsets oldest first, the current frame (offset 0) last. Past frame t-d
	// sits at offset radius + d; frames outside the sequence are left out, so the
	// chain simply starts later at the head of a shot.
	std::vector<int> offsets;
	if (useFlow)
	{
		const int radius = temporalRadius();
		for (int distance = radius; distance >= 1; distance--)
		{
			const int offset = radius + distance;
			if (neighbourInSequence(-distance) && neighbourInput(offset))
				offsets.push_back(offset);
		}
	}
	offsets.push_back(0);

	TemporalParams motionParams;
	motionParams.mvScale = m_mvScale;
	// Rows go top-down below, so y must point down too: the inverse of the knob.
	motionParams.flipV = !m_bFlipV;

	std::vector<FrameBuffers> buffers(offsets.size());
	std::vector<optix::Frame> frames(offsets.size());
	std::vector<float> motion(useFlow ? pixelCount * motionChannelCount : 0);
	for (size_t index = 0; index < offsets.size(); index++)
	{
		if (aborted() || cancelled())
			return true;
		Op *source = offsets[index] == 0 ? input(0) : neighbourInput(offsets[index]);
		FrameBuffers &frame = buffers[index];
		frame.color.assign(pixelCount * 4, 0.f);
		fetchInterleaved(source, m_beautyChannels, imageFormat, frame.color.data(), 4, width, height);
		if (accumulate)
			accumulateColor(frame.color.data(), imageFormat, width, height);
		flipRows(frame.color.data(), width, height, 4);
		frames[index].color = frame.color.data();
		// Guide inputs 1 and 2 are not split per frame: past frames reuse the
		// current frame's guides when they come from those inputs.
		if (useAlbedo)
		{
			frame.albedo.assign(pixelCount * 3, 0.f);
			if (hasAlbedoInput)
				fetchInterleaved(input(1), Mask_RGB, imageFormat, frame.albedo.data(), 3, width, height);
			else
				fetchInterleaved(source, m_albedoChannels, imageFormat, frame.albedo.data(), 3, width, height);
			flipRows(frame.albedo.data(), width, height, 3);
			frames[index].albedo = frame.albedo.data();
		}
		if (useNormal)
		{
			frame.normal.assign(pixelCount * 3, 0.f);
			if (hasNormalInput)
				fetchInterleaved(input(2), Mask_RGB, imageFormat, frame.normal.data(), 3, width, height);
			else
				fetchInterleaved(source, m_normalChannels, imageFormat, frame.normal.data(), 3, width, height);
			flipRows(frame.normal.data(), width, height, 3);
			frames[index].normal = frame.normal.data();
		}
		if (useFlow && index > 0 &&
			fetchInterleaved(source, m_motionChannels, imageFormat, motion.data(), motionChannelCount,
							 width, height))
		{
			frame.flow.assign(pixelCount * 2, 0.f);
			previousToCurrentFlow(motion.data(), motionChannelCount, pixelCount, motionParams,
								  frame.flow.data());
			flipRows(frame.flow.data(), width, height, 2);
			frames[index].flow = frame.flow.data();
		}
	}

	optix::Settings settings;
	settings.denoiseAlpha = alphaChannel != Chan_Black;
	settings.runs = m_numRuns;
	settings.memoryLimitBytes = m_maxMem > 0.f ? (size_t)m_maxMem * 1024 * 1024 : 0;
	settings.cancelled = [this]() { return aborted() || cancelled(); };

	std::vector<float> output(pixelCount * 4, 0.f);
	const auto start = std::chrono::steady_clock::now();
	const optix::Report report = optix::denoise(frames, width, height, settings, output.data());
	const double seconds =
		std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

	if (aborted() || cancelled())
		return true;
	if (!report.error.empty())
	{
		// Startup failures (no driver, no GPU) fall back to OIDN; anything after
		// that is a real error on this frame.
		std::cerr << "[Denoiser] OptiX: " << report.error << std::endl;
		if (report.unavailable)
			return false;
		error("[OptiX]: %s", report.error.c_str());
		return true;
	}
	std::cerr << "[Denoiser] OptiX " << width << "x" << height << " frames " << frames.size()
			  << " tile " << report.tileSize << " in " << seconds << " s" << std::endl;

	flipRows(output.data(), width, height, 4);
	copyInputToPlane(plane);
	const Channel rgbChannels[3] = {Chan_Red, Chan_Green, Chan_Blue};
	for (int channelIndex = 0; channelIndex < 3; channelIndex++)
	{
		const int planeIndex = planeChannelIndex(plane, rgbChannels[channelIndex]);
		if (planeIndex >= 0)
			writeChannelFromBuffer(plane, planeIndex, output.data(), width, height, 4, channelIndex);
	}
	const int alphaPlaneIndex = planeChannelIndex(plane, Chan_Alpha);
	if (settings.denoiseAlpha && alphaPlaneIndex >= 0)
		writeChannelFromBuffer(plane, alphaPlaneIndex, output.data(), width, height, 4, 3);
	return true;
}

#else

bool DenoiserIop::renderOptix(ImagePlane &)
{
	return false;
}

#endif
