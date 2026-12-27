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
#include "arm7_clock.h"
#include "hw/aica/dsp.h"
#include "hw/aica/sgc_if.h"
#include "oslib/oslib.h"

namespace aica::arm
{

u64 busySlots[2];

static u64 rotateLeft(u64 v, int n) {
	return (v << n) | (v >> (64 - n));
}

static bool usesMemory(u64 steps, int step) {
	return (steps >> (step / 2)) & 1;
}

static void addBusySlot(int cycle, bool busy) {
	busySlots[(cycle >> 2) & 1] |= (u64)busy << (cycle >> 3);
}

void updateBusySlots()
{
	const u64 evenSteps = dsp::memoryUse(false);
	const u64 oddSteps = dsp::memoryUse(true);
	// Voice v uses the memory at cycle 8 + 8v, DSP step s at 64 + 4s
	busySlots[0] = rotateLeft(sgc::memoryUse(), 1) | rotateLeft(evenSteps, 8);
	busySlots[1] = rotateLeft(oddSteps, 8);

	// Near the end of a sample, four DSP steps take a second slot. This was
	// fitted to measurements on a Dreamcast. Why the chip does it is unknown.
	addBusySlot(0, usesMemory(oddSteps, 109));
	addBusySlot(500, usesMemory(evenSteps, 110) || usesMemory(oddSteps, 113));
	addBusySlot(504, usesMemory(oddSteps, 111));
}

// The entry of one slot. It only depends on the entries of the next two.
static u32 accessEnds(int slot, bool busy, u32 next, u32 afterNext)
{
	if (busy)
		return next;
	// The first access ends two slots later. The other three start from there.
	return (slot + 2) | (afterNext << 8);
}

const u32 *cachedAccessEnds()
{
	// An instruction that ends too late still looks up its last accesses.
	// They start up to three slots after the sample.
	static u32 table[NEXT_SAMPLE_SLOT + 4];
	static u64 previous[2];
	static bool initialized;
	u64 changed = (previous[0] ^ busySlots[0]) | (previous[1] ^ busySlots[1]);
	if (!initialized)
	{
		initialized = true;
		changed = ~0ull;
		std::fill(table + NEXT_SAMPLE_SLOT, std::end(table), (NEXT_SAMPLE_SLOT + 2) * 0x01010101u);
	}
	if (changed == 0)
		return table;
	previous[0] = busySlots[0];
	previous[1] = busySlots[1];

	// An access can't cross the end of the sample.
	const u64 oddBusy = busySlots[1] | (1ull << 63);
	while (changed != 0)
	{
		// Work backwards from the last change. Each slot depends only on
		// the next two, so stop as soon as a pair stays the same.
		const int i = (changed >> 32) != 0 ? 32 + bitscanrev((u32)(changed >> 32)) : bitscanrev((u32)changed);
		int slot = SAMPLE_START_SLOT + 2 * i;
		u32 even = table[slot + 2];
		u32 odd = table[slot + 3];
		for (u64 bit = 1ull << i; bit != 0; bit >>= 1, slot -= 2)
		{
			changed &= ~bit;
			odd = accessEnds(slot + 1, oddBusy & bit, even, odd);
			even = accessEnds(slot, busySlots[0] & bit, odd, even);
			if (table[slot + 1] == odd && table[slot] == even)
				break;
			table[slot + 1] = odd;
			table[slot] = even;
		}
	}

	// Before cycle zero, use the end of the same mask, as findAccessEnd() does.
	// An access can't cross cycle zero, and waits for one sample at most.
	table[SAMPLE_START_SLOT - 1] = table[SAMPLE_START_SLOT];
	for (int i = SAMPLE_START_SLOT - 2; i >= 0; i--)
	{
		int end = i + 2;
		if (slotBusy(slotToCycle(i)))
			end = std::min<int>(table[i + 1] & 0xff, end + CYCLES_PER_SAMPLE / CYCLES_PER_SLOT);
		table[i] = end | (table[end] << 8);
	}
	return table;
}

} // namespace aica::arm
