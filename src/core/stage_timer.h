// Per-stage wall-clock timing for profiling, printed to stderr as one line.
//
// Off unless the DENOISER_PROFILE environment variable is set, so the render path
// pays one getenv per frame. GPU stages must be synchronised before mark() for
// their times to mean anything; callers do that only when enabled() is true.
#pragma once

#include <chrono>
#include <string>
#include <vector>

namespace denoiser {

class StageTimer
{
public:
	explicit StageTimer(const char* label);
	~StageTimer();
	StageTimer(const StageTimer&) = delete;
	StageTimer& operator=(const StageTimer&) = delete;

	bool enabled() const { return m_enabled; }
	// Records the time since the previous mark (or construction) under `stage`.
	void mark(const char* stage);

private:
	using Clock = std::chrono::steady_clock;
	bool m_enabled;
	std::string m_label;
	Clock::time_point m_start;
	Clock::time_point m_last;
	std::vector<std::pair<std::string, double>> m_stages;
};

} // namespace denoiser
