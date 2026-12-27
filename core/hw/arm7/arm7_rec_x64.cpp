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

#if	HOST_CPU == CPU_X64 && FEAT_AREC != DYNAREC_NONE

#include <xbyak/xbyak.h>

#include "arm7_rec.h"
#include "oslib/unwind_info.h"

#include <deque>

namespace aica::arm::recompiler
{
using namespace Xbyak::util;

static UnwindInfo unwinder;
static u32 dispatchOffset;
static u32 exitOffset;

constexpr u32 C_BIT = 29;

// eax and ecx are only used inside each function
static const Xbyak::Reg32 hostRegs[] = { edx, r8d, r9d, esi, edi, r10d, r11d, r12d };
static const Xbyak::Reg64 armRegs = rbx;
static const Xbyak::Reg64 ram = rbp;
static const Xbyak::Reg64 timeTable = r14;

class X64Emitter : public Emitter, private Xbyak::CodeGenerator
{
	std::deque<Xbyak::Label> labels;

	static const Xbyak::Reg32& host(Reg reg) {
		return hostRegs[(int)reg];
	}
	static Xbyak::Reg64 host64(Reg reg) {
		return hostRegs[(int)reg].cvt64();
	}
	static Xbyak::Address armReg(int reg) {
		return Xbyak::util::dword[armRegs + reg * 4];
	}
	static Xbyak::Address flags() {
		return armReg(RN_PSR_FLAGS);
	}

	// Stores the flags of the last arithmetic instruction
	void arithmeticFlags(bool subtraction)
	{
		lahf();
		seto(al);
		if (subtraction)
			xor_(eax, 1 << 8);		// ARM's carry means no borrow
		mov(ecx, eax);
		and_(ecx, 0xc000);			// SF, ZF
		shl(ecx, 16);
		imul(eax, eax, (1 << 28) | (1 << (C_BIT - 8)));	// OF from bit 0 to 28, CF from 8 to 29
		and_(eax, 3 << 28);
		or_(eax, ecx);
		mov(flags(), eax);
	}

public:
	X64Emitter(void *code, size_t size) : CodeGenerator(size, code) {}

	Label newLabel() override {
		labels.emplace_back();
		return (Label)labels.size() - 1;
	}
	void bind(Label label) override {
		L(labels[label]);
	}

	void jumpIfConditionFails(u32 condition, Label label) override
	{
		mov(eax, flags());
		shr(eax, 28);
		mov(ecx, conditions[condition]);
		bt(ecx, eax);
		jnc(labels[label], T_NEAR);
	}
	void jumpIfChanged(u32 pc, u32 opcode, Label label) override
	{
		cmp(dword[ram + pc], opcode);
		jne(labels[label], T_NEAR);
	}
	void jumpIfAbove(Reg reg, u32 imm, Label label) override
	{
		cmp(host(reg), imm);
		ja(labels[label], T_NEAR);
	}
	void jumpIfBelow(Reg reg, u32 imm, Label label) override
	{
		cmp(host(reg), imm);
		jb(labels[label], T_NEAR);
	}
	void jumpIfBitSet(Reg reg, int bit, Label label) override
	{
		test(host(reg), 1u << bit);
		jnz(labels[label], T_NEAR);
	}

	void jump(Label label) override {
		jmp(labels[label], T_NEAR);
	}
	void jumpToCode(u32 offset) override {
		jmp((const void *)(codeCache + offset));
	}

