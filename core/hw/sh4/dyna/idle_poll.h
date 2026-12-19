#pragma once

#include "hw/sh4/sh4_core.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/mem/addrspace.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/dyna/blockmanager.h"
#include <array>

namespace sh4
{
// MOV.L @Rm,Rn ; integer comparison or TST ; BT/BF to the MOV.L (no delay slot).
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
	case 0x3002: t = ctx.r[x] >= ctx.r[y]; break;
	case 0x3003: t = (s32)ctx.r[x] >= (s32)ctx.r[y]; break;
	case 0x3006: t = ctx.r[x] > ctx.r[y]; break;
	case 0x3007: t = (s32)ctx.r[x] > (s32)ctx.r[y]; break;
	case 0x2008: t = (ctx.r[x] & ctx.r[y]) == 0; break;
	default: return false;
	}
	return t == ctx.sr.T && addrspace::read16(pc + 4) == (t ? 0x89fc : 0x8bfc)
			&& addrspace::read32(address) == ctx.r[n];
}

namespace poll
{
// SDK wait patterns from EasyCast. Restrict all reads and the timeout store
// to aligned, untranslated main RAM. Never speculate on device registers.
inline bool isRam(u32 a) { return a >= 0x8c000000 && a < 0x8d000000; }
inline bool word(u32 a) { return isRam(a) && !(a & 3); }
static constexpr u16 LOOP_CODE[] = { 0x4D0B, 0xE407, 0x63F2, 0x6232, 0x72FF, 0x2322, 0x53F1, 0x6232,
								0x32E0, 0x8B03, 0x61F2, 0x6312, 0x2338, 0x8BF1 };
static constexpr u16 CALLEE_CODE[] = { 0x4F22, 0x7FF8, 0x6243, 0xD30E, 0x4208, 0x2F42, 0x4200, 0x323C,
								  0x6423, 0x1F21, 0x6122, 0x410B, 0x5441 };
inline bool match(u32 addr, const u16 *pat, size_t n)
{
	if ((addr & 1) || !isRam(addr) || !isRam(addr + 2 * n))
		return false;
	for (size_t i = 0; i < n; i++)
		if (addrspace::read16(addr + 2 * i) != pat[i])
			return false;
	return true;
}

// pc of one of the loop's three blocks -> loop head, 0 if pc is not in such a loop
inline u32 loopHead(u32 pc)
{
	if (!isRam(pc) || (pc & 1))
		return 0;
	u16 op = addrspace::read16(pc);
	u32 head = op == LOOP_CODE[0] ? pc : op == LOOP_CODE[2] ? pc - 4 : op == LOOP_CODE[10] ? pc - 20 : 0;
	return head != 0 && match(head, LOOP_CODE, sizeof(LOOP_CODE) / sizeof(LOOP_CODE[0])) ? head : 0;
}

// callee (R13) must be the table-call helper and table slot 7 an empty function (rts / nop)
inline bool calleeIsIdle(u32 callee, u32 &func)
{
	if (!match(callee, CALLEE_CODE, sizeof(CALLEE_CODE) / sizeof(CALLEE_CODE[0])))
		return false;
	u32 lit = ((callee + 6) & ~3u) + 4 + 0x0E * 4;		// mov.l @(0x0E,PC),R3 at callee+6
	if (!word(lit))
		return false;
	u32 table = addrspace::read32(lit);
	if (!word(table) || !word(table + 7 * 8))
		return false;
	func = addrspace::read32(table + 7 * 8);
	return !(func & 1) && isRam(func) && isRam(func + 2) && addrspace::read16(func) == 0x000B && addrspace::read16(func + 2) == 0x0009;
}

inline u32 blockCycles(u32 addr)
{
	RuntimeBlockInfoPtr b = bm_GetBlock(addr);
	return b ? b->guest_cycles : 0;
}

// cycles of one iteration as Flycast counts them (sum of the compiled blocks); 0 if a block is not compiled yet
inline u32 iterationCycles(u32 head, u32 callee, u32 func)
{
	u32 parts[] = { blockCycles(head), blockCycles(head + 4), blockCycles(head + 20),
					blockCycles(callee), blockCycles(callee + 0x1A), blockCycles(func) };
	u32 sum = 0;
	for (u32 p : parts) {
		if (p == 0)
			return 0;
		sum += p;
	}
	return sum;
}

// ---- kind 2 (0.2.0): Dreamcast SDK frame wait, byte-identical in Crazy Taxi, Sonic Adventure 2, Jet Set Radio,
// Shenmue. head+0: callback(arg) from a {func, arg} struct (must be rts/nop); head+8: exit if c > a + b + 1;
// head+0x20: loop while d != 0. a, b, c, d are RAM words that only interrupt handlers change; the loop writes nothing.
static constexpr u16 WAIT2_CODE[] = { 0xD321, 0x6232, 0x420B, 0x5431, 0xD120, 0x6312, 0xD020, 0x6202, 0xD11B, 0x323C,
									  0x7201, 0x6312, 0x3326, 0x8B01, 0xA004, 0x6CE3, 0xD318, 0x6232, 0x2228, 0x8BEB };

inline u32 pcLiteral(u32 pc) { return ((pc & ~3u) + 4 + (addrspace::read16(pc) & 0xFF) * 4); }

inline u32 wait2Head(u32 pc)
{
	if (!isRam(pc) || (pc & 1))
		return 0;
	u16 op = addrspace::read16(pc);
	u32 head = op == WAIT2_CODE[0] ? pc : op == WAIT2_CODE[4] ? pc - 8 : op == WAIT2_CODE[16] ? pc - 0x20 : 0;
	return head != 0 && match(head, WAIT2_CODE, sizeof(WAIT2_CODE) / sizeof(WAIT2_CODE[0])) ? head : 0;
}

struct Wait2 { u32 a, b, c, d; };
inline bool wait2Setup(u32 head, Wait2 &w)
{
	if (!word(pcLiteral(head)) || !word(pcLiteral(head + 8)) || !word(pcLiteral(head + 12))
			|| !word(pcLiteral(head + 16)) || !word(pcLiteral(head + 32)))
		return false;
	u32 cb = addrspace::read32(pcLiteral(head));
	if (!word(cb) || !word(cb + 4))
		return false;
	u32 func = addrspace::read32(cb);
	if ((func & 1) || !isRam(func) || !isRam(func + 2) || addrspace::read16(func) != 0x000B || addrspace::read16(func + 2) != 0x0009)
		return false;
	w.a = addrspace::read32(pcLiteral(head + 8));
	w.b = addrspace::read32(pcLiteral(head + 0xC));
	w.c = addrspace::read32(pcLiteral(head + 0x10));
	w.d = addrspace::read32(pcLiteral(head + 0x20));
	return word(w.a) && word(w.b) && word(w.c) && word(w.d);
}
// true while the game would keep looping
inline bool wait2Spins(const Wait2 &w)
{
	u32 limit = addrspace::read32(w.a) + addrspace::read32(w.b) + 1;
	return !(addrspace::read32(w.c) > limit) && addrspace::read32(w.d) != 0;
}

// Negative entries only suppress a shortcut. Recheck even cold PCs after
// a bounded interval, since the guest can replace code in place.
inline bool candidate(u32 pc)
{
	if (!isRam(pc) || (pc & 1))
		return false;
	struct Entry { u32 pc = 0; unsigned left = 0; };
	static thread_local std::array<Entry, 256> misses{};
	auto& m = misses[(pc >> 1) & 255];
	if (m.pc == pc && m.left)
	{
		--m.left;
		return false;
	}
	const u16 op = addrspace::read16(pc);
	if ((op & 0xf00f) == 0x6002 || op == LOOP_CODE[0] || op == LOOP_CODE[2] || op == LOOP_CODE[10]
			|| op == WAIT2_CODE[0] || op == WAIT2_CODE[4] || op == WAIT2_CODE[16])
		return true;
	m = {pc, 64};
	return false;
}

inline bool decrementTimeout(u32 stack, u32 cycles, u32& carry)
{
	if (!word(stack) || !word(stack + 8) || cycles == 0 || addrspace::read32(stack) != stack + 8)
		return false;
	const u32 var = addrspace::read32(stack + 4);
	if (!word(var) || var == stack + 8 || addrspace::read32(var) != Sh4cntx.r[14])
		return false;
	const u32 count = addrspace::read32(stack + 8);
	const u32 total = carry + SH4_TIMESLICE;
	const u32 dec = total / cycles;
	if (count <= dec + 1)
		return false; // execute the exit in the guest
	addrspace::write32(stack + 8, count - dec);
	carry = total % cycles;
	return true;
}
}

