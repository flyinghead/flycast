/*
	Copyright 2020 flyinghead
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

#include "build.h"

#if HOST_CPU == CPU_ARM && FEAT_AREC != DYNAREC_NONE
#include "arm7_rec.h"
#include "rec-ARM/arm_unwind.h"
#include "oslib/virtmem.h"
#include "oslib/oslib.h"

#ifdef _M_ARM
#pragma push_macro("MemoryBarrier")
#pragma push_macro("Yield")
#undef MemoryBarrier
#undef Yield
#endif

#include <aarch32/macro-assembler-aarch32.h>

#ifdef _M_ARM
#pragma pop_macro("MemoryBarrier")
#pragma pop_macro("Yield")
#endif

#include <deque>

namespace aica::arm::recompiler
{
using namespace vixl::aarch32;

static ArmUnwindInfo unwinder;
static u32 dispatchOffset;
static u32 exitOffset;

constexpr u32 V_FLAG = 1u << 28;
constexpr u32 C_FLAG = 1u << 29;
constexpr u32 Z_FLAG = 1u << 30;
constexpr u32 N_FLAG = 1u << 31;

// lr is only used inside each function, r12 by vixl
static const Register hostRegs[] = { r0, r1, r2, r3, r4, r5, r6, r7 };
static const Register armRegs = r9;
static const Register ram = r10;
static const Register timeTable = r11;
static const Register scratch = lr;

class Arm32Emitter : public Emitter, private MacroAssembler
{
	using HostLabel = vixl::aarch32::Label;
	using HostOperand = vixl::aarch32::Operand;

	std::deque<HostLabel> labels;
	u8 * const start;

	static Register host(Reg reg) {
		return hostRegs[(int)reg];
	}
	static HostOperand host(const recompiler::Operand& op) {
		return op.isImm() ? HostOperand(op.imm) : HostOperand(host(op.reg));
	}
	static MemOperand armReg(int reg) {
		return MemOperand(armRegs, reg * 4);
	}
	static MemOperand flags() {
		return armReg(RN_PSR_FLAGS);
	}

	void loadFlags()
	{
		Ldr(scratch, flags());
		Msr(APSR_nzcvq, scratch);
	}

public:
	Arm32Emitter(void *code, size_t size)
		: MacroAssembler((vixl::byte *)code, size, A32), start((u8 *)code) {}

	Emitter::Label newLabel() override {
		labels.emplace_back();
		return (Emitter::Label)labels.size() - 1;
	}
	void bind(Emitter::Label label) override {
		Bind(&labels[label]);
	}

	void jumpIfConditionFails(u32 condition, Emitter::Label label) override
	{
		if (condition == 15)
		{
			B(&labels[label]);
			return;
		}
		loadFlags();
		B((ConditionType)(condition ^ 1), &labels[label]);
	}
	void jumpIfChanged(u32 pc, u32 opcode, Emitter::Label label) override
	{
		// A load can only add 12 bits
		const u32 page = pc & ~0xfffu;
		Add(scratch, ram, page);
		Ldr(scratch, MemOperand(scratch, pc - page));
		Cmp(scratch, opcode);
		B(ne, &labels[label]);
	}
	void jumpIfAbove(Reg reg, u32 imm, Emitter::Label label) override
	{
		Cmp(host(reg), imm);
		B(hi, &labels[label]);
	}
	void jumpIfBelow(Reg reg, u32 imm, Emitter::Label label) override
	{
		Cmp(host(reg), imm);
		B(lo, &labels[label]);
	}
	void jumpIfBitSet(Reg reg, int bit, Emitter::Label label) override
	{
		Tst(host(reg), 1u << bit);
		B(ne, &labels[label]);
	}

	void jump(Emitter::Label label) override {
		B(&labels[label]);
	}
	void jumpToCode(u32 offset) override
	{
		HostLabel label((s32)(codeCache + offset - start));
		B(&label);
	}

	void shift(FlagsUpdate update, Shift type, Register reg, const HostOperand& amount)
	{
		switch (type)
		{
		case Shift::LSL: Lsl(update, reg, reg, amount); break;
		case Shift::LSR: Lsr(update, reg, reg, amount); break;
		case Shift::ASR: Asr(update, reg, reg, amount); break;
		case Shift::ROR: Ror(update, reg, reg, amount); break;
		}
	}
	void shift(Shift type, Reg reg, u32 amount) override {
		shift(LeaveFlags, type, host(reg), amount);
	}
	void shift(Shift type, Reg reg, Reg amount, Reg carry) override
	{
		if (carry == NO_REG)
		{
			shift(LeaveFlags, type, host(reg), host(amount));
			return;
		}
		// The host has the same rules
		loadFlags();
		shift(SetFlags, type, host(reg), host(amount));
		Mov(host(carry), 0);
		Adc(host(carry), host(carry), 0);
	}
	void rrx(Reg reg) override
	{
		loadFlags();
		Rrx(host(reg), host(reg));
	}
	void getBit(Reg rd, Reg rs, int bit) override {
		Ubfx(host(rd), host(rs), bit, 1);
	}

	void mov(Reg rd, recompiler::Operand op) override {
		Mov(host(rd), host(op));
	}
	void add(Reg rd, Reg rs, int imm) override
	{
		if (imm == 0)
			mov(rd, rs);
		else if (imm < 0)
			Sub(host(rd), host(rs), (u32)-imm);
		else
			Add(host(rd), host(rs), (u32)imm);
	}
	void invert(Reg reg) override {
		Mvn(host(reg), host(reg));
	}
	void mul(Reg rd, Reg rs) override {
		Mul(host(rd), host(rd), host(rs));
	}
	void multiplySteps(Reg rd, Reg rs) override
	{
		// 8 bits per step, not counting leading bits that are equal to the sign
		Eor(scratch, host(rs), HostOperand(host(rs), ASR, 31));
		Orr(scratch, scratch, 1);
		Clz(scratch, scratch);
		Rsb(scratch, scratch, 31);
		Lsr(scratch, scratch, 3);
		Add(host(rd), scratch, 1);
	}
	void alu(Alu op, Reg rd, recompiler::Operand operand, bool setFlags) override
	{
		const Register r = host(rd);
		const FlagsUpdate update = setFlags ? SetFlags : LeaveFlags;
		if (op == Alu::ADC || op == Alu::SBC)
			loadFlags();
		switch (op)
		{
		case Alu::AND:
			if (operand.isImm() && (operand.imm == ARAM_MASK || operand.imm == (ARAM_MASK & ~3u)))
			{
				// Sound RAM is a power of two. Word loads also clear the low bits.
				Ubfx(r, r, 0, bitscanrev(ARAM_SIZE));
				if ((operand.imm & 3) == 0)
					Bic(r, r, 3);
			}
			else
				And(r, r, host(operand));
			break;
		case Alu::EOR: Eor(r, r, host(operand)); break;
		case Alu::ORR: Orr(r, r, host(operand)); break;
		case Alu::BIC: Bic(r, r, host(operand)); break;
		case Alu::ADD: Add(update, r, r, host(operand)); break;
		case Alu::SUB: Sub(update, r, r, host(operand)); break;
		case Alu::ADC: Adc(update, r, r, host(operand)); break;
		case Alu::SBC: Sbc(update, r, r, host(operand)); break;
		}
		if (setFlags)
		{
			Mrs(scratch, APSR);
			And(scratch, scratch, N_FLAG | Z_FLAG | C_FLAG | V_FLAG);
			Str(scratch, flags());
		}
	}
	void logicFlags(Reg result, recompiler::Operand carry) override
	{
		const bool setCarry = carry.isImm() || carry.isReg();
		Ldr(scratch, flags());
		And(scratch, scratch, setCarry ? V_FLAG : V_FLAG | C_FLAG);
		Cmp(host(result), 0);
		Orr(eq, scratch, scratch, Z_FLAG);
		Orr(mi, scratch, scratch, N_FLAG);
		if (carry.isReg())
			Orr(scratch, scratch, HostOperand(host(carry.reg), LSL, 29));
		else if (carry.imm != 0)
			Orr(scratch, scratch, C_FLAG);
		Str(scratch, flags());
	}

	void loadRam(Reg rd, Reg address, int offset, bool isByte) override
	{
		if (offset == 0 && isByte)
			Ldrb(host(rd), MemOperand(ram, host(address)));
		else if (offset == 0)
			Ldr(host(rd), MemOperand(ram, host(address)));
		else
		{
			Add(scratch, ram, host(address));
			Ldr(host(rd), MemOperand(scratch, offset));
		}
	}
	void storeRam(Reg address, int offset, Reg value, bool isByte) override
	{
		if (offset == 0 && isByte)
			Strb(host(value), MemOperand(ram, host(address)));
		else if (offset == 0)
			Str(host(value), MemOperand(ram, host(address)));
		else
		{
			Add(scratch, ram, host(address));
			Str(host(value), MemOperand(scratch, offset));
		}
	}
	void rotateLoaded(Reg reg, Reg address) override
	{
		Lsl(scratch, host(address), 3);
		Ror(host(reg), host(reg), scratch);
	}
	void cachedAccessEnd(Reg rd, Reg time, int offset, Reg previous) override
	{
		if (offset == 0)
			Ldrb(host(rd), MemOperand(timeTable, host(time), LSL, 2));
		else if (offset < 4)
		{
			Ldr(scratch, MemOperand(timeTable, host(time), LSL, 2));
			if (previous != NO_REG)
				Ubfx(host(previous), scratch, 8 * (offset - 1), 8);
			Ubfx(host(rd), scratch, 8 * offset, 8);
		}
		else
		{
			Add(scratch, timeTable, HostOperand(host(time), LSL, 2));
			if (previous != NO_REG)
				Ldrb(host(previous), MemOperand(scratch, offset - 1));
			Ldrb(host(rd), MemOperand(scratch, offset));
		}
	}
	void loadValue(Reg rd, const void *address, bool isByte) override
	{
		Mov(scratch, (uintptr_t)address);
		if (isByte)
			Ldrb(host(rd), MemOperand(scratch));
		else
			Ldr(host(rd), MemOperand(scratch));
	}

	void dispatch() override {
		jumpToCode(dispatchOffset);
	}
	void exit(u32 pc, Result result) override
	{
		storeArmReg(R15_ARM_NEXT, pc);
		Mov(r0, result);
		jumpToCode(exitOffset);
	}

	u32 offset() override {
		return (u32)(start - codeCache) + (u32)GetCursorOffset();
	}
	void finish() override
	{
		FinalizeCode();
		u8 *end = start + GetSizeOfCodeGenerated();
		virtmem::flush_cache(start + rx_offset, end + rx_offset, start, end);
	}
	void runtime() override
	{
		HostLabel exitLabel;
		Mov(r0, Result::Compile);
		B(&exitLabel);

		const u32 entry = offset();
		runCode = (RunFunction)(codeCache + entry + rx_offset);
		unwinder.start(codeCache + entry);
		const RegisterList saved = RegisterList::Union(
				RegisterList(r4, r5, r6, r7), RegisterList(r8, r9, r10, r11));
		// Save the state pointer in r0 with the other registers.
		// The resulting 40-byte frame keeps the stack aligned.
		Push(RegisterList::Union(saved, RegisterList(r0, lr)));
		unwinder.allocStack(0, 40);
		unwinder.saveReg(0, r4, 36);
		unwinder.saveReg(0, r5, 32);
		unwinder.saveReg(0, r6, 28);
		unwinder.saveReg(0, r7, 24);
		unwinder.saveReg(0, r8, 20);
		unwinder.saveReg(0, r9, 16);
		unwinder.saveReg(0, r10, 12);
		unwinder.saveReg(0, r11, 8);
		unwinder.saveReg(0, lr, 4);

		// In register order these are the three counters, then the two pointers.
		static_assert(offsetof(State, now) == 0 && offsetof(State, lastStep) == 4
				&& offsetof(State, previousStep) == 8
				&& offsetof(State, ram) == 12 && offsetof(State, times) == 16);
		const RegisterList counters(host(NOW), host(LAST), host(PREVIOUS));
		Ldm(r0, NO_WRITE_BACK, RegisterList::Union(counters, RegisterList(ram, timeTable)));
		Mov(armRegs, (u32)(uintptr_t)&arm_Reg[0]);
		Ldr(host(T0), armReg(R15_ARM_NEXT));

		// Continues at the address in T0
		dispatchOffset = offset();
		HostLabel inside;
		Str(host(T0), armReg(R15_ARM_NEXT));
		Mov(scratch, ~(ARAM_SIZE - 4));
		Tst(host(T0), scratch);
		B(eq, &inside);
		Mov(r0, Result::Interpret);
		B(&exitLabel);
		Bind(&inside);
		Mov(scratch, (u32)(uintptr_t)&entryPoints[0]);
		Ldr(scratch, MemOperand(scratch, host(T0)));
		Mov(host(T1), (u32)(uintptr_t)(codeCache + rx_offset));
		Add(scratch, scratch, host(T1));
		Bx(scratch);

		Bind(&exitLabel);
		exitOffset = offset();
		Ldr(scratch, MemOperand(sp));
		Stm(scratch, NO_WRITE_BACK, counters);
		// Restore the pointer into r3 so r0 keeps the result.
		Pop(RegisterList::Union(saved, RegisterList(r3, pc)));

		// This covers the whole cache, and is stored at its end
		const size_t unwindSize = unwinder.end(CACHE_SIZE - 128 - entry);
		verify(unwindSize <= 128);
	}

	void loadArmReg(Reg rd, int reg) override {
		Ldr(host(rd), armReg(reg));
	}
	void storeArmReg(int reg, recompiler::Operand value) override
	{
		if (value.isImm())
		{
			Mov(scratch, value.imm);
			Str(scratch, armReg(reg));
		}
		else
			Str(host(value.reg), armReg(reg));
	}
};

std::unique_ptr<Emitter> newEmitter(void *code, size_t size) {
	return std::make_unique<Arm32Emitter>(code, size);
}

void clearUnwindInfo() {
	unwinder.clear();
}

} // namespace aica::arm::recompiler
#endif
