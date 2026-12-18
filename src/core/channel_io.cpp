#include "channel_io.h"

#include <DDImage/ImagePlane.h>
#include <DDImage/Thread.h>

#include <algorithm>
#include <cstring>
#include <functional>

using namespace DD::Image;

namespace denoiser {
namespace {

// Rows per band: a multiple of the 16 and 32 line blocks EXR compresses in, so
// bands rarely decode the same block twice.
constexpr int kBandRows = 64;

struct BandJob
{
	int bandCount = 0;
	std::function<void(int band)> work;
};

void runBands(unsigned threadIndex, unsigned threadCount, void* data)
{
	const BandJob* job = static_cast<const BandJob*>(data);
	for (int band = (int)threadIndex; band < job->bandCount; band += (int)threadCount)
		job->work(band);
}

// Calls `work(band)` once for every kBandRows-row band of `bounds`, on Nuke's
// thread pool. Returns when every band is done.
void forEachBand(const Box& bounds, const std::function<void(const Box& band)>& work)
{
	BandJob job;
	job.bandCount = (bounds.h() + kBandRows - 1) / kBandRows;
	job.work = [&bounds, &work](int band)
	{
		const int bottom = bounds.y() + band * kBandRows;
		work(Box(bounds.x(), bottom, bounds.r(), std::min(bottom + kBandRows, bounds.t())));
	};
	const unsigned threadCount = std::max(1u, std::min(Thread::numThreads, (unsigned)job.bandCount));
	if (threadCount == 1 || !Thread::spawn(runBands, threadCount, &job))
	{
		runBands(0, 1, &job);
		return;
	}
	Thread::wait(&job);
}

} // namespace

bool fetchInterleaved(Op* op, const ChannelSet& channels, const Box& format,
                      float* destination, int channelCount, unsigned width, unsigned height,
                      Packing packing, RowOrder rowOrder)
{
	if (!destination || channelCount <= 0 || width == 0 || height == 0)
		return false;

	const size_t bufferBytes = (size_t)width * height * channelCount * sizeof(float);
	Iop* inputIop = dynamic_cast<Iop*>(op);
	if (!inputIop || channels.size() == 0)
	{
		std::memset(destination, 0, bufferBytes);
		return false;
	}

	// Deliberately no tryValidate() — validating is graph-mutating and this
	// runs on a render thread. Nuke has already validated every op input by the
	// time renderStripe is reached. If one somehow was not, info() yields an empty
	// box, the intersect below fails and we report "no pixels" rather than crash.
	Box imageBounds = inputIop->info();
	imageBounds.intersect(format);
	if (imageBounds.w() <= 0 || imageBounds.h() <= 0)
	{
		std::memset(destination, 0, bufferBytes);
		return false;
	}

	// Slot of each channel in the destination pixel, -1 = not copied.
	std::vector<int> slots;
	int planeIndex = 0;
	foreach (z, channels)
	{
		const int slot = (packing == Packing::ByColourIndex) ? (int)colourIndex(z) : planeIndex;
		slots.push_back(slot < channelCount ? slot : -1);
		planeIndex++;
	}
	std::vector<bool> slotFilled(channelCount, false);
	for (int slot : slots)
		if (slot >= 0)
			slotFilled[slot] = true;
	const bool coversFormat = imageBounds.x() == 0 && imageBounds.y() == 0 &&
							  imageBounds.r() == (int)width && imageBounds.t() == (int)height;
	if (!coversFormat || std::find(slotFilled.begin(), slotFilled.end(), false) != slotFilled.end())
		std::memset(destination, 0, bufferBytes);

	// Deliberately no request() here. Requesting is a graph-mutating operation and
	// this runs on a render thread: doing it against the split (other-frame) inputs
	// from several threads at once is a data race that segfaults reproducibly under
	// `nuke.execute`. Everything this function needs is already declared up front in
	// DenoiserIop::getRequests(), which is the one place allowed to ask for pixels.
	forEachBand(imageBounds, [&](const Box& band)
	{
		ImagePlane bandPlane(band, false, channels, channels.size());
		inputIop->fetchPlane(bandPlane);
		const size_t channelStride = bandPlane.chanStride();
		const int bandWidth = band.w();
		for (size_t channel = 0; channel < slots.size(); channel++)
		{
			const int slot = slots[channel];
			if (slot < 0)
				continue;
			const float* source = &bandPlane.readable()[channelStride * channel];
			for (int row = 0; row < band.h(); row++)
			{
				const int bufferRow = band.y() + row;
				const int targetRow = rowOrder == RowOrder::TopDown ? (int)height - 1 - bufferRow : bufferRow;
				float* target = destination + ((size_t)targetRow * width + band.x()) * channelCount + slot;
				const float* sourceRow = source + (size_t)row * bandWidth;
				for (int column = 0; column < bandWidth; column++)
					target[(size_t)column * channelCount] = sourceRow[column];
			}
		}
	});
	return true;
}

void fetchPlaneInBands(Iop* iop, ImagePlane& plane)
{
	const Box bounds = plane.bounds();
	const int channelCount = (int)plane.channels().size();
	float* target = plane.writable();
	const size_t targetStride = plane.chanStride();
	forEachBand(bounds, [&](const Box& band)
	{
		ImagePlane bandPlane(band, false, plane.channels(), channelCount);
		iop->fetchPlane(bandPlane);
		const size_t bandFloats = (size_t)band.w() * band.h();
		const size_t offset = (size_t)(band.y() - bounds.y()) * bounds.w();
		for (int channel = 0; channel < channelCount; channel++)
			std::memcpy(target + targetStride * channel + offset,
						&bandPlane.readable()[bandPlane.chanStride() * channel],
						std::min(bandFloats, targetStride - offset) * sizeof(float));
	});
}

// Copies one channel out of a format-sized interleaved buffer into a plane channel.
//
// This is the single place allowed to make that transfer, because it is the one
// place that knows the two coordinate spaces disagree: the buffers are sized
// by info().format(), but plane.bounds() is NOT clamped to the format — Nuke hands
// over a larger plane whenever an upstream node expands the bounding box. Indexing
// the buffer with raw plane coordinates then reads past its end. That is a heap
// out-of-bounds read, and because it corrupts allocator state rather than faulting
// immediately, it surfaces as a segfault somewhere unrelated several frames later.
//
// Anything outside the buffer is written as 0 rather than skipped, so the output is
// deterministic instead of inheriting whatever the plane held.
void writeChannelFromBuffer(ImagePlane &plane, int planeIndex,
							const float *source, unsigned int width, unsigned int height,
							int sourceChannels, int sourceChannel, RowOrder rowOrder)
{
	const Box bounds = plane.bounds();
	const int planeWidth = bounds.w();
	float *target = &plane.writable()[plane.chanStride() * planeIndex];

	forEachBand(bounds, [&](const Box &band)
	{
		for (int bufferRow = band.y(); bufferRow < band.t(); bufferRow++)
		{
			const bool rowInside = (bufferRow >= 0 && bufferRow < (int)height);
			const int sourceRow = rowOrder == RowOrder::TopDown ? (int)height - 1 - bufferRow : bufferRow;
			float *targetRow = target + (size_t)(bufferRow - bounds.y()) * planeWidth;
			for (int column = 0; column < planeWidth; column++)
			{
				const int bufferColumn = bounds.x() + column;
				const bool inside = rowInside && bufferColumn >= 0 && bufferColumn < (int)width;
				targetRow[column] = inside
					? source[((size_t)sourceRow * width + bufferColumn) * sourceChannels + sourceChannel]
					: 0.f;
			}
		}
	});
}

// Index of `target` within a plane's channel list, or -1.
int planeChannelIndex(const ImagePlane &plane, Channel target)
{
	int index = 0;
	foreach (z, plane.channels())
	{
		if (z == target)
			return index;
		index++;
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