inline int updatePollingLoop()
{
	using namespace poll;
	int result = UpdateSystem_INTC();
	const u32 pc = Sh4cntx.pc;
	if (result || mmu::enabled() || !Sh4cntx.CpuRunning || Sh4cntx.interrupt_pend || !candidate(pc))
		return result;

	const u32 timeout = loopHead(pc);
	const u32 frame = wait2Head(pc);
	u32 func = 0, cycles = 0, carry = 0;
	if (timeout)
	{
		if (!calleeIsIdle(Sh4cntx.r[13], func))
			return result;
		cycles = iterationCycles(timeout, Sh4cntx.r[13], func);
	}
	for (unsigned i = 0; i < 2048 && !result && Sh4cntx.CpuRunning && !Sh4cntx.interrupt_pend
			&& Sh4cntx.pc == pc && !mmu::enabled(); ++i)
	{
		if (timeout)
		{
			u32 callback;
			if (loopHead(pc) != timeout || !calleeIsIdle(Sh4cntx.r[13], callback) || callback != func
					|| !decrementTimeout(Sh4cntx.r[15], cycles, carry))
				break;
		}
		else if (frame)
		{
			Wait2 w;
			if (wait2Head(pc) != frame || !wait2Setup(frame, w) || !wait2Spins(w))
				break;
		}
		else if (!stablePoll(Sh4cntx))
			break;
		result = UpdateSystem_INTC();
	}
	return result;
}
}
