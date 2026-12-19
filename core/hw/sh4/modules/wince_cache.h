#pragma once
#include "mmu.h"

namespace mmu::wince
{
// Shared with the ARM64 dispatcher. Only immutable copies of aligned 4 KiB
// translations get a P0 tag. The active LRU may also refer to a UTLB slot.
struct alignas(16) Mapping
{
	const TLB_Entry *entry = nullptr;
	u32 mask = 0;
	u32 base = 0;
	u32 tag = ~0u;
	u32 delta = 0;
	u32 generation = ~0u;
};
extern Mapping current;
extern Mapping instructions[256];
extern u32 generation;

inline Mapping& instructionSlot(u32 address)
{
	return instructions[((address >> 12) ^ (address >> 20)) & 255];
}

inline void rememberInstruction(u32 address)
{
	if ((address & 0x80000001u) || current.tag != ((address & ~4095u) | CCN_PTEH.ASID))
		return;
	auto& slot = instructionSlot(address);
	slot = current;
	slot.generation = generation;
}
}
