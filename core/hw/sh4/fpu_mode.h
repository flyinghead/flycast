/*
	Copyright 2026 Edward Li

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
#include "cfg/option.h"
#include "log/Log.h"
#include <algorithm>

// How the recompilers do the SH4's floating point.
// Machines that play together tell each other the number of the newest mode they know, and all use the lowest of these
enum class FpuMode
{
	// The fastest way on this machine. Not for netplay
	HostNative = -1,

	// Only for compatibility: GGPO with older versions of Flycast.
	// Follows what GGPO games on x64 have always done: multiply-add in two steps.
	// x64 and ARM still differ in NaNs, denormal inputs and the cycle count.
	// Don't fix that here, or x64 no longer matches the older versions
	NetplayLegacy = 0,

	// For all new netplay. The same results on every machine:
	// - multiply-add rounds once
	// - every NaN result is 7fc00000, or 7ff80000 00000000 in double precision
	// - when denormal results are flushed to zero, denormal inputs count as zero too
	// - the same cycle count, so that interrupts come at the same point
	// Must never change once released: other versions of Flycast count on it.
	// New rules need a new mode, and this one stays
	NetplayStandard = 1,
};

// The newest mode that this Flycast knows. The x86 recompiler can't do NetplayStandard
constexpr int NEWEST_NETPLAY_MODE = (int)(HOST_CPU == CPU_X86 ? FpuMode::NetplayLegacy : FpuMode::NetplayStandard);

// What all players agreed on
inline FpuMode netplayFpuMode = FpuMode::NetplayLegacy;

// Must be called before the game starts, because its code is compiled for one mode
static inline void setNetplayFpuMode(int newestOfOthers) {
	netplayFpuMode = (FpuMode)std::min(newestOfOthers, NEWEST_NETPLAY_MODE);
	NOTICE_LOG(NETWORK, "FPU mode: %d", (int)netplayFpuMode);
}

static inline FpuMode getFpuMode() {
	return config::GGPOEnable || config::NetworkEnable ? netplayFpuMode : FpuMode::HostNative;
}
