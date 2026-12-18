#include "idle_timer.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace denoiser {

#ifdef _WIN32

namespace {

void CALLBACK onTimer(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER)
{
	reinterpret_cast<void (*)()>(context)();
}

} // namespace

IdleTimer::IdleTimer(void (*release)()) : m_release(release)
{
	m_timer = CreateThreadpoolTimer(onTimer, reinterpret_cast<PVOID>(release), nullptr);
}

void IdleTimer::restart(unsigned seconds)
{
	if (!m_timer)
		return;
	// Relative due time, negative, in 100 ns units. Re-setting replaces the pending one.
	const LONGLONG dueTicks = -(LONGLONG)seconds * 10000000LL;
	FILETIME due;
	due.dwLowDateTime = (DWORD)(dueTicks & 0xFFFFFFFF);
	due.dwHighDateTime = (DWORD)((ULONGLONG)dueTicks >> 32);
	SetThreadpoolTimer(static_cast<PTP_TIMER>(m_timer), &due, 0, 0);
}

#else

// ponytail: no idle release off Windows; add a timer thread if Mac/Linux users need the VRAM back.
IdleTimer::IdleTimer(void (*release)()) : m_release(release) {}
void IdleTimer::restart(unsigned) {}

#endif

} // namespace denoiser
