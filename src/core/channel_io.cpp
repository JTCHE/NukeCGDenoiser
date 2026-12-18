#include "channel_io.h"

#include <DDImage/ImagePlane.h>

#include <algorithm>
#include <cstring>

using namespace DD::Image;

namespace denoiser {

bool fetchInterleaved(Op* op, const ChannelSet& channels, const Box& format,
                      float* dst, int numChans, unsigned width, unsigned height,
                      Packing packing)
{
	if (!dst || numChans <= 0 || width == 0 || height == 0)
		return false;

	std::memset(dst, 0, (size_t)width * height * numChans * sizeof(float));

	Iop* inputIop = dynamic_cast<Iop*>(op);
	if (!inputIop || channels.size() == 0)
		return false;

	// Also deliberately no tryValidate() — validating is graph-mutating and this
	// runs on a render thread. Nuke has already validated every op input by the
	// time renderStripe is reached. If one somehow was not, info() yields an empty
	// box, the intersect below fails and we report "no pixels" rather than crash.
	Box imageBounds = inputIop->info();
	imageBounds.intersect(format);
	if (imageBounds.w() <= 0 || imageBounds.h() <= 0)
		return false;

	const int fx = imageBounds.x();
	const int fy = imageBounds.y();
	const int fr = imageBounds.r();
	const int ft = imageBounds.t();
	const int imgW = fr - fx;
	const int imgH = ft - fy;

	// Deliberately no request() here. Requesting is a graph-mutating operation and
	// this runs on a render thread: doing it against the split (other-frame) inputs
	// from several threads at once is a data race that segfaults reproducibly under
	// `nuke.execute`. Everything this function needs is already declared up front in
	// DenoiserIop::getRequests(), which is the one place allowed to ask for pixels.
	ImagePlane inputPlane(imageBounds, false, channels, channels.size());
	inputIop->fetchPlane(inputPlane);

	const auto chanStride = inputPlane.chanStride();
	int planeIdx = 0;
	foreach (z, channels)
	{
		const int ci = (packing == Packing::ByColourIndex) ? (int)colourIndex(z) : planeIdx;
		if (ci >= numChans)
		{
			planeIdx++;
			continue;
		}
		const float* indata = &inputPlane.readable()[chanStride * planeIdx];
		for (int y = 0; y < imgH; y++)
		{
			for (int x = 0; x < imgW; x++)
			{
				const size_t src = (size_t)y * imgW + x;
				const size_t out = ((size_t)(fy + y) * width + (fx + x)) * numChans + ci;
				dst[out] = indata[src];
			}
		}
		planeIdx++;
	}
	return true;
}

// Copies one channel out of a format-sized interleaved buffer into a plane channel.
//
// This is the single place allowed to make that transfer, because it is the one
// place that knows the two coordinate spaces disagree: the OIDN buffers are sized
// by info().format(), but plane.bounds() is NOT clamped to the format — Nuke hands
// over a larger plane whenever an upstream node expands the bounding box. Indexing
// the buffer with raw plane coordinates then reads past its end. That is a heap
// out-of-bounds read, and because it corrupts allocator state rather than faulting
// immediately, it surfaces as a segfault somewhere unrelated several frames later.
//
// Anything outside the buffer is written as 0 rather than skipped, so the output is
// deterministic instead of inheriting whatever the plane held.
void writeChannelFromBuffer(ImagePlane &plane, int planeIdx,
							const float *src, unsigned int width, unsigned int height,
							int srcChans, int srcChan)
{
	const Box b = plane.bounds();
	const int px = b.x(), py = b.y(), pw = b.w(), ph = b.h();
	float *out = &plane.writable()[plane.chanStride() * planeIdx];

	for (int j = 0; j < ph; j++)
	{
		const int sy = py + j;
		const bool rowInside = (sy >= 0 && sy < (int)height);
		for (int i = 0; i < pw; i++)
		{
			const int sx = px + i;
			const bool inside = rowInside && sx >= 0 && sx < (int)width;
			out[(size_t)j * pw + i] =
				inside ? src[((size_t)sy * width + sx) * srcChans + srcChan] : 0.f;
		}
	}
}

// Index of `target` within a plane's channel list, or -1.
int planeChannelIndex(const ImagePlane &plane, Channel target)
{
	int idx = 0;
	foreach (z, plane.channels())
	{
		if (z == target)
			return idx;
		idx++;
	}
	return -1;
}

void flipRows(float* buffer, unsigned int width, unsigned int height, int channels)
{
	const size_t rowFloats = (size_t)width * channels;
	for (unsigned int row = 0; row < height / 2; row++)
	{
		float* top = buffer + row * rowFloats;
		float* bottom = buffer + (size_t)(height - 1 - row) * rowFloats;
		std::swap_ranges(top, top + rowFloats, bottom);
	}
}

} // namespace denoiser
