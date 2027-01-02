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

// How the recompilers do the SH4's floating point
enum class FpuMode
{
	// The fastest way on this machine
	HostNative,
	// Follows what GGPO games on x64 have always done: multiply-add in two steps.
	// Must never change: other versions of Flycast count on the same results
	NetplayLegacy,
};

static inline FpuMode getFpuMode() {
	return config::GGPOEnable || config::NetworkEnable ? FpuMode::NetplayLegacy : FpuMode::HostNative;
}
