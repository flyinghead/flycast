/*
	Copyright 2026 flyinghead

	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
*/
#include "frame_pacer.h"

#include <thread>

#if defined(_WIN32) && !defined(TARGET_UWP)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
#endif

namespace {

inline void cpuRelax()
{
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
	_mm_pause();
#elif defined(__i386__) || defined(__x86_64__)
	__builtin_ia32_pause();
#elif defined(_MSC_VER) && defined(_M_ARM64)
	__yield();
#elif defined(__aarch64__) || defined(__arm__)
	__asm__ __volatile__("yield" ::: "memory");
#else
	std::this_thread::yield();
#endif
}

} // namespace

FramePacer::FramePacer()
{
#if defined(_WIN32) && !defined(TARGET_UWP)
	// Available on Windows 10 1803+ and Windows 11; returns nullptr on older
	// Windows versions, where waitUntil() cleanly falls back to sleep_for.
	highResTimer = CreateWaitableTimerExW(nullptr, nullptr,
			CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif
}

FramePacer::~FramePacer()
{
#if defined(_WIN32) && !defined(TARGET_UWP)
	if (highResTimer != nullptr)
	{
		CloseHandle(static_cast<HANDLE>(highResTimer));
		highResTimer = nullptr;
	}
#endif
}

void FramePacer::reset()
{
	active = false;
	anchorEmuCycles = 0;
	anchorWallTime = {};
	lastEmuCycles = 0;
	lastEpoch = 0;
}

void FramePacer::rebase(u64 emuCycles, u32 epoch, TimePoint now)
{
	active = true;
	anchorEmuCycles = emuCycles;
	anchorWallTime = now;
	lastEmuCycles = emuCycles;
	lastEpoch = epoch;
}

FramePacer::TimePoint FramePacer::nextDeadline(u64 emuCycles, u32 epoch, TimePoint now)
{
	if (!active || epoch != lastEpoch || emuCycles < lastEmuCycles)
	{
		rebase(emuCycles, epoch, now);
		return now;
	}

	const u64 deltaFromLast = emuCycles - lastEmuCycles;
	if (deltaFromLast == 0)
		return now;

	if (deltaFromLast > MAX_FRAME_CYCLES)
	{
		rebase(emuCycles, epoch, now);
		return now;
	}

	lastEmuCycles = emuCycles;

	// Fold whole seconds into the anchor so the remaining cycle count stays
	// below CYCLES_PER_SECOND (< 2e8) and never overflows 64-bit ns math.
	u64 elapsedCycles = emuCycles - anchorEmuCycles;
	if (elapsedCycles >= CYCLES_PER_SECOND)
	{
		const u64 wholeSeconds = elapsedCycles / CYCLES_PER_SECOND;
		anchorEmuCycles += wholeSeconds * CYCLES_PER_SECOND;
		anchorWallTime += std::chrono::seconds(wholeSeconds);
		elapsedCycles = emuCycles - anchorEmuCycles;
	}

	const Duration offsetNs((elapsedCycles * 1'000'000'000ULL) / CYCLES_PER_SECOND);
	const TimePoint target = anchorWallTime + offsetNs;

	if (now > target)
	{
		if (now - target > MAX_LATE_TOLERANCE)
		{
			// Genuinely late frame (slow frame, OS stall, suspend/resume, or
			// audio backpressure). Rebase to avoid a fast-forward catch-up burst.
			rebase(emuCycles, epoch, now);
		}
		return now;
	}

	return target;
}

void FramePacer::waitUntil(TimePoint target) const
{
	// Leave a small margin for a spin-wait tail to absorb OS timer wakeup jitter
	// (~0.5-1 ms on Windows high-resolution waitable timers and POSIX nanosleep).
	constexpr auto SPIN_MARGIN = std::chrono::microseconds(1500);
	constexpr auto MIN_OS_SLEEP = std::chrono::microseconds(100);

	while (true)
	{
		const TimePoint now = Clock::now();
		if (now >= target)
			return;
		const auto remaining = target - now;
		if (remaining <= SPIN_MARGIN + MIN_OS_SLEEP)
			break;

		const auto sleepDuration = remaining - SPIN_MARGIN;
#if defined(_WIN32) && !defined(TARGET_UWP)
		if (highResTimer != nullptr)
		{
			const LONGLONG ticks100ns = std::chrono::duration_cast<std::chrono::nanoseconds>(sleepDuration).count() / 100;
			if (ticks100ns > 0)
			{
				LARGE_INTEGER dueTime {};
				dueTime.QuadPart = -ticks100ns;
				if (SetWaitableTimer(static_cast<HANDLE>(highResTimer), &dueTime, 0, nullptr, nullptr, FALSE))
				{
					WaitForSingleObject(static_cast<HANDLE>(highResTimer), INFINITE);
					continue;
				}
			}
		}
#endif
		std::this_thread::sleep_for(sleepDuration);
	}

	while (Clock::now() < target)
		cpuRelax();
}

void FramePacer::pace(u64 emuCycles, u32 epoch)
{
	const TimePoint now = Clock::now();
	const TimePoint target = nextDeadline(emuCycles, epoch, now);
	if (target > now)
		waitUntil(target);
}
