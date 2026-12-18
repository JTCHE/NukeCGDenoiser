// Runs a release callback once nothing has used a cached resource for a while.
//
// The denoiser sessions keep GPU memory between frames; this hands it back when
// Nuke goes idle, so a renderer sharing the GPU gets it. Windows only for now:
// elsewhere restart() does nothing and the memory stays until the next rebuild.
#pragma once

namespace denoiser {

class IdleTimer
{
public:
	// `release` runs on a pool thread and must take its own locks.
	explicit IdleTimer(void (*release)());
	IdleTimer(const IdleTimer&) = delete;
	IdleTimer& operator=(const IdleTimer&) = delete;

	// Starts the countdown again: `release` runs `seconds` after the last call.
	void restart(unsigned seconds);

private:
	void (*m_release)();
	void* m_timer = nullptr;
};

} // namespace denoiser
