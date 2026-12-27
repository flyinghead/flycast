/*
	Copyright 2026 Edward Li

	This file is part of flycast.

    flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once

namespace aica::arm
{

// Measured on a Dreamcast. Cycles count from the start of the current sample.
// An instruction that would end after LAST_INSTRUCTION_CYCLE waits for the next one.
constexpr int CYCLES_PER_SAMPLE = 512;
constexpr int LAST_INSTRUCTION_CYCLE = 500;
constexpr int ACCESS_CYCLES = 8;       // includes instruction fetches
constexpr int INTERNAL_CYCLES = 4;
constexpr int FIQ_LINE_DELAY = 8;	// from a change of the line until a step can see it

// The access table and generated code count four-cycle slots. Reserve
// eight entries before cycle zero for work carried over from the last sample.
constexpr int CYCLES_PER_SLOT = 4;
constexpr int SAMPLE_START_SLOT = 8;

// For cycles in the table, including negative ones, bias the time
// before dividing so the interpreter can use an unsigned shift.
constexpr int cycleToSlot(int cycle) {
	return (static_cast<unsigned>(cycle) + SAMPLE_START_SLOT * CYCLES_PER_SLOT) / CYCLES_PER_SLOT;
}

constexpr int slotToCycle(int slot) {
	return (slot - SAMPLE_START_SLOT) * CYCLES_PER_SLOT;
}

constexpr int NEXT_SAMPLE_SLOT = cycleToSlot(CYCLES_PER_SAMPLE);
constexpr int LAST_END_SLOT = cycleToSlot(LAST_INSTRUCTION_CYCLE);

} // namespace aica::arm
