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
#pragma once
#include "types.h"

#include <chrono>

// Paces frame presentation to the emulated SH4/SPG timeline when VSync is disabled.
// Without VSync, graphics APIs present immediately and emulation would otherwise
// burst forward on coarse audio-buffer callback boundaries (e.g. 23.2 ms for SDL2),
// producing severe frame-time jitter despite a nominal 60 FPS average.
class FramePacer
{
public:
	using Clock = std::chrono::steady_clock;
	using TimePoint = Clock::time_point;
	using Duration = std::chrono::nanoseconds;

	// AICA generates one sample every 4535 SH4 cycles (core/hw/aica/aica.cpp)
	// and host audio backends consume at 44100 Hz. Matching this exact cycle
	// rate keeps emulated audio production aligned with the 44.1 kHz audio clock.
	static constexpr u64 CYCLES_PER_SECOND = 44100ULL * 4535ULL;

	// Clamp single-frame jumps above 250 ms (< 4 FPS) such as loading screens
	// or forward savestate loads so presentation never stalls.
	static constexpr u64 MAX_FRAME_CYCLES = CYCLES_PER_SECOND / 4;

	// Small wake overshoots (<= 2 ms) keep the anchor intact so long-term frame
	// rate does not sag; larger stalls rebase to avoid catch-up frame bursts.
	static constexpr Duration MAX_LATE_TOLERANCE = std::chrono::milliseconds(2);

	FramePacer();
	~FramePacer();

	FramePacer(const FramePacer&) = delete;
	FramePacer& operator=(const FramePacer&) = delete;

	static constexpr bool shouldPace(bool guiOpen, bool vsync, bool limitFps,
			bool fastForward, bool ggpoActive)
	{
		return !guiOpen && !vsync && limitFps && !fastForward && !ggpoActive;
	}

	void reset();
	bool isActive() const { return active; }

	// Pure timing calculation: returns the wall-clock deadline (>= now) for
	// presenting the frame stamped with emuCycles/epoch, updating internal state.
	TimePoint nextDeadline(u64 emuCycles, u32 epoch, TimePoint now);

	// Waits with sub-millisecond precision until target using an OS
	// high-resolution timer followed by a short spin-wait tail.
	void waitUntil(TimePoint target) const;

	// Computes the deadline for emuCycles/epoch and waits until it is reached.
	void pace(u64 emuCycles, u32 epoch);

private:
	void rebase(u64 emuCycles, u32 epoch, TimePoint now);

	bool active = false;
	u64 anchorEmuCycles = 0;
	TimePoint anchorWallTime {};
	u64 lastEmuCycles = 0;
	u32 lastEpoch = 0;

#if defined(_WIN32) && !defined(TARGET_UWP)
	void *highResTimer = nullptr;
#endif
};