	void shift(Shift type, Reg reg, u32 amount) override
	{
		switch (type)
		{
		case Shift::LSL: shl(host(reg), amount); break;
		case Shift::LSR: shr(host(reg), amount); break;
		case Shift::ASR: sar(host(reg), amount); break;
		case Shift::ROR: ror(host(reg), amount); break;
		}
	}
	void shift(Shift type, Reg reg, Reg amount, Reg carry) override
	{
		// 64 bits hold the result and the last bit that was shifted out
		movzx(ecx, host(amount).cvt8());
		if (type != Shift::ROR)
		{
			mov(eax, 33);
			cmp(ecx, eax);
			cmova(ecx, eax);
		}
		if (type == Shift::ROR)
		{
			ror(host(reg), cl);
			if (carry != NO_REG)
				getBit(carry, reg, 31);
		}
		else if (type == Shift::LSL)
		{
			shl(host64(reg), cl);
			if (carry != NO_REG)
			{
				mov(host64(carry), host64(reg));
				shr(host64(carry), 32);
				and_(host(carry), 1);
			}
			mov(host(reg), host(reg));
		}
		else
		{
			if (type == Shift::ASR)
				movsxd(host64(reg), host(reg));
			add(host64(reg), host64(reg));
			if (type == Shift::ASR)
				sar(host64(reg), cl);
			else
				shr(host64(reg), cl);
			if (carry != NO_REG)
				getBit(carry, reg, 0);
			shr(host64(reg), 1);
			mov(host(reg), host(reg));
		}
		if (carry != NO_REG)
		{
			// no change if the amount is 0
			mov(eax, flags());
			shr(eax, C_BIT);
			and_(eax, 1);
			test(ecx, ecx);
			cmovz(host(carry), eax);
		}
	}
	void rrx(Reg reg) override
	{
		bt(flags(), C_BIT);
		rcr(host(reg), 1);
	}
	void getBit(Reg rd, Reg rs, int bit) override
	{
		mov(host(rd), host(rs));
		if (bit != 0)
			shr(host(rd), bit);
		if (bit != 31)
			and_(host(rd), 1);
	}

	void mov(Reg rd, Operand op) override
	{
		if (!op.isImm())
			mov(host(rd), host(op.reg));
		else if (op.imm == 0)
			xor_(host(rd), host(rd));
		else
			mov(host(rd), op.imm);
	}
	void add(Reg rd, Reg rs, int imm) override
	{
		if (imm == 0)
		{
			if (rd != rs)
				mov(host(rd), host(rs));
		}
		else if (rd == rs)
			add(host(rd), imm);
		else
			lea(host(rd), ptr[host64(rs) + imm]);
	}
	void invert(Reg reg) override {
		not_(host(reg));
	}
	void mul(Reg rd, Reg rs) override {
		imul(host(rd), host(rs));
	}
	void multiplySteps(Reg rd, Reg rs) override
	{
		// 8 bits per step, not counting leading bits that are equal to the sign
		mov(eax, host(rs));
		sar(eax, 31);
		xor_(eax, host(rs));
		or_(eax, 1);
		bsr(host(rd), eax);
		shr(host(rd), 3);
		add(host(rd), 1);
	}
	void alu(Alu op, Reg rd, Operand operand, bool setFlags) override
	{
		if (op == Alu::BIC)
		{
			if (operand.isImm())
				operand.imm = ~operand.imm;
			else
			{
				mov(eax, host(operand.reg));
				not_(eax);
			}
		}
		if (op == Alu::ADC || op == Alu::SBC)
		{
			bt(flags(), C_BIT);
			if (op == Alu::SBC)
				cmc();
		}
		const auto emit = [&](const auto& src) {
			switch (op)
			{
			case Alu::BIC:
			case Alu::AND: and_(host(rd), src); break;
			case Alu::EOR: xor_(host(rd), src); break;
			case Alu::ORR: or_(host(rd), src); break;
			case Alu::ADD: add(host(rd), src); break;
			case Alu::ADC: adc(host(rd), src); break;
			case Alu::SUB: sub(host(rd), src); break;
			case Alu::SBC: sbb(host(rd), src); break;
			}
		};
		if (operand.isImm())
			emit(operand.imm);
		else if (op == Alu::BIC)
			emit(eax);
		else
			emit(host(operand.reg));
		if (setFlags)
			arithmeticFlags(op == Alu::SUB || op == Alu::SBC);
	}
	void logicFlags(Reg result, Operand carry) override
	{
		const bool setCarry = carry.isImm() || carry.isReg();
		xor_(eax, eax);
		mov(ecx, flags());
		and_(ecx, setCarry ? 1 << 28 : 3 << 28);
		test(host(result), host(result));
		setz(al);
		shl(eax, 30);
		or_(ecx, eax);
		mov(eax, host(result));
		and_(eax, 0x80000000);
		or_(ecx, eax);
		if (carry.isReg())
		{
			mov(eax, host(carry.reg));
			shl(eax, C_BIT);
			or_(ecx, eax);
		}
		else if (carry.imm != 0)
			or_(ecx, 1 << C_BIT);
		mov(flags(), ecx);
	}

