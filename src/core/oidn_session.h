// The OIDN filters and device buffers, kept between frames.
//
// Making the buffers and committing a filter costs 25 to 80 ms a frame, more than
// the denoise itself on a GPU, so one session lives across frames and renders and
// is rebuilt only when the device, the image size or a filter setting changes.
// After an idle while it frees its buffers and filters (see idle_timer.h).
#pragma once

#include <OpenImageDenoise/oidn.hpp>

#include <functional>

namespace denoiser {
namespace oidn_session {

struct Key
{
	unsigned deviceGeneration = 0;
	unsigned width = 0;
	unsigned height = 0;
	bool albedo = false;
	bool normal = false;
	bool hdr = true;
	bool cleanAux = false;
	oidn::Quality quality = oidn::Quality::Default;
	int maxMemoryMegabytes = 0;

	bool operator==(const Key& other) const;
};

struct Session
{
	Key key;
	oidn::BufferRef color;
	oidn::BufferRef albedo;
	oidn::BufferRef normal;
	oidn::BufferRef output;
	oidn::FilterRef filter;
	// Alpha replicated into colour, denoised alone. Made on first use.
	oidn::FilterRef alphaFilter;
	// Denoise the guides in place before the beauty when cleanAux is on.
	oidn::FilterRef albedoPrefilter;
	oidn::FilterRef normalPrefilter;
	// Polled by every filter's progress monitor; set for each render.
	std::function<bool()> cancelled;
};

// Serialises use of the session. Hold it from building to the last read. Never
// take it while holding device::Lock (the session takes that one inside).
struct Lock
{
	Lock();
	~Lock();
	Lock(const Lock&) = delete;
	Lock& operator=(const Lock&) = delete;
};

// The session for `key`, built or rebuilt as needed. Caller holds a Lock. Filter
// errors surface through the device error, as for any OIDN call.
Session& get(const Key& key);

// The alpha filter, made on first use. Caller holds a Lock.
oidn::FilterRef& alphaFilter(Session& session);

// Restarts the idle countdown. Call after every render, still holding the Lock.
void scheduleIdleRelease();

} // namespace oidn_session
} // namespace denoiser
