#pragma once

#include "hw/sh4/sh4_core.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/mem/addrspace.h"

namespace sh4
{
// MOV.L @Rm,Rn ; CMP/EQ or TST ; BT/BF to the MOV.L (no delay slot).
// Only consider an iteration that leaves both Rn and T unchanged.
inline bool stablePoll(const Sh4Context& ctx)
{
	const u32 pc = ctx.pc;
	if (mmu::enabled() || (pc & 1) || pc < 0x8c000000 || pc > 0x8cfffffa)
		return false;
	const u16 load = addrspace::read16(pc);
	if ((load & 0xf00f) != 0x6002)
		return false;
	const u32 m = (load >> 4) & 15;
	const u32 n = (load >> 8) & 15;
	const u32 address = ctx.r[m];
	if (m == n || (address & 3) || address < 0x8c000000 || address > 0x8cfffffc)
		return false;
	const u16 op = addrspace::read16(pc + 2);
	const u32 x = (op >> 8) & 15;
	const u32 y = (op >> 4) & 15;
	if (x != n && y != n)
		return false;
	bool t;
	switch (op & 0xf00f)
	{
	case 0x3000: t = ctx.r[x] == ctx.r[y]; break;
	case 0x2008: t = (ctx.r[x] & ctx.r[y]) == 0; break;
	default: return false;
	}
	return t == ctx.sr.T && addrspace::read16(pc + 4) == (t ? 0x89fc : 0x8bfc)
			&& addrspace::read32(address) == ctx.r[n];
}

inline int updatePollingLoop()
{
	int result = UpdateSystem_INTC();
	// Recheck code, data and interrupt state after every scheduler slice.
	for (int i = 0; i < 64 && result == 0 && Sh4cntx.CpuRunning && !Sh4cntx.interrupt_pend; ++i)
	{
		if (!stablePoll(Sh4cntx))
			break;
		result = UpdateSystem_INTC();
	}
	return result;
}
}