	void loadRam(Reg rd, Reg address, int offset, bool isByte) override
	{
		if (isByte)
			movzx(host(rd), byte[ram + host64(address) + offset]);
		else
			mov(host(rd), dword[ram + host64(address) + offset]);
	}
	void storeRam(Reg address, int offset, Reg value, bool isByte) override
	{
		if (isByte)
			mov(byte[ram + host64(address) + offset], host(value).cvt8());
		else
			mov(dword[ram + host64(address) + offset], host(value));
	}
	void rotateLoaded(Reg reg, Reg address) override
	{
		mov(ecx, host(address));
		shl(ecx, 3);
		ror(host(reg), cl);
	}
	void cachedAccessEnd(Reg rd, Reg time, int offset, Reg previous) override
	{
		if (previous != NO_REG)
			movzx(host(previous), byte[timeTable + host64(time) * 4 + offset - 1]);
		movzx(host(rd), byte[timeTable + host64(time) * 4 + offset]);
	}
	void loadValue(Reg rd, const void *address, bool isByte) override
	{
		mov(rax, (size_t)address);
		if (isByte)
			movzx(host(rd), byte[rax]);
		else
			mov(host(rd), dword[rax]);
	}

	void dispatch() override {
		jumpToCode(dispatchOffset);
	}
	void exit(u32 pc, Result result) override
	{
		mov(armReg(R15_ARM_NEXT), pc);
		mov(eax, result);
		jumpToCode(exitOffset);
	}

	u32 offset() override {
		return (u32)(getCurr() - codeCache);
	}
	void finish() override {
		ready();
	}
	void runtime() override
	{
		Xbyak::Label exitLabel;
		mov(eax, Result::Compile);
		jmp(exitLabel, T_NEAR);

		align(16);
		runCode = (RunFunction)getCurr();
		unwinder.start((void *)getCurr());
		const size_t start = getSize();
		const auto save = [&](const Xbyak::Reg64& reg) {
			push(reg);
			unwinder.pushReg(getSize() - start, reg.getIdx());
		};
#ifdef _WIN32
		save(rdi);
		save(rsi);
		const Xbyak::Reg64 state = rcx;
#else
		const Xbyak::Reg64 state = rdi;
#endif
		save(rbx);
		save(rbp);
		save(r12);
		save(r14);
		sub(rsp, 8);
		unwinder.allocStack(getSize() - start, 8);
		unwinder.endProlog(getSize() - start);

		mov(qword[rsp], state);
		mov(ram, qword[state + offsetof(State, ram)]);
		mov(timeTable, qword[state + offsetof(State, times)]);
		mov(host(NOW), dword[state + offsetof(State, now)]);
		mov(host(LAST), dword[state + offsetof(State, lastStep)]);
		mov(host(PREVIOUS), dword[state + offsetof(State, previousStep)]);
		mov(armRegs, (size_t)&arm_Reg[0]);
		mov(host(T0), armReg(R15_ARM_NEXT));

		// Continues at the address in T0
		dispatchOffset = offset();
		mov(armReg(R15_ARM_NEXT), host(T0));
		mov(eax, Result::Interpret);
		test(host(T0), ~(ARAM_SIZE - 4));
		jnz(exitLabel, T_NEAR);
		mov(rcx, (size_t)&entryPoints[0]);
		mov(eax, dword[rcx + host64(T0)]);
		mov(rcx, (size_t)codeCache);
		add(rax, rcx);
		jmp(rax);

		L(exitLabel);
		exitOffset = offset();
		mov(rcx, qword[rsp]);
		mov(dword[rcx + offsetof(State, now)], host(NOW));
		mov(dword[rcx + offsetof(State, lastStep)], host(LAST));
		mov(dword[rcx + offsetof(State, previousStep)], host(PREVIOUS));
		add(rsp, 8);
		pop(r14);
		pop(r12);
		pop(rbp);
		pop(rbx);
#ifdef _WIN32
		pop(rsi);
		pop(rdi);
#endif
		ret();

		// This covers the whole cache, and is stored at its end
		const size_t unwindSize = unwinder.end(CACHE_SIZE - 128 - start);
		verify(unwindSize <= 128);
	}

	void loadArmReg(Reg rd, int reg) override {
		mov(host(rd), armReg(reg));
	}
	void storeArmReg(int reg, Operand value) override
	{
		if (value.isImm())
			mov(armReg(reg), value.imm);
		else
			mov(armReg(reg), host(value.reg));
	}

private:
	using CodeGenerator::mov;
	using CodeGenerator::add;
	using CodeGenerator::mul;
};

std::unique_ptr<Emitter> newEmitter(void *code, size_t size) {
	return std::make_unique<X64Emitter>(code, size);
}

void clearUnwindInfo() {
	unwinder.clear();
}

} // namespace aica::arm::recompiler
#endif
