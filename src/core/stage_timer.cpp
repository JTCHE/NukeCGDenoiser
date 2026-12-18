#include "stage_timer.h"

#include <cstdio>
#include <cstdlib>

namespace denoiser {

StageTimer::StageTimer(const char* label)
	: m_enabled(std::getenv("DENOISER_PROFILE") != nullptr), m_label(label),
	  m_start(Clock::now()), m_last(m_start)
{
}

void StageTimer::mark(const char* stage)
{
	if (!m_enabled)
		return;
	const Clock::time_point now = Clock::now();
	m_stages.emplace_back(stage, std::chrono::duration<double, std::milli>(now - m_last).count());
	m_last = now;
}

StageTimer::~StageTimer()
{
	if (!m_enabled)
		return;
	std::string line = "[profile] " + m_label;
	char text[96];
	for (const auto& stage : m_stages)
	{
		std::snprintf(text, sizeof(text), " %s=%.2f", stage.first.c_str(), stage.second);
		line += text;
	}
	std::snprintf(text, sizeof(text), " total=%.2f ms",
				  std::chrono::duration<double, std::milli>(Clock::now() - m_start).count());
	line += text;
	std::fprintf(stderr, "%s\n", line.c_str());
}

} // namespace denoiser
