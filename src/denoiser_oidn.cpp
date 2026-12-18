// Copyright (c) 2021-2026 Mateusz Wojt
//
// Nuke glue for the OIDN devices (CPU, CUDA, Metal): fetches the inputs, runs the
// cached core/oidn_session filters and writes the result. No OptiX here.

#include "denoiser.h"

#include "core/channel_io.h"
#include "core/oidn_device.h"
#include "core/oidn_session.h"
#include "core/stage_timer.h"

#include <functional>
#include <iostream>
#include <memory>
#include <string>

using namespace denoiser;

namespace {

// The device error left by the last OIDN call, cleared. Cancelled is not an error.
bool deviceFailed(std::string &message)
{
	device::Lock lock;
	const char *text = nullptr;
	const oidn::Error error = device::drainError(&text);
	if (error == oidn::Error::None || error == oidn::Error::Cancelled)
		return false;
	message = text ? text : "unknown error";
	return true;
}

} // namespace

void DenoiserIop::renderOidn(ImagePlane &plane)
{
	StageTimer timer("oidn node");
	const int wanted = oidnDeviceType();
	if (!device::ensure(wanted, m_numThreads, m_bAffinity))
	{
		error("[OIDN]: Device initialization failed");
		return;
	}
	unsigned deviceGeneration = 0;
	{
		device::Lock lock;
		// Drain any stale error left on the shared device by a previously
		// cancelled run, otherwise Cancelled leaks into this fresh evaluation.
		device::drainError(nullptr);
		deviceGeneration = device::generation();
		if (device::activeType() != wanted)
			warning("[Denoiser] %s unavailable — fell back to %s", optixSelected() ? "OptiX" : device::name(wanted),
					device::name(device::activeType()));
	}

	const Box imageFormat = info().format();
	const unsigned int width = imageFormat.w();
	const unsigned int height = imageFormat.h();
	const size_t floatCount = (size_t)width * height * 3;
	const size_t bufferBytes = floatCount * sizeof(float);

	const bool hasAlbedoInput = (node_inputs() > 1 && input(1) != nullptr);
	const bool hasNormalInput = (node_inputs() > 2 && input(2) != nullptr);
	const bool useAlbedo = hasAlbedoInput || (m_albedoChannels.size() > 0);
	const bool useNormal = hasNormalInput || (m_normalChannels.size() > 0);
	const Channel alphaChannel = beautyAlphaChannel();

	// Host staging, filled completely by fetchInterleaved: no zero-fill needed.
	std::unique_ptr<float[]> color(new float[floatCount]);
	std::unique_ptr<float[]> albedo(useAlbedo ? new float[floatCount] : nullptr);
	std::unique_ptr<float[]> normal(useNormal ? new float[floatCount] : nullptr);
	std::unique_ptr<float[]> output(new float[floatCount]);
	std::unique_ptr<float[]> alpha;
	timer.mark("setup");

	fetchInterleaved(input(0), m_beautyChannels, imageFormat, color.get(), 3, width, height);
	timer.mark("read_color");
	if (aborted() || cancelled())
		return;
	// Temporal runs before the spatial denoiser: lower input variance means the
	// denoiser blurs less, which is where the detail retention comes from.
	applyTemporal(color.get(), imageFormat, width, height);
	timer.mark("temporal");
	if (aborted() || cancelled())
		return;
	if (useAlbedo)
		fetchInterleaved(hasAlbedoInput ? input(1) : input(0), hasAlbedoInput ? Mask_RGB : m_albedoChannels,
						 imageFormat, albedo.get(), 3, width, height);
	if (useNormal)
		fetchInterleaved(hasNormalInput ? input(2) : input(0), hasNormalInput ? Mask_RGB : m_normalChannels,
						 imageFormat, normal.get(), 3, width, height);
	if (alphaChannel != Chan_Black)
	{
		// Alpha replicated into all three channels, denoised in its own pass.
		alpha.reset(new float[floatCount]);
		ChannelSet alphaChannels;
		alphaChannels += alphaChannel;
		std::unique_ptr<float[]> single(new float[(size_t)width * height]);
		// Sequential: alpha's colour index is 3, but here it is the only channel.
		fetchInterleaved(input(0), alphaChannels, imageFormat, single.get(), 1, width, height, Packing::Sequential);
		for (size_t pixel = 0; pixel < (size_t)width * height; pixel++)
		{
			alpha[pixel * 3 + 0] = single[pixel];
			alpha[pixel * 3 + 1] = single[pixel];
			alpha[pixel * 3 + 2] = single[pixel];
		}
	}
	timer.mark("read_guides_alpha");
	if (aborted() || cancelled())
		return;

	oidn_session::Key key;
	key.deviceGeneration = deviceGeneration;
	key.width = width;
	key.height = height;
	key.albedo = useAlbedo;
	key.normal = useNormal;
	key.hdr = m_bHDR;
	key.cleanAux = m_bCleanAux && (useAlbedo || useNormal);
	key.quality = oidnQuality();
	key.maxMemoryMegabytes = m_maxMem > 0.f ? (int)m_maxMem : 0;

	std::string failure;
	try
	{
		oidn_session::Lock sessionLock;
		oidn_session::Session &session = oidn_session::get(key);
		session.cancelled = [this]() { return aborted() || cancelled(); };
		// The session outlives this node: never leave it polling a dead one.
		struct ClearCancelled
		{
			std::function<bool()> &target;
			~ClearCancelled() { target = nullptr; }
		} clearCancelled{session.cancelled};
		timer.mark("session");
		if (deviceFailed(failure))
			throw std::runtime_error("filter.commit: " + failure);

		session.color.write(0, bufferBytes, color.get());
		if (useAlbedo)
			session.albedo.write(0, bufferBytes, albedo.get());
		if (useNormal)
			session.normal.write(0, bufferBytes, normal.get());
		timer.mark("upload");
		if (session.albedoPrefilter)
			session.albedoPrefilter.execute();
		if (session.normalPrefilter)
			session.normalPrefilter.execute();
		for (int run = 0; run < m_numRuns && !(aborted() || cancelled()); run++)
			session.filter.execute();
		timer.mark("execute");
		session.output.read(0, bufferBytes, output.get());
		timer.mark("download");

		if (alpha && !(aborted() || cancelled()))
		{
			oidn::FilterRef &alphaFilter = oidn_session::alphaFilter(session);
			session.color.write(0, bufferBytes, alpha.get());
			for (int run = 0; run < m_numRuns && !(aborted() || cancelled()); run++)
				alphaFilter.execute();
			session.output.read(0, bufferBytes, alpha.get());
			timer.mark("alpha_pass");
		}
		oidn_session::scheduleIdleRelease();
	}
	catch (const std::exception &e)
	{
		failure = e.what();
	}
	// Cooperative cancellation (knob change, viewer re-evaluation, Esc) is not an
	// error — bail silently and let Nuke schedule the next evaluation.
	if (aborted() || cancelled())
	{
		deviceFailed(failure);
		return;
	}
	if (failure.empty())
		deviceFailed(failure);
	if (!failure.empty())
	{
		std::cerr << "[Denoiser] OIDN: " << failure << std::endl;
		error("[OIDN]: %s", failure.c_str());
		return;
	}

	ChannelSet written = Mask_RGB;
	if (alpha)
		written += Chan_Alpha;
	copyInputToPlane(plane, written);
	timer.mark("passthrough_copy");
	// The selected beauty layer is denoised into RGB, leaving the original untouched.
	const Channel rgbChannels[3] = {Chan_Red, Chan_Green, Chan_Blue};
	for (int channelIndex = 0; channelIndex < 3; channelIndex++)
	{
		const int planeIndex = planeChannelIndex(plane, rgbChannels[channelIndex]);
		if (planeIndex >= 0)
			writeChannelFromBuffer(plane, planeIndex, output.get(), width, height, 3, channelIndex);
	}
	const int alphaPlaneIndex = planeChannelIndex(plane, Chan_Alpha);
	if (alpha && alphaPlaneIndex >= 0)
		writeChannelFromBuffer(plane, alphaPlaneIndex, alpha.get(), width, height, 3, 0);
	timer.mark("unpack");
}
