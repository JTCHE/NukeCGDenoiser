// The NVIDIA OptiX AI denoiser over plain interleaved float buffers.
//
// No DDImage dependency: the Nuke layer fetches pixels and hands them over, as it
// does for core/temporal. The denoiser itself ships in the NVIDIA driver; only the
// headers are needed at build time.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace denoiser {
namespace optix {

// One frame of input, rows top-down as OptiX and every other renderer tool store
// them (the network is not flip-invariant: bottom-up rows give a different result).
// Albedo and normal must be given for every frame or none.
struct Frame
{
	const float* color = nullptr;  // width*height*colorChannels(settings): RGB, or RGBA with alpha
	const float* albedo = nullptr; // width*height*3, or nullptr
	const float* normal = nullptr; // width*height*3 world space, or nullptr
	const float* flow = nullptr;   // width*height*2 pixel motion from the previous frame, y down, or nullptr
};

struct Settings
{
	bool denoiseAlpha = false;
	int runs = 1;
	// 0 = budget from the GPU's free memory. Past the budget the image is tiled.
	size_t memoryLimitBytes = 0;
	// Polled between frames and runs; true stops early with an empty error.
	std::function<bool()> cancelled;
};

struct Report
{
	std::string error;        // empty on success
	bool unavailable = false; // OptiX could not start at all (no driver or GPU)
	unsigned tileSize = 0; // 0 = whole image in one pass
};

// Channels per pixel of the colour input and the output: 4 when alpha is denoised, else 3.
unsigned colorChannels(const Settings& settings);

// Denoises the last frame into `output` (width*height*colorChannels, rows top-down).
// Pass HostBuffer (pinned) memory for the inputs and the output: it moves twice as fast.
// The denoiser and its GPU memory are kept between calls (see optix_session.h).
// One frame: the spatial AOV model. More: the temporal AOV model, run over the
// frames oldest first, each fed the previous denoised result; only the last
// result is kept. The first frame of the chain is denoised spatially.
Report denoise(const std::vector<Frame>& frames, unsigned width, unsigned height,
			   const Settings& settings, float* output);

} // namespace optix
} // namespace denoiser
