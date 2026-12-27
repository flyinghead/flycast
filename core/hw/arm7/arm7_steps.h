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

// The interpreter needs these to work out most of the steps when it is compiled
#ifdef _MSC_VER
#define ALWAYS_INLINE __forceinline
#define NOINLINE __declspec(noinline)
#else
#define ALWAYS_INLINE inline __attribute__((always_inline))
#define NOINLINE __attribute__((noinline))
#endif

namespace aica::arm
{

// What an instruction spends its time on, in this order. A clock decides how long each step takes.
struct Steps
{
	int memory = 1;			// the fetch, and any data in sound RAM
	int registers = 0;		// data in AICA registers
	int internal = 0;		// no memory access
	int refetch = 0;		// after a jump
	bool hidden = false;	// takes no time, but interrupts are seen one step later

	// All in a row, so one lookup can cover them
	bool onlyMemory() const { return registers == 0 && internal == 0; }

	// The data is in AICA registers instead of sound RAM
	void useRegisters()
	{
		registers = memory - 1;
		memory = 1;
	}
};

inline bool isMultiply(u32 opcode) {	// MUL, MLA
	return (opcode & 0x0f0000f0) == 0x00000090;
}

inline bool isSwap(u32 opcode) {		// SWP
	return (opcode & 0x0fb00ff0) == 0x01000090;
}

inline bool isSoftwareInterrupt(u32 opcode) {	// SWI
	return (opcode & 0x0f000000) == 0x0f000000;
}

// The multiplier is used 8 bits at a time
inline int multiplySteps(u32 multiplier)
{
	if ((s32)multiplier < 0)
		multiplier = ~multiplier;
	return 1 + (multiplier > 0xff) + (multiplier > 0xffff) + (multiplier > 0xffffff);
}

// The group an instruction belongs to, such as loads or branches.
// The cases in stepsOf() say which number is which.
inline int instructionKind(u32 opcode) {
	return (opcode >> 25) & 7;
}

// The steps of an instruction whose condition is met. If it isn't, there is only the fetch: Steps().
// Data is assumed to be in sound RAM, and a multiply to take one internal step.
ALWAYS_INLINE Steps stepsOf(u32 opcode, int kind)
{
	const bool load = opcode & (1 << 20);
	const bool toPC = (opcode & 0xf000) == 0xf000;
	Steps steps;
	switch (kind)
	{
	case 0:	// calculations with registers, MUL, SWP
		if (isMultiply(opcode))
		{
			steps.internal = 1;
			steps.hidden = true;
			break;
		}
		if (isSwap(opcode))
		{
			steps.memory += 2;
			steps.hidden = true;
			break;
		}
		if (opcode & 0x10)	// shift by register
			steps.internal = 1;
		[[fallthrough]];
	case 1:	// calculations with a constant
		if (toPC && (opcode & 0x01800000) != 0x01000000)	// not for comparisons, MRS and MSR
			steps.refetch = 2;
		break;
	case 2:	// LDR, STR
	case 3:
		steps.memory += 1;
		steps.internal = load;
		if (load && toPC)
			steps.refetch = 2;
		break;
	case 4:	// LDM, STM
		steps.memory += cpuBitsSet[opcode & 0xff] + cpuBitsSet[(opcode >> 8) & 0xff];
		steps.internal = load;
		if (load && (opcode & 0x8000))
			steps.refetch = 2;
		break;
	default:	// B, BL, SWI
		steps.refetch = 2;
		break;
	}
	return steps;
}

inline Steps stepsOf(u32 opcode) {
	return stepsOf(opcode, instructionKind(opcode));
}

// SlotClock and the recompiler's CompiledSlotClock both take the steps from here
template<class Clock>
ALWAYS_INLINE void takeSteps(Clock& clock, const Steps& steps)
{
	if (steps.onlyMemory())
	{
		clock.access(steps.memory + steps.refetch);
	}
	else
	{
		clock.access(steps.memory);
		clock.registerAccess(steps.registers);
		clock.internal(steps.internal);
		clock.access(steps.refetch);
	}
	if (steps.hidden)
		clock.hidden();
}

} // namespace aica::arm
