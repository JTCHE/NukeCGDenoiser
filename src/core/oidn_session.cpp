#include "oidn_session.h"

#include "idle_timer.h"
#include "oidn_device.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <chrono>

namespace denoiser {
namespace oidn_session {
namespace {

constexpr unsigned kIdleReleaseSeconds = 30;

// Never destroyed at exit: releasing OIDN objects at DLL unload can call into a
// device library that is already gone.
Session* g_session = nullptr;
std::chrono::steady_clock::time_point g_lastUsed;

// An SRWLOCK, not std::mutex: a std::mutex built with VS 17.10+ crashes when the
// host (Nuke) has already loaded an older msvcp140.dll.
#ifdef _WIN32
SRWLOCK g_lock = SRWLOCK_INIT;
#else
pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

bool progress(void* userData, double)
{
	const Session* session = static_cast<const Session*>(userData);
	return !(session->cancelled && session->cancelled());
}

oidn::FilterRef newFilter(Session& session)
{
	device::Lock lock;
	oidn::FilterRef filter = device::ref().newFilter("RT");
	filter.setProgressMonitorFunction(progress, &session);
	return filter;
}

oidn::FilterRef newPrefilter(Session& session, const char* image, oidn::BufferRef& buffer)
{
	oidn::FilterRef filter = newFilter(session);
	const Key& key = session.key;
	filter.setImage(image, buffer, oidn::Format::Float3, key.width, key.height);
	filter.setImage("output", buffer, oidn::Format::Float3, key.width, key.height);
	filter.set("quality", key.quality);
	filter.commit();
	return filter;
}

void build(Session& session)
{
	const Key& key = session.key;
	const size_t bytes = (size_t)key.width * key.height * 3 * sizeof(float);
	{
		// Device storage: the host never touches these. Default storage on CUDA is
		// managed memory, which crashed (0xC0000006) when the CPU touched it while
		// another node's kernel ran, and it is about 6x slower.
		device::Lock lock;
		session.color = device::ref().newBuffer(bytes, oidn::Storage::Device);
		session.output = device::ref().newBuffer(bytes, oidn::Storage::Device);
		if (key.albedo)
			session.albedo = device::ref().newBuffer(bytes, oidn::Storage::Device);
		if (key.normal)
			session.normal = device::ref().newBuffer(bytes, oidn::Storage::Device);
	}
	session.filter = newFilter(session);
	oidn::FilterRef& filter = session.filter;
	filter.setImage("color", session.color, oidn::Format::Float3, key.width, key.height);
	filter.setImage("output", session.output, oidn::Format::Float3, key.width, key.height);
	if (key.albedo)
		filter.setImage("albedo", session.albedo, oidn::Format::Float3, key.width, key.height);
	if (key.normal)
		filter.setImage("normal", session.normal, oidn::Format::Float3, key.width, key.height);
	filter.set("hdr", key.hdr);
	// cleanAux is a promise that albedo/normal are noise-free, not a cleaning step:
	// with it on, aux noise is copied into the result. It is only true when the
	// prefilters below have denoised the aux buffers first (OIDN README, "cleanAux").
	filter.set("cleanAux", key.cleanAux && (key.albedo || key.normal));
	if (key.maxMemoryMegabytes > 0)
		filter.set("maxMemoryMB", key.maxMemoryMegabytes);
	filter.set("quality", key.quality);
	filter.commit();
	if (key.cleanAux && key.albedo)
		session.albedoPrefilter = newPrefilter(session, "albedo", session.albedo);
	if (key.cleanAux && key.normal)
		session.normalPrefilter = newPrefilter(session, "normal", session.normal);
}

void drop()
{
	delete g_session;
	g_session = nullptr;
}

void releaseWhenIdle()
{
	Lock guard;
	// A render that ran while this waited for the Lock restarted the countdown.
	if (!g_session || std::chrono::steady_clock::now() - g_lastUsed < std::chrono::seconds(kIdleReleaseSeconds))
		return;
	drop();
}

} // namespace

bool Key::operator==(const Key& other) const
{
	return deviceGeneration == other.deviceGeneration && width == other.width && height == other.height &&
		   albedo == other.albedo && normal == other.normal && hdr == other.hdr &&
		   cleanAux == other.cleanAux && quality == other.quality &&
		   maxMemoryMegabytes == other.maxMemoryMegabytes;
}

#ifdef _WIN32
Lock::Lock() { AcquireSRWLockExclusive(&g_lock); }
Lock::~Lock() { ReleaseSRWLockExclusive(&g_lock); }
#else
Lock::Lock() { pthread_mutex_lock(&g_lock); }
Lock::~Lock() { pthread_mutex_unlock(&g_lock); }
#endif

Session& get(const Key& key)
{
	if (g_session && g_session->key == key)
		return *g_session;
	// Free the old session first: its memory counts against the new one.
	drop();
	g_session = new Session();
	g_session->key = key;
	build(*g_session);
	return *g_session;
}

oidn::FilterRef& alphaFilter(Session& session)
{
	if (session.alphaFilter)
		return session.alphaFilter;
	const Key& key = session.key;
	session.alphaFilter = newFilter(session);
	session.alphaFilter.setImage("color", session.color, oidn::Format::Float3, key.width, key.height);
	session.alphaFilter.setImage("output", session.output, oidn::Format::Float3, key.width, key.height);
	session.alphaFilter.set("hdr", key.hdr);
	session.alphaFilter.set("quality", key.quality);
	session.alphaFilter.commit();
	return session.alphaFilter;
}

void scheduleIdleRelease()
{
	// Never destroyed, like the session it releases.
	static IdleTimer* timer = new IdleTimer(releaseWhenIdle);
	g_lastUsed = std::chrono::steady_clock::now();
	timer->restart(kIdleReleaseSeconds);
}

} // namespace oidn_session
} // namespace denoiser
