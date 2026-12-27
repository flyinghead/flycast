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
#include "arm7.h"
#include "arm7_steps.h"
#include "arm7_timing.h"

#include <algorithm>

namespace aica::arm
{

// Bit n: a voice or the DSP uses the sound memory at cycle 8n, or 8n + 4
extern u64 busySlots[2];

// Call it at the start of each sample
void updateBusySlots();

inline bool slotBusy(int cycle) {
	return (busySlots[(cycle >> 2) & 1] >> ((cycle >> 3) & 63)) & 1;
}

// The reference: when does an access that wants to start now end?
// Voices and the DSP go first. If they take every slot, go on after a whole sample.
inline int findAccessEnd(int now)
{
	for (const int last = now + CYCLES_PER_SAMPLE; ; now += CYCLES_PER_SLOT)
	{
		// an access can't cross the end of a sample
		if (now < 0 && now + ACCESS_CYCLES > 0)
			now = 0;
		else if (now < CYCLES_PER_SAMPLE && now + ACCESS_CYCLES > CYCLES_PER_SAMPLE)
			now = CYCLES_PER_SAMPLE;
		if (now >= last || !slotBusy(now))
			return now + ACCESS_CYCLES;
	}
}

// The answers of findAccessEnd() for this sample, saved. It works them out again if busySlots
// has changed. [t] is for accesses that start at slot t. Each byte gives the end of one, two,
// three or four of them in a row, as a slot. If that is after the end of the sample, the byte
// only says so: any slot from NEXT_SAMPLE_SLOT on.
const u32 *cachedAccessEnds();

// The answer of findAccessEnd() for the last of count accesses in a row, up to four
inline int cachedAccessEnd(const u32 *cachedEnds, int now, int count) {
	return slotToCycle((cachedEnds[cycleToSlot(now)] >> (8 * count - 8)) & 0xff);
}

// Where the ARM7 is, and when its last two steps started: an interrupt looks back that far.
// SlotClock counts cycles. The recompiler's CompiledSlotClock counts slots, in registers.
template<class Time>
class StepClock
{
protected:
	Time now;
	Time lastStep;
	Time previousStep;

	StepClock(Time now, Time lastStep, Time previousStep) : now(now), lastStep(lastStep), previousStep(previousStep) {}

	void step(Time start, Time end)
	{
		previousStep = lastStep;
		lastStep = start;
		now = end;
	}

public:
	void hidden() { step(now, now); }
};

// The rules for how long each step takes, as measured on a Dreamcast. It gives the same times
// with and without the cache, but the cache doesn't know the rules around cycle zero.
// useCache looks like it could be a normal bool, but that made the
// interpreter about 65% slower on a Mac (M2).
template<bool useCache>
class SlotClock : public StepClock<int>
{
	Timing& t;
	const u32 *cachedEnds;
	bool afterInternal;
	bool offGrid;

	// An internal step that ends right at the start of a sample takes longer if the accesses were off the 8 cycle grid
	void waitAfterInternal()
	{
		if (now == 0 && afterInternal && offGrid)
			now += CYCLES_PER_SLOT;
	}

public:
	SlotClock(Timing& t, const u32 *cachedEnds)
		: StepClock(t.now, t.lastStep, t.previousStep), t(t), cachedEnds(cachedEnds),
		  afterInternal(t.internal), offGrid(t.offGrid) {}

	// Sound RAM
	void access(int count)
	{
		while (count > 0)
		{
			if (useCache)
			{
				// Only the last two are needed
				const int first = now;
				const int n = std::min(count, 4);
				if (n > 1)
					accessUntil(cachedAccessEnd(cachedEnds, first, n - 1));
				accessUntil(cachedAccessEnd(cachedEnds, first, n));
				count -= 4;		// not n: the compiler then sees that a short row needs no loop
			}
			else
			{
				waitAfterInternal();
				accessUntil(findAccessEnd(now));
				count--;
			}
		}
	}

	// The voices and the DSP only use sound RAM, so there is no wait
	void registerAccess(int count)
	{
		for (; count > 0; count--)
		{
			if (!useCache)
			{
				waitAfterInternal();
				if (now < 0 && now + ACCESS_CYCLES > 0)
					now = 0;
			}
			// Stay in the cache if the instruction doesn't fit any more
			step(now, std::min(now + ACCESS_CYCLES, CYCLES_PER_SAMPLE));
			afterInternal = offGrid = false;
		}
	}

	void internal(int count)
	{
		for (; count > 0; count--)
		{
			if (!useCache)
				waitAfterInternal();
			step(now, now + INTERNAL_CYCLES);
			afterInternal = true;
		}
	}

	bool fits() const { return now <= LAST_INSTRUCTION_CYCLE; }

	void commit()
	{
		t.now = now;
		t.lastStep = lastStep;
		t.previousStep = previousStep;
		// Only read around cycle zero
		t.internal = !useCache && afterInternal;
		if (!useCache)
			t.offGrid = offGrid;
	}

private:
	void accessUntil(int end)
	{
		step(end - ACCESS_CYCLES, end);
		afterInternal = false;
		offGrid = (end & 7) != 0;
	}
};

inline bool canUseCache(const Timing& t) {
	return t.now > 0 && t.now <= LAST_INSTRUCTION_CYCLE;
}

// With only sound RAM, and no internal step before, the cache is right around cycle zero too
inline bool cacheIsRightAtStart(const Timing& t, const Steps& steps) {
	return t.now >= slotToCycle(0) && t.now <= 0 && !t.internal && steps.onlyMemory();
}

} // namespace aica::arm
