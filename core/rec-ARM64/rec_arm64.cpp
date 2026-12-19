/*
	Copyright 2019 flyinghead

	This file is part of reicast.

	reicast is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 2 of the License, or
	(at your option) any later version.

	reicast is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with reicast.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "types.h"

#if FEAT_SHREC == DYNAREC_JIT && HOST_CPU == CPU_ARM64

#ifndef _M_ARM64
#include <unistd.h>
#endif
#include <map>

#include <aarch64/macro-assembler-aarch64.h>
using namespace vixl::aarch64;

//#define NO_BLOCK_LINKING

#include "hw/sh4/sh4_opcode_list.h"

#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_interrupts.h"
#include "arm64_unwind.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/dyna/ngen.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_rom.h"
#include "arm64_regalloc.h"
#include "hw/mem/addrspace.h"
#include "oslib/virtmem.h"
#include <memory>
#include "emulator.h"


struct DynaRBI : RuntimeBlockInfo
{
	DynaRBI(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer)
	: sh4ctx(sh4ctx), codeBuffer(codeBuffer) {}
	u32 Relink() override;
	// The branch patcher must leave the following slow paths intact.
	u32 exitBytes = 0;
	u32 tailBytes = 0;

private:
	Sh4Context& sh4ctx;
	Sh4CodeBuffer& codeBuffer;
};

static u64 jmp_stack;
static Arm64UnwindInfo unwinder;

static void (*mainloop)(void *context);
static void (*handleException)();

struct DynaCode;

static bool useWindow, pinGprs;
static bool pinCycles, pinFr;

static DynaCode *pinThunk;
// One shared recovery stub per address register, width and operation.
static DynaCode *windowHandlers[32][16];
static DynaCode *arm64_intc_sched;
static DynaCode *arm64_no_update;
static DynaCode *blockCheckFail;
static DynaCode *checkBlockAddr;
static DynaCode *checkBlockFpu;
static DynaCode *linkBlockGenericStub;
static DynaCode *linkBlockBranchStub;
static DynaCode *linkBlockNextStub;
static DynaCode *writeStoreQueue32;
static DynaCode *writeStoreQueue64;
static DynaCode *memoryReadStub[4];
static DynaCode *memoryWriteStub[4];

static void jitWriteProtect(Sh4CodeBuffer &codeBuffer, bool enable)
{
#ifdef TARGET_IPHONE
	if (enable)
    	virtmem::region_set_exec(codeBuffer.getBase(), codeBuffer.getSize());
	else
    	virtmem::region_unlock(codeBuffer.getBase(), codeBuffer.getSize());
#else
	JITWriteProtect(enable);
#endif
}

static void interpreter_fallback(Sh4Context *ctx, u16 op, OpCallFP *oph, u32 pc)
{
	try {
		oph(ctx, op);
	} catch (SH4ThrownException& ex) {
		if (pc & 1)
		{
			// Delay slot
			AdjustDelaySlotException(ex);
			pc--;
		}
		Do_Exception(pc, ex.expEvn);
		handleException();
	}
}

static void do_sqw_mmu_no_ex(u32 addr, Sh4Context *ctx, u32 pc)
{
	try {
		ctx->doSqWrite(addr, ctx);
	} catch (SH4ThrownException& ex) {
		if (pc & 1)
		{
			// Delay slot
			AdjustDelaySlotException(ex);
			pc--;
		}
		Do_Exception(pc, ex.expEvn);
		handleException();
	}
}

class Arm64Assembler : public MacroAssembler
{
	typedef void (MacroAssembler::*Arm64Op_RRO)(const Register&, const Register&, const Operand&);
	typedef void (MacroAssembler::*Arm64Op_RROF)(const Register&, const Register&, const Operand&, enum FlagsUpdate);
	typedef void (MacroAssembler::*Arm64Fop_RRR)(const VRegister&, const VRegister&, const VRegister&);

public:
	Arm64Assembler(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer)
	: Arm64Assembler(sh4ctx, codeBuffer, codeBuffer.get()) { }

	Arm64Assembler(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer, void *buffer)
	: MacroAssembler((u8 *)buffer, codeBuffer.getFreeSpace()), regalloc(this), sh4ctx(sh4ctx), codeBuffer(codeBuffer)
	{
		// Do not let VIXL use persistent guest registers for temporaries.
		GetScratchRegisterList()->Remove(x17);
		{
			GetScratchVRegisterList()->Remove(d31);
			GetScratchVRegisterList()->Combine(d7);
		}
		call_regs.push_back((const WRegister*)&w0);
		call_regs.push_back((const WRegister*)&w1);
		call_regs.push_back((const WRegister*)&w2);
		call_regs.push_back((const WRegister*)&w3);
		call_regs.push_back((const WRegister*)&w4);
		call_regs.push_back((const WRegister*)&w5);
		call_regs.push_back((const WRegister*)&w6);
		call_regs.push_back((const WRegister*)&w7);

		call_regs64.push_back((const XRegister*)&x0);
		call_regs64.push_back((const XRegister*)&x1);
		call_regs64.push_back((const XRegister*)&x2);
		call_regs64.push_back((const XRegister*)&x3);
		call_regs64.push_back((const XRegister*)&x4);
		call_regs64.push_back((const XRegister*)&x5);
		call_regs64.push_back((const XRegister*)&x6);
		call_regs64.push_back((const XRegister*)&x7);

		call_fregs.push_back(&s0);
		call_fregs.push_back(&s1);
		call_fregs.push_back(&s2);
		call_fregs.push_back(&s3);
		call_fregs.push_back(&s4);
		call_fregs.push_back(&s5);
		call_fregs.push_back(&s6);
		call_fregs.push_back(&s7);
	}

	void binaryOp_RRO(shil_opcode* op, Arm64Op_RRO arm_op, Arm64Op_RROF arm_op2)
	{
		Operand op3 = Operand(0);
		if (op->rs2.is_imm())
		{
			// Add/Sub operate on 32-bit registers with LeaveFlags. Sign extending
			// a SHIL u32 constant preserves the modulo-2^32 result and lets VIXL
			// encode add(-n) as sub(n), instead of materialising a large u32.
			if (arm_op == nullptr)
				op3 = Operand(static_cast<s64>(op->rs2._imm) -
					((op->rs2._imm & 0x80000000U) ? 0x100000000LL : 0));
			else
				op3 = Operand(op->rs2._imm);
		}
		else if (op->rs2.is_r32i())
		{
			op3 = Operand(regalloc.MapRegister(op->rs2));
		}
		if (arm_op != NULL)
			((*this).*arm_op)(regalloc.MapRegister(op->rd), regalloc.MapRegister(op->rs1), op3);
		else
			((*this).*arm_op2)(regalloc.MapRegister(op->rd), regalloc.MapRegister(op->rs1), op3, LeaveFlags);
	}

	void binaryFop(shil_opcode* op, Arm64Fop_RRR arm_op)
	{
		VRegister reg1;
		VRegister reg2;
		if (op->rs1.is_imm())
		{
			Fmov(s0, reinterpret_cast<f32&>(op->rs1._imm));
			reg1 = s0;
		}
		else
		{
			reg1 = regalloc.MapVRegister(op->rs1);
		}
		if (op->rs2.is_imm())
		{
			Fmov(s1, reinterpret_cast<f32&>(op->rs2._imm));
			reg2 = s1;
		}
		else
		{
			reg2 = regalloc.MapVRegister(op->rs2);
		}
		((*this).*arm_op)(regalloc.MapVRegister(op->rd), reg1, reg2);
	}

	const Register& GenMemAddr(const shil_opcode& op, const Register* raddr = NULL)
	{
		const Register* ret_reg = raddr == NULL ? &w0 : raddr;

		if (op.rs3.is_imm())
		{
			if (regalloc.IsAllocg(op.rs1))
				Add(*ret_reg, regalloc.MapRegister(op.rs1), op.rs3._imm);
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
				Add(*ret_reg, *ret_reg, op.rs3._imm);
			}
		}
		else if (op.rs3.is_r32i())
		{
			if (regalloc.IsAllocg(op.rs1) && regalloc.IsAllocg(op.rs3))
				Add(*ret_reg, regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs3));
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
				Ldr((pinGprs ? w3 : w8), sh4_context_mem_operand(op.rs3._reg));
				Add(*ret_reg, *ret_reg, (pinGprs ? w3 : w8));
			}
		}
		else if (!op.rs3.is_null())
		{
			die("invalid rs3");
		}
		else if (op.rs1.is_reg())
		{
			if (regalloc.IsAllocg(op.rs1))
			{
				if (raddr == NULL)
					ret_reg = &regalloc.MapRegister(op.rs1);
				else
					Mov(*ret_reg, regalloc.MapRegister(op.rs1));
			}
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
			}
		}
		else
		{
			verify(op.rs1.is_imm());
			Mov(*ret_reg, op.rs1._imm);
		}

		return *ret_reg;
	}

	void scheduler(u32 pc)
	{
		if (pinCycles) Mov(w1,w17);
		Mov(w0,pc);
		GenCall(arm64_intc_sched);
		Mov(pinCycles ? w17 : w1,w0);
	}

	void compileBlock(RuntimeBlockInfo* block, bool force_checks, bool optimise)
	{
		//printf("REC-ARM64 compiling %08x\n", block->addr);
		jitWriteProtect(codeBuffer, false);
		this->block = block;
		CheckBlock(force_checks, block);
		
		// run register allocator
		regalloc.pinFloat = pinFr;
		regalloc.DoAlloc(block, pinGprs);

		// Preserve the sign test before charging the block. The slow
		// handler can change PC or return with a replenished counter.
		Label expired, charge;
		const Register ticks = pinCycles ? w17 : w1;
		if (!pinCycles) Ldr(w1, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		Tbnz(ticks, 31, &expired);
		Bind(&charge);
		Sub(ticks,ticks,block->guest_cycles);
		if (!pinCycles) Str(w1, sh4_context_mem_operand(&sh4ctx.cycle_counter));

		for (size_t i = 0; i < block->oplist.size(); i++)
		{
			shil_opcode& op  = block->oplist[i];
			regalloc.OpBegin(&op, i);

			switch (op.op)
			{
			case shop_ifb:	// Interpreter fallback
				if (op.rs1._imm)	// if NeedPC()
				{
					Mov((pinGprs ? w2 : w10), op.rs2._imm);
					Str((pinGprs ? w2 : w10), sh4_context_mem_operand(&sh4ctx.pc));
				}

				Mov(x0, x28);
				Mov(w1, op.rs3._imm);
				if (!mmu::enabled())
				{
					GenCallRuntime(OpDesc[op.rs3._imm]->oph);
				}
				else
				{
					Mov(x2, reinterpret_cast<uintptr_t>(*OpDesc[op.rs3._imm]->oph));	// op handler
					Mov(w3, block->vaddr + op.guest_offs - (op.delay_slot ? 1 : 0));	// pc

					GenCallRuntime(interpreter_fallback);
				}

				break;

			case shop_jcond:
			case shop_jdyn:
				{
					const Register rd = regalloc.MapRegister(op.rd);
					if (op.rs2.is_imm())
						Add(rd, regalloc.MapRegister(op.rs1), op.rs2._imm);
					else
						Mov(rd, regalloc.MapRegister(op.rs1));
					// Save it for the branching at the end of the block
					Mov(w29, rd);
				}
				break;

			case shop_mov32:
				verify(op.rd.is_reg());
				verify(op.rs1.is_reg() || op.rs1.is_imm());

				if (regalloc.IsAllocf(op.rd))
				{
					const VRegister rd = regalloc.MapVRegister(op.rd);
					if (op.rs1.is_imm())
						Fmov(rd, reinterpret_cast<f32&>(op.rs1._imm));
					else if (regalloc.IsAllocf(op.rs1))
						Fmov(rd, regalloc.MapVRegister(op.rs1));
					else
						Fmov(rd, regalloc.MapRegister(op.rs1));
				}
				else
				{
					const Register rd = regalloc.MapRegister(op.rd);
					if (op.rs1.is_imm())
						Mov(rd, op.rs1._imm);
					else if (regalloc.IsAllocg(op.rs1))
						Mov(rd, regalloc.MapRegister(op.rs1));
					else
						Fmov(rd, regalloc.MapVRegister(op.rs1));
				}
				break;

			case shop_mov64:
				{
					verify(op.rd.is_reg());
					verify(op.rs1.is_reg() || op.rs1.is_imm());

					if (!regalloc.IsAllocf(op.rd))
					{
						verify(!regalloc.IsAllocf(op.rs1));
						shil_param_to_host_reg(op.rs1, (pinGprs ? x2 : x15));
						host_reg_to_shil_param(op.rd, (pinGprs ? x2 : x15));
					}
					else
					{
						const VRegister& rd0 = regalloc.MapVRegister(op.rd, 0);
						const VRegister& rs0 = regalloc.MapVRegister(op.rs1, 0);
						const VRegister& rd1 = regalloc.MapVRegister(op.rd, 1);
						const VRegister& rs1 = regalloc.MapVRegister(op.rs1, 1);
						if (rd0.Is(rs1))
						{
							Fmov(w0, rd0);
							Fmov(rd0, rs0);
							Fmov(rd1, w0);
						}
						else
						{
							if (!rd0.Is(rs0))
								Fmov(rd0, rs0);
							if (!rd1.Is(rs1))
								Fmov(rd1, rs1);
						}
					}
				}
				break;

			case shop_readm:
				GenReadMemory(op, i, optimise);
				break;

			case shop_writem:
				GenWriteMemory(op, i, optimise);
				break;

			case shop_sync_sr:
				GenCallRuntime(UpdateSR);
				break;
			case shop_sync_fpscr:
				Mov(x0, x28);
				GenCallRuntime(Sh4Context::UpdateFPSCR);
				break;

			case shop_swaplb:
				{
					const Register rs1 = regalloc.MapRegister(op.rs1);
					const Register rd = regalloc.MapRegister(op.rd);
					Mov((pinGprs ? w3 : w9), Operand(rs1, LSR, 16));
					Rev16(rd, rs1);
					Bfi(rd, (pinGprs ? w3 : w9), 16, 16);
				}
				break;

			case shop_neg:
				Neg(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;
			case shop_not:
				Mvn(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;

			case shop_and:
				binaryOp_RRO(&op, &MacroAssembler::And, NULL);
				break;
			case shop_or:
				binaryOp_RRO(&op, &MacroAssembler::Orr, NULL);
				break;
			case shop_xor:
				binaryOp_RRO(&op, &MacroAssembler::Eor, NULL);
				break;
			case shop_add:
				binaryOp_RRO(&op, NULL, &MacroAssembler::Add);
				break;
			case shop_sub:
				binaryOp_RRO(&op, NULL, &MacroAssembler::Sub);
				break;
			case shop_shl:
				if (op.rs2.is_imm())
					Lsl(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Lsl(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;
			case shop_shr:
				if (op.rs2.is_imm())
					Lsr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Lsr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;
			case shop_sar:
				if (op.rs2.is_imm())
					Asr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Asr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;
			case shop_ror:
				if (op.rs2.is_imm())
					Ror(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Ror(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;

			case shop_adc:
				{
					Register reg1;
					Operand op2 = Operand(0);
					Register reg3;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
						op2 = Operand(op.rs2.imm_value());
					else
						op2 = regalloc.MapRegister(op.rs2);
					if (op.rs3.is_imm())
					{
						Mov(w1, op.rs3.imm_value());
						reg3 = w1;
					}
					else
					{
						reg3 = regalloc.MapRegister(op.rs3);
					}
					Cmp(reg3, 1);	// C = rs3
					Adcs(regalloc.MapRegister(op.rd), reg1, op2); // (C,rd)=rs1+rs2+rs3(C)
					Cset(regalloc.MapRegister(op.rd2), cs);	// rd2 = C
				}
				break;
			case shop_sbc:
				{
					Register reg1;
					Operand op2 = Operand(0);
					Operand op3 = Operand(0);
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
						op2 = Operand(op.rs2.imm_value());
					else
						op2 = regalloc.MapRegister(op.rs2);
					if (op.rs3.is_imm())
						op3 = Operand(op.rs3.imm_value());
					else
						op3 = regalloc.MapRegister(op.rs3);
					Cmp(wzr, op3);	// C = ~rs3
					Sbcs(regalloc.MapRegister(op.rd), reg1, op2); // (C,rd) = rs1 - rs2 - ~rs3(C)
					Cset(regalloc.MapRegister(op.rd2), cc);	// rd2 = ~C
				}
				break;
			case shop_negc:
				{
					Operand op1 = Operand(0);
					Operand op2 = Operand(0);
					if (op.rs1.is_imm())
						op1 = Operand(op.rs1.imm_value());
					else
						op1 = regalloc.MapRegister(op.rs1);
					if (op.rs2.is_imm())
						op2 = Operand(op.rs2.imm_value());
					else
						op2 = regalloc.MapRegister(op.rs2);
					Cmp(wzr, op2);	// C = ~rs2
					Sbcs(regalloc.MapRegister(op.rd), wzr, op1);	// (C,rd) = 0 - rs1 - ~rs2(C)
					Cset(regalloc.MapRegister(op.rd2), cc);			// rd2 = ~C
				}
				break;

			case shop_rocr:
				{
					Register reg1;
					Register reg2;
					if (op.rs1.is_imm())
					{
						Mov(w1, op.rs1.imm_value());
						reg1 = w1;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
					{
						Mov(w2, op.rs2.imm_value());
						reg2 = w2;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Ubfx(w0, reg1, 0, 1);										// w0 = rs1[0] (new C)
					const Register rd = regalloc.MapRegister(op.rd);
					Mov(rd, Operand(reg1, LSR, 1));	// rd = rs1 >> 1
					Bfi(rd, reg2, 31, 1);				// rd |= C << 31
					Mov(regalloc.MapRegister(op.rd2), w0);						// rd2 = w0 (new C)
				}
				break;
			case shop_rocl:
				{
					Register reg1;
					Register reg2;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
					{
						Mov(w1, op.rs2.imm_value());
						reg2 = w1;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Tst(reg1, 0x80000000);						// Z = ~rs1[31]
					Orr(regalloc.MapRegister(op.rd), reg2, Operand(reg1, LSL, 1)); // rd = rs1 << 1 | rs2(C)
					Cset(regalloc.MapRegister(op.rd2), ne);		// rd2 = ~Z(C)
				}
				break;

			case shop_shld:
			case shop_shad:
				{
					Register reg1;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					Label positive_shift, negative_shift, end;
					const Register rs2 = regalloc.MapRegister(op.rs2);
					Tbz(rs2, 31, &positive_shift);
					Cmn(rs2, 32);
					B(&negative_shift, ne);
					const Register rd = regalloc.MapRegister(op.rd);
					// rs2 == -32 => rd = 0 (logical) or 0/-1 (arith)
					if (op.op == shop_shld)
						// Logical shift
						//Lsr(rd, reg1, 31);
						Mov(rd, wzr);
					else
						// Arithmetic shift
						Asr(rd, reg1, 31);
					B(&end);

					Bind(&positive_shift);
					// rs2 >= 0 => left shift
					Lsl(rd, reg1, rs2);
					B(&end);

					Bind(&negative_shift);
					// rs2 < 0 => right shift
					Neg(w1, rs2);
					if (op.op == shop_shld)
						// Logical shift
						Lsr(rd, reg1, w1);
					else
						// Arithmetic shift
						Asr(rd, reg1, w1);
					Bind(&end);
				}
				break;

			case shop_test:
			case shop_seteq:
			case shop_setge:
			case shop_setgt:
			case shop_setae:
			case shop_setab:
				{
					const Register rs1 = regalloc.MapRegister(op.rs1);
					if (op.op == shop_test)
					{
						if (op.rs2.is_imm())
							Tst(rs1, op.rs2._imm);
						else
							Tst(rs1, regalloc.MapRegister(op.rs2));
					}
					else
					{
						if (op.rs2.is_imm())
							Cmp(rs1, op.rs2._imm);
						else
							Cmp(rs1, regalloc.MapRegister(op.rs2));
					}

					static const Condition shop_conditions[] = { eq, eq, ge, gt, hs, hi };

					Cset(regalloc.MapRegister(op.rd), shop_conditions[op.op - shop_test]);
				}
				break;
			case shop_setpeq:
				{
					Register reg1;
					Register reg2;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
					{
						Mov(w1, op.rs2.imm_value());
						reg2 = w1;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Eor(w1, reg1, reg2);
					const Register rd = regalloc.MapRegister(op.rd);
					Mov(rd, wzr);
					Mov(w2, wzr);	// wzr not supported by csinc (?!)
					Tst(w1, 0xFF000000);
					Csinc(rd, rd, w2, ne);
					Tst(w1, 0x00FF0000);
					Csinc(rd, rd, w2, ne);
					Tst(w1, 0x0000FF00);
					Csinc(rd, rd, w2, ne);
					Tst(w1, 0x000000FF);
					Csinc(rd, rd, w2, ne);
				}
				break;

			case shop_mul_u16:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Uxth((pinGprs ? w2 : w10), regalloc.MapRegister(op.rs1));
					Uxth((pinGprs ? w3 : w11), reg2);
					Mul(regalloc.MapRegister(op.rd), (pinGprs ? w2 : w10), (pinGprs ? w3 : w11));
				}
				break;
			case shop_mul_s16:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Sxth((pinGprs ? w2 : w10), regalloc.MapRegister(op.rs1));
					Sxth((pinGprs ? w3 : w11), reg2);
					Mul(regalloc.MapRegister(op.rd), (pinGprs ? w2 : w10), (pinGprs ? w3 : w11));
				}
				break;
			case shop_mul_i32:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Mul(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), reg2);
				}
				break;
			case shop_mul_u64:
			case shop_mul_s64:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					const Register& rd_xreg = regalloc.MapRegister(op.rd).X();
					if (op.op == shop_mul_u64)
						Umull(rd_xreg, regalloc.MapRegister(op.rs1), reg2);
					else
						Smull(rd_xreg, regalloc.MapRegister(op.rs1), reg2);
					const Register& rd2_xreg = regalloc.MapRegister(op.rd2).X();
					Lsr(rd2_xreg, rd_xreg, 32);
				}
				break;

			case shop_pref:
				{
					Label not_sqw;
					if (op.rs1.is_imm())
						Mov(w0, op.rs1._imm);
					else
					{
						if (regalloc.IsAllocg(op.rs1))
							Lsr(w1, regalloc.MapRegister(op.rs1), 26);
						else
						{
							Ldr(w0, sh4_context_mem_operand(op.rs1._reg));
							Lsr(w1, w0, 26);
						}
						Cmp(w1, 0x38);
						B(&not_sqw, ne);
						if (regalloc.IsAllocg(op.rs1))
							Mov(w0, regalloc.MapRegister(op.rs1));
					}

					Mov(x1, x28);
					if (mmu::enabled())
					{
						Mov(w2, block->vaddr + op.guest_offs - (op.delay_slot ? 1 : 0));	// pc
						GenCallRuntime(do_sqw_mmu_no_ex);
					}
					else
					{
						if (pinGprs) {
							Ldr(x16, sh4_context_mem_operand(&sh4ctx.doSqWrite));
							GenCall(pinThunk);
						} else {
							Ldr(x9, sh4_context_mem_operand(&sh4ctx.doSqWrite));
							Blr(x9);
						}
					}
					Bind(&not_sqw);
				}
				break;

			case shop_ext_s8:
				Sxtb(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;
			case shop_ext_s16:
				Sxth(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;

			case shop_xtrct:
				{
					const Register rd = regalloc.MapRegister(op.rd);
					Register rs1;
					if (op.rs1.is_imm()) {
						rs1 = w1;
						Mov(rs1, op.rs1._imm);
					}
					else
					{
						rs1 = regalloc.MapRegister(op.rs1);
					}
					Register rs2;
					if (op.rs2.is_imm()) {
						rs2 = w2;
						Mov(rs2, op.rs2._imm);
					}
					else
					{
						rs2 = regalloc.MapRegister(op.rs2);
					}
					if (rd.Is(rs1))
					{
						verify(!rd.Is(rs2));
						Lsr(rd, rs1, 16);
						Lsl(w0, rs2, 16);
					}
					else
					{
						Lsl(rd, rs2, 16);
						Lsr(w0, rs1, 16);
					}
					Orr(rd, rd, w0);
				}
				break;

			//
			// FPU
			//

			case shop_fadd:
				binaryFop(&op, &MacroAssembler::Fadd);
				break;
			case shop_fsub:
				binaryFop(&op, &MacroAssembler::Fsub);
				break;
			case shop_fmul:
				binaryFop(&op, &MacroAssembler::Fmul);
				break;
			case shop_fdiv:
				binaryFop(&op, &MacroAssembler::Fdiv);
				break;

			case shop_fabs:
				Fabs(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
				break;
			case shop_fneg:
				Fneg(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
				break;
			case shop_fsqrt:
				Fsqrt(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
				break;

			case shop_fmac:
				Fmadd(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs3), regalloc.MapVRegister(op.rs2), regalloc.MapVRegister(op.rs1));
				break;

			case shop_fsrra:
				Fsqrt(s0, regalloc.MapVRegister(op.rs1));
				Fmov(s1, 1.f);
				Fdiv(regalloc.MapVRegister(op.rd), s1, s0);
				break;

			case shop_fsetgt:
			case shop_fseteq:
				Fcmp(regalloc.MapVRegister(op.rs1), regalloc.MapVRegister(op.rs2));
				Cset(regalloc.MapRegister(op.rd), op.op == shop_fsetgt ? gt : eq);
				break;

			case shop_fsca:
				Mov(x1, reinterpret_cast<uintptr_t>(&sin_table));
				if (op.rs1.is_reg())
					Add(x1, x1, Operand(regalloc.MapRegister(op.rs1), UXTH, 3));
				else
					Add(x1, x1, Operand(op.rs1.imm_value() << 3));
				if (regalloc.IsAllocf(op.rd))
				{
					Ldp(regalloc.MapVRegister(op.rd, 0), regalloc.MapVRegister(op.rd, 1), MemOperand(x1));
				}
				else
				{
					Ldr(x2, MemOperand(x1));
					Str(x2, sh4_context_mem_operand(op.rd._reg));
				}
				break;

			case shop_fipr:
				GenFipr(regalloc.MapVRegister(op.rd), op.rs1.reg_offset(), op.rs2.reg_offset());
				break;

			case shop_ftrv:
				GenFtrv(op.rd.reg_offset(), op.rs1.reg_offset(), op.rs2.reg_offset());
				break;

			/* fall back to the canonical implementations for better precision
			case shop_fipr:
				Add((pinGprs ? x2 : x9), x28, op.rs1.reg_offset());
				Ld1(v0.V4S(), MemOperand((pinGprs ? x2 : x9)));
				if (op.rs1._reg != op.rs2._reg)
				{
					Add((pinGprs ? x2 : x9), x28, op.rs2.reg_offset());
					Ld1(v1.V4S(), MemOperand((pinGprs ? x2 : x9)));
					Fmul(v0.V4S(), v0.V4S(), v1.V4S());
				}
				else
					Fmul(v0.V4S(), v0.V4S(), v0.V4S());
				Faddp(v1.V4S(), v0.V4S(), v0.V4S());
				Faddp(regalloc.MapVRegister(op.rd), v1.V2S());
				break;

			case shop_ftrv:
				Add((pinGprs ? x2 : x9), x28, op.rs1.reg_offset());
				Ld1(v0.V4S(), MemOperand((pinGprs ? x2 : x9)));
				Add((pinGprs ? x2 : x9), x28, op.rs2.reg_offset());
				Ld1(v1.V4S(), MemOperand((pinGprs ? x2 : x9), 16, PostIndex));
				Ld1(v2.V4S(), MemOperand((pinGprs ? x2 : x9), 16, PostIndex));
				Ld1(v3.V4S(), MemOperand((pinGprs ? x2 : x9), 16, PostIndex));
				Ld1(v4.V4S(), MemOperand((pinGprs ? x2 : x9), 16, PostIndex));
				Fmul(v5.V4S(), v1.V4S(), s0, 0);
				Fmla(v5.V4S(), v2.V4S(), s0, 1);
				Fmla(v5.V4S(), v3.V4S(), s0, 2);
				Fmla(v5.V4S(), v4.V4S(), s0, 3);
				Add((pinGprs ? x2 : x9), x28, op.rd.reg_offset());
				St1(v5.V4S(), MemOperand((pinGprs ? x2 : x9)));
				break;
			*/

			case shop_frswap:
				if (pinFr) saveFr();
				Add((pinGprs ? x2 : x9), x28, op.rs1.reg_offset());
				Add((pinGprs ? x3 : x10), x28, op.rd.reg_offset());
				Ld4(v0.V2D(), v1.V2D(), v2.V2D(), v3.V2D(), MemOperand((pinGprs ? x2 : x9)));
				Ld4(v4.V2D(), v5.V2D(), v6.V2D(), v7.V2D(), MemOperand((pinGprs ? x3 : x10)));
				St4(v4.V2D(), v5.V2D(), v6.V2D(), v7.V2D(), MemOperand((pinGprs ? x2 : x9)));
				St4(v0.V2D(), v1.V2D(), v2.V2D(), v3.V2D(), MemOperand((pinGprs ? x3 : x10)));
				if (pinFr) loadFr();
				break;

			case shop_cvt_f2i_t:
				{
					const VRegister& from = regalloc.MapVRegister(op.rs1);
					const Register& to = regalloc.MapRegister(op.rd);
					Fcvtzs(to, from);
					Mov(w0, 0x7FFFFF80);
					Cmp(to, w0);
					Mov(w0, 0x7FFFFFFF);
					Csel(to, w0, to, gt);
					Fcmp(from, from);
					Mov(w0, 0x80000000);
					Csel(to, to, w0, vc);
				}
				break;

			case shop_cvt_i2f_n:
			case shop_cvt_i2f_z:
				Scvtf(regalloc.MapVRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;

			default:
				shil_chf[op.op](&op);
				break;
			}
			regalloc.OpEnd(&op);
		}
		regalloc.Cleanup();

		block->relink_offset = (u32)GetBuffer()->GetCursorOffset();
		block->relink_data = 0;

		const u32 exitSize = RelinkBlock(block);
		const auto tailStart = GetBuffer()->GetCursorOffset();
		Bind(&expired);
		scheduler(block->vaddr);
		B(&charge);
		auto *rbi = static_cast<DynaRBI *>(block);
		rbi->exitBytes = exitSize;
		rbi->tailBytes = u32(GetBuffer()->GetCursorOffset()-tailStart);

		Finalize();
		jitWriteProtect(codeBuffer, true);
	}


	void GenContextPointer(const Register& target, u32 offset)
	{
		Add(target, x28, offset);
	}

	int frIndex(u32 offset)
	{
		const u32 first = offsetof(Sh4Context, fr);
		return pinFr && offset >= first && offset <= first+48 ? int((offset-first)/4) : -1;
	}
	void vectorIn(int dest,u32 offset)
	{
		const int base = frIndex(offset);
		if (base >= 0) {
			for (int i=0;i<4;i++) Fmov(VRegister(dest+i,32),VRegister(16+base+i,32));
		} else {
			Ldp(VRegister(dest,32),VRegister(dest+1,32),MemOperand(x28,offset));
			Ldp(VRegister(dest+2,32),VRegister(dest+3,32),MemOperand(x28,offset+8));
		}
	}
	void GenFipr(const VRegister& result, u32 aOffset, u32 bOffset)
	{
		vectorIn(0,aOffset);
		vectorIn(4,bOffset);
		Fcvt(d0, s0); Fcvt(d1, s1); Fcvt(d2, s2); Fcvt(d3, s3);
		Fcvt(d4, s4); Fcvt(d5, s5); Fcvt(d6, s6); Fcvt(d7, s7);
		// Use double intermediates as in the canonical helper.
		// Products of two float inputs are exact in double precision.
		Fmul(d1, d1, d5);
		Fmadd(d0, d0, d4, d1);
		Fmadd(d0, d2, d6, d0);
		Fmadd(d0, d3, d7, d0);
		Fcvt(result, d0);
#ifdef STRICT_MODE
		Label notNaN;
		Fcmp(result, result);
		B(vc, &notNaN);
		Mov(w0, 0x7fbfffff);
		Fmov(result, w0);
		Bind(&notNaN);
#endif
	}


	void GenDispatchBase()
	{
		// In non-MMU execution x27 already points just past the context.
		constexpr uint64_t delta = offsetof(Sh4RCB, cntx) + sizeof(Sh4Context);
		if (!useWindow && (delta & 0xffff) == 0 && delta <= 0xffff0000ULL) {
			Mov(w2, delta);
			Sub(x2, x27, x2);
		} else {
			Sub(x2, x28, offsetof(Sh4RCB, cntx));
		}
	}

	void GenFtrv(u32 outputOffset, u32 inputOffset, u32 matrixOffset)
	{
		const int in = frIndex(inputOffset);
		if (in >= 0) {
			Zip1(v0.V2S(),VRegister(16+in,64).V2S(),VRegister(17+in,64).V2S());
			Zip1(v1.V2S(),VRegister(18+in,64).V2S(),VRegister(19+in,64).V2S());
			Fcvtl(v6.V2D(),v0.V2S());
			Fcvtl(v7.V2D(),v1.V2S());
		} else {
			Ldr(q0, MemOperand(x28, inputOffset));
			Fcvtl(v6.V2D(),v0.V2S());
			Fcvtl2(v7.V2D(),v0.V4S());
		}
		// Match the original helper's first contracted pair, then rows 2/3.
		const int rows[] = {1, 0, 2, 3};
		for (int k = 0; k < 4; ++k) {
			int row = rows[k];
			Ldr(q1, MemOperand(x28, matrixOffset + row * 16));
			Fcvtl(v2.V2D(), v1.V2S());
			Fcvtl2(v3.V2D(), v1.V4S());
			const VRegister& input = row < 2 ? d6 : d7;
			if (k == 0) {
				Fmul(v4.V2D(), v2.V2D(), input, row & 1);
				Fmul(v5.V2D(), v3.V2D(), input, row & 1);
			} else {
				Fmla(v4.V2D(), v2.V2D(), input, row & 1);
				Fmla(v5.V2D(), v3.V2D(), input, row & 1);
			}
		}
		Fcvtn(v4.V2S(), v4.V2D());
		Fcvtn(v5.V2S(), v5.V2D());
#ifdef STRICT_MODE
		Mov(w0, 0x7fbfffff);
		Dup(v7.V2S(), w0);
		Fcmeq(v6.V2S(), v4.V2S(), v4.V2S());
		Bif(v4.V8B(), v7.V8B(), v6.V8B());
		Fcmeq(v6.V2S(), v5.V2S(), v5.V2S());
		Bif(v5.V8B(), v7.V8B(), v6.V8B());
#endif
		// All inputs have been consumed, so output/input aliases are safe.
		const int dst = frIndex(outputOffset);
		if (dst >= 0) {
			Fmov(VRegister(16+dst,32),s4);
			Mov(VRegister(17+dst,32),v4.S(),1);
			Fmov(VRegister(18+dst,32),s5);
			Mov(VRegister(19+dst,32),v5.S(),1);
		} else Stp(d4, d5, MemOperand(x28, outputOffset));
	}

	void canonStart(const shil_opcode *op)
	{
		CC_pars.clear();
	}

	void canonParam(const shil_opcode& op, const shil_param *prm, CanonicalParamType tp)
	{
		switch (tp)
		{

		case CPT_u32:
		case CPT_ptr:
		case CPT_f32:
		case CPT_sh4ctx:
		{
			CC_PS t = { tp, prm };
			CC_pars.push_back(t);
		}
		break;

		case CPT_u64rvL:
		case CPT_u32rv:
			host_reg_to_shil_param(*prm, w0);
			break;

		case CPT_u64rvH:
			Lsr((pinGprs ? x2 : x10), x0, 32);
			host_reg_to_shil_param(*prm, (pinGprs ? w2 : w10));
			break;

		case CPT_f32rv:
			host_reg_to_shil_param(*prm, s0);
			break;
		}
	}

	void canonCall(const shil_opcode *op, void *function)
	{
		int regused = 0;
		int fregused = 0;

		// Args are pushed in reverse order by shil_canonical
		for (int i = CC_pars.size(); i-- > 0;)
		{
			verify(fregused < (int)call_fregs.size() && regused < (int)call_regs.size());
			const shil_param& prm = *CC_pars[i].prm;
			switch (CC_pars[i].type)
			{
			// push the params
			case CPT_u32:
				shil_param_to_host_reg(prm, *call_regs[regused++]);
				break;

			case CPT_f32:
				if (prm.is_reg())
					Fmov(*call_fregs[fregused], regalloc.MapVRegister(prm));
				else if (prm.is_imm())
					Fmov(*call_fregs[fregused], reinterpret_cast<const f32&>(prm._imm));
				else
					verify(prm.is_null());
				fregused++;
				break;

			case CPT_ptr:
				verify(prm.is_reg());
				// push the ptr itself
				GenContextPointer(*call_regs64[regused++], prm.reg_offset());
				break;

			case CPT_sh4ctx:
				GenContextPointer(*call_regs64[regused++], 0);
				break;

			case CPT_u32rv:
			case CPT_u64rvL:
			case CPT_u64rvH:
			case CPT_f32rv:
				// return values are handled in canonParam()
				break;
			}
		}
		verify(!pinGprs || regused<=4);
		GenCallRuntime((void (*)())function);
		for (const CC_PS& ccParam : CC_pars)
		{
			const shil_param& prm = *ccParam.prm;
			if (ccParam.type == CPT_ptr && prm.count() == 2 && regalloc.IsAllocf(prm) && (op->rd._reg == prm._reg || op->rd2._reg == prm._reg))
			{
				// fsca rd param is a pointer to a 64-bit reg so reload the regs if allocated
				Ldr(regalloc.MapVRegister(prm, 0), sh4_context_mem_operand(prm._reg));
				Ldr(regalloc.MapVRegister(prm, 1), sh4_context_mem_operand((Sh4RegType)(prm._reg + 1)));
			}
		}
	}

	MemOperand sh4_context_mem_operand(void *p)
	{
		u32 offset = (u8*)p - (u8*)&sh4ctx;
		verify((offset & 3) == 0 && offset <= 16380);	// FIXME 64-bit regs need multiple of 8 up to 32760
		return MemOperand(x28, offset);
	}
	MemOperand sh4_context_mem_operand(Sh4RegType reg)
	{
		u32 offset = getRegOffset(reg);
		verify((offset & 3) == 0 && offset <= 16380);	// FIXME 64-bit regs need multiple of 8 up to 32760
		return MemOperand(x28, offset);
	}

	void GenReadMemorySlow(u32 size)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		switch (size)
		{
		case 1:
			GenCall(memoryReadStub[0]);
			break;

		case 2:
			GenCall(memoryReadStub[1]);
			break;

		case 4:
			GenCall(memoryReadStub[2]);
			break;

		case 8:
			GenCall(memoryReadStub[3]);
			break;

		default:
			die("1..8 bytes");
			break;
		}
		EnsureCodeSize(start_instruction, read_memory_rewrite_size);
	}

	void GenWriteMemorySlow(u32 size, bool zeroValue = false)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		if (zeroValue) Mov(w1, wzr);
		switch (size)
		{
		case 1:
			if (!zeroValue) Uxtb(w1, w1);
			GenCall(memoryWriteStub[0]);
			break;

		case 2:
			if (!zeroValue) Uxth(w1, w1);
			GenCall(memoryWriteStub[1]);
			break;

		case 4:
			GenCall(memoryWriteStub[2]);
			break;

		case 8:
			GenCall(memoryWriteStub[3]);
			break;

		default:
			die("1..8 bytes");
			break;
		}
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);
	}

	void Mov_2ops(const Register& rd, uint64_t imm)
	{
		int ops = MoveImmediateHelper(this, rd, imm);
		verify(ops == 1 || ops == 2);
		if (ops == 1)
			Nop();
	}

	u32 RelinkBlock(RuntimeBlockInfo *block)
	{
		ptrdiff_t start_offset = GetBuffer()->GetCursorOffset();
		// The CpuRunning tests are needed when transitioning to disabled mmu
		switch (block->BlockType)
		{

		case BET_StaticJump:
		case BET_StaticCall:
			// next_pc = block->BranchBlock;
#ifndef NO_BLOCK_LINKING
			if (block->pBranchBlock != NULL)
			{
				GenBranch((DynaCode *)block->pBranchBlock->code);
				Nop();
				Nop();
				Nop();
			}
			else
			{
				if (!mmu::enabled() && sh4ctx.CpuRunning)
				{
					GenCall(linkBlockGenericStub);
					Nop();
					Nop();
					Nop();
				}
				else
#else
			{
#endif
				{
					Mov_2ops(w29, block->BranchBlock);
					Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
					GenBranch(arm64_no_update);
				}
			}
			break;

		case BET_Cond_0:
		case BET_Cond_1:
			{
				// next_pc = next_pc_value;
				// if (*jdyn == 0)
				//   next_pc = branch_pc_value;

				if (block->has_jcond)
					Mov((pinGprs ? w3 : w11), w29); // shop_jcond preserves the condition in W29
				else if (pinGprs)
					Mov(w3, w7);
				else
					Ldr(w11, sh4_context_mem_operand(&sh4ctx.sr.T));

				Cmp((pinGprs ? w3 : w11), block->BlockType & 1);

				Label branch_not_taken;

				B(ne, &branch_not_taken);
#ifndef NO_BLOCK_LINKING
				if (block->pBranchBlock != NULL)
				{
					GenBranch((DynaCode *)block->pBranchBlock->code);
					Nop();
					Nop();
					Nop();
				}
				else
				{
					if (!mmu::enabled() && sh4ctx.CpuRunning)
					{
						GenCall(linkBlockBranchStub);
						Nop();
						Nop();
						Nop();
					}
					else
#else
				{
#endif
					{
						Mov_2ops(w29, block->BranchBlock);
						Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
						GenBranch(arm64_no_update);
					}
				}

				Bind(&branch_not_taken);

#ifndef NO_BLOCK_LINKING
				if (block->pNextBlock != NULL)
				{
					GenBranch((DynaCode *)block->pNextBlock->code);
					Nop();
					Nop();
					Nop();
				}
				else
				{
					if (!mmu::enabled() && sh4ctx.CpuRunning)
					{
						GenCall(linkBlockNextStub);
						Nop();
						Nop();
						Nop();
					}
					else
#else
				{
#endif
					{
						Mov_2ops(w29, block->NextBlock);
						Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
						GenBranch(arm64_no_update);
					}
				}
			}
			break;

		case BET_DynamicJump:
		case BET_DynamicCall:
		case BET_DynamicRet:
			// next_pc = *jdyn;

			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
			if (!mmu::enabled() && sh4ctx.CpuRunning)
			{
				ptrdiff_t start = GetBuffer()->GetCursorOffset();
				// TODO Call no_update instead (and check CpuRunning less frequently?)
				GenDispatchBase();
				if (RAM_SIZE == 32_MB)
					Ubfx(w1, w29, 1, 24);
				else
					Ubfx(w1, w29, 1, 23);
				Ldr((pinGprs ? x3 : x15), MemOperand(x2, x1, LSL, 3));	// Get block entry point
				Br((pinGprs ? x3 : x15));
				// Keep the relink slot layout; padding follows the branch.
				while (GetBuffer()->GetCursorOffset() - start < 6 * 4)
					Nop();
				verify(GetBuffer()->GetCursorOffset() - start == 6 * 4);
			}
			else
			{
				GenBranch(arm64_no_update);
				for (int i = 0 ; i < 5; i++)
					Nop();
			}

			break;

		case BET_DynamicIntr:
		case BET_StaticIntr:
			if (block->BlockType == BET_StaticIntr)
				// next_pc = next_pc_value;
				Mov(w29, block->NextBlock);
			// else next_pc = *jdyn (already in w29)

			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));

			GenCallRuntime(UpdateINTC);

			Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
			GenBranch(arm64_no_update);

			break;

		default:
			die("Invalid block end type");
		}

		return GetBuffer()->GetCursorOffset() - start_offset;
	}

	void Finalize(bool rewrite = false)
	{
		Label code_end;
		Bind(&code_end);

		FinalizeCode();

		if (!rewrite)
		{
			block->code = GetBuffer()->GetStartAddress<DynarecCodeEntryPtr>();
			block->host_code_size = GetBuffer()->GetSizeInBytes();
			block->host_opcodes = GetLabelAddress<u32*>(&code_end) - GetBuffer()->GetStartAddress<u32*>();

			codeBuffer.advance(block->host_code_size);
		}

		// Flush and invalidate caches
		virtmem::flush_cache(
			CC_RW2RX(GetBuffer()->GetStartAddress<void*>()), CC_RW2RX(GetBuffer()->GetEndAddress<void*>()),
			GetBuffer()->GetStartAddress<void*>(), GetBuffer()->GetEndAddress<void*>());
#if 0
		if (rewrite && block != NULL)
		{
			INFO_LOG(DYNAREC, "BLOCK %08x", block->vaddr);
			Instruction* instr_start = (Instruction*)block->code;
//			Instruction* instr_end = GetLabelAddress<Instruction*>(&code_end);
			Instruction* instr_end = (Instruction*)((u8 *)block->code + block->host_code_size);
			Decoder decoder;
			Disassembler disasm;
			decoder.AppendVisitor(&disasm);
			Instruction* instr;
			for (instr = instr_start; instr < instr_end; instr += kInstructionSize) {
				decoder.Decode(instr);
				INFO_LOG(DYNAREC, "VIXL  %p:  %s",
						   reinterpret_cast<void*>(instr),
						   disasm.GetOutput());
			}
		}
#endif
	}

	// Integer values are 32-bit. Keep Android's platform register X18 untouched.
	void saveFr()
	{
		for (int i=0;i<16;i+=2)
			Stp(VRegister(16+i,32),VRegister(17+i,32),sh4_context_mem_operand(&sh4ctx.fr[i]));
	}
	void loadFr()
	{
		for (int i=0;i<16;i+=2)
			Ldp(VRegister(16+i,32),VRegister(17+i,32),sh4_context_mem_operand(&sh4ctx.fr[i]));
	}
	void pinSave()
	{
		for (unsigned i=0;i<16;i+=2)
		{
			const int h = i < 8 ? 19+i : i;
			Stp(Register(h,32),Register(h+1,32),sh4_context_mem_operand(&sh4ctx.r[i]));
		}
		Str(w7,sh4_context_mem_operand(&sh4ctx.sr.T));
		if (pinCycles) Str(w17,sh4_context_mem_operand(&sh4ctx.cycle_counter));
		if (pinFr) saveFr();
	}
	void pinReload()
	{
		for (unsigned i=0;i<16;i+=2)
		{
			const int h = i < 8 ? 19+i : i;
			Ldp(Register(h,32),Register(h+1,32),sh4_context_mem_operand(&sh4ctx.r[i]));
		}
		Ldr(w7,sh4_context_mem_operand(&sh4ctx.sr.T));
		if (pinCycles) Ldr(w17,sh4_context_mem_operand(&sh4ctx.cycle_counter));
		if (pinFr) loadFr();
	}
	void emitPinThunk()
	{
		pinThunk=GetCursorAddress<DynaCode *>();
		Stp(x4,x5,MemOperand(sp,-48,PreIndex));
		Str(x16,MemOperand(sp,32));
		Stp(x6,lr,MemOperand(sp,16));
		pinSave();
		Ldr(x16,MemOperand(sp,32));
		Blr(x16);
		pinReload();
		Ldp(x6,lr,MemOperand(sp,16));
		Ldp(x4,x5,MemOperand(sp,48,PostIndex));
		Ret();
	}
	void emitWindowStubs(DynaCode *sq32, DynaCode *sq64)
	{
		// 0-3 read, 4-7 write, 8-11 write zero, 12-15 store queue.
		for (int rm=0;rm<=26;rm++)
		{
			if (rm!=0 && (rm<4 || (rm>=16 && rm<=18))) continue;
			for (int k=0;k<16;k++)
			{
				windowHandlers[rm][k]=GetCursorAddress<DynaCode *>();
				// Single call from the fault site. Retain the address test if
				// this same instruction later stores to ordinary memory.
				if (k>=12 && k<16) {
					const Register addr(rm,32);
					Label other;
					Lsr(w2,addr,26);
					Cmp(w2,0x38);
					B(ne,&other);
					And(w2,addr,0x3f);
					if (k&1) Str(k>=14?xzr:x1,MemOperand(x28,x2));
					else Str(k>=14?wzr:w1,MemOperand(x28,x2));
					Ret();
					Bind(&other);
					if (rm) Mov(w0,addr);
					if (k>=14) Mov(w1,wzr);
					GenBranch(memoryWriteStub[2+(k&1)]);
					continue;
				}
				if (rm) Mov(w0,Register(rm,32));
				if ((k>=8 && k<12) || k>=14) Mov(w1,wzr);
				if (k==4) Uxtb(w1,w1);
				if (k==5) Uxth(w1,w1);
				if (k>=12) GenBranch((k&1)?sq64:sq32);
				else if (k>=4) GenBranch(memoryWriteStub[k&3]);
				else GenBranch(memoryReadStub[k]);
			}
		}
	}
	void redirectWindow(unsigned rm, unsigned k)
	{
		verify(rm<32 && k<16 && windowHandlers[rm][k]!=nullptr);
		GenCall(windowHandlers[rm][k]);
	}

	void GenMainloop()
	{
		Label no_update;
		Label intc_sched;
		Label end_mainloop;

		// int arm64_intc_sched(u32 pc, int cycle_counter)
		arm64_intc_sched = GetCursorAddress<DynaCode *>();
		verify((void *)arm64_intc_sched == codeBuffer.getBase());
		useWindow = settings.platform.isConsole() && RAM_SIZE == 16_MB && !mmu::enabled() && virtmem::guestWindow()!=nullptr;
		pinGprs = useWindow;
		pinCycles = pinGprs;
		pinFr = pinGprs;
		B(&intc_sched);

		// Not yet compiled block stub
		// WARNING: this function must be at a fixed address, or transitioning to mmu will fail (switch)
		rdv_SetFailedToFindBlockHandler((void (*)())CC_RW2RX(GetCursorAddress<uintptr_t>()));
		if (pinGprs)
		{
			Label resume;
			B(&resume);
			emitPinThunk();
			Bind(&resume);
		}
		if (mmu::enabled())
		{
			GenCallRuntime(rdv_FailedToFindBlock_pc);
		}
		else
		{
			Mov(w0, w29);
			GenCallRuntime(rdv_FailedToFindBlock);
		}
		Br(x0);

		//
		// void mainloop(void *context)
		//
		mainloop = (void (*)(void *))CC_RW2RX(GetCursorAddress<uintptr_t>());
		// For stack unwinding purposes, we pretend that the entire code block is just one function, with the same
		// unwinding instructions everywhere. This isn't true until the end of the following prolog, but exceptions
		// can only be thrown by called functions so this is good enough.
		unwinder.start(codeBuffer.getBase());

		// Save registers
		Stp(x19, x20, MemOperand(sp, -160, PreIndex));
		unwinder.allocStack(0, 160);
		unwinder.saveReg(0, x19, 160);
		unwinder.saveReg(0, x20, 152);
		Stp(x21, x22, MemOperand(sp, 16));
		unwinder.saveReg(0, x21, 144);
		unwinder.saveReg(0, x22, 136);
		Stp(x23, x24, MemOperand(sp, 32));
		unwinder.saveReg(0, x23, 128);
		unwinder.saveReg(0, x24, 120);
		Stp(x25, x26, MemOperand(sp, 48));
		unwinder.saveReg(0, x25, 112);
		unwinder.saveReg(0, x26, 104);
		Stp(x27, x28, MemOperand(sp, 64));
		unwinder.saveReg(0, x27, 96);
		unwinder.saveReg(0, x28, 88);
		Stp(d14, d15, MemOperand(sp, 80));
		unwinder.saveReg(0, d14, 80);
		unwinder.saveReg(0, d15, 72);
		Stp(d8, d9, MemOperand(sp, 96));
		unwinder.saveReg(0, d8, 64);
		unwinder.saveReg(0, d9, 56);
		Stp(d10, d11, MemOperand(sp, 112));
		unwinder.saveReg(0, d10, 48);
		unwinder.saveReg(0, d11, 40);
		Stp(d12, d13, MemOperand(sp, 128));
		unwinder.saveReg(0, d12, 32);
		unwinder.saveReg(0, d13, 24);
		Stp(x29, x30, MemOperand(sp, 144));
		unwinder.saveReg(0, x29, 16);
		unwinder.saveReg(0, x30, 8);

		Sub(x0, x0, sizeof(Sh4Context));
		Label reenterLabel;
		if (mmu::enabled())
		{
			// Push context
			Stp(x0, x1, MemOperand(sp, -16, PreIndex));
			unwinder.allocStack(0, 16);

			Ldr(x0, reinterpret_cast<uintptr_t>(&jmp_stack));
			Mov(x1, sp);
			Str(x1, MemOperand(x0));

			Bind(&reenterLabel);
			Ldr(x28, MemOperand(sp));	// Set context
			Mov(x27, reinterpret_cast<uintptr_t>(mmu::addressLUT));
		}
		else
		{
			// Use x28 as sh4 context pointer. x27 is callee-saved and
			// otherwise unused without MMU: keep the direct memory base here.
			Mov(x28, x0);
			if (useWindow)
				Mov(x27, reinterpret_cast<uintptr_t>(virtmem::guestWindow()));
			else
				Add(x27, x28, sizeof(Sh4Context));
			if (pinGprs) pinReload();
		}
		Label do_interrupts;

		// w29 is next_pc
		Ldr(w29, MemOperand(x28, offsetof(Sh4Context, pc)));

		//
		// void arm64_no_update()
		//
		Bind(&no_update);				// next_pc _MUST_ be on w29

		Ldr(w0, MemOperand(x28, offsetof(Sh4Context, CpuRunning)));
		Cbz(w0, &end_mainloop);
		if (!mmu::enabled())
		{
			Sub(x2, x28, offsetof(Sh4RCB, cntx));
			if (RAM_SIZE == 32_MB)
				Ubfx(w1, w29, 1, 24);	// 24+1 bits: 32 MB
			else if (RAM_SIZE == 16_MB)
				Ubfx(w1, w29, 1, 23);	// 23+1 bits: 16 MB
			else
				die("Unsupported RAM_SIZE");
			Ldr(x0, MemOperand(x2, x1, LSL, 3));
		}
		else
		{
			Mov(w0, w29);
			GenCallRuntime(bm_GetCodeByVAddr);
		}
		Br(x0);

		Bind(&end_mainloop);
		if (pinGprs) pinSave();
		if (mmu::enabled())
			// Pop context
			Add(sp, sp, 16);
		// Restore registers
		Ldp(x29, x30, MemOperand(sp, 144));
		Ldp(d12, d13, MemOperand(sp, 128));
		Ldp(d10, d11, MemOperand(sp, 112));
		Ldp(d8, d9, MemOperand(sp, 96));
		Ldp(d14, d15, MemOperand(sp, 80));
		Ldp(x27, x28, MemOperand(sp, 64));
		Ldp(x25, x26, MemOperand(sp, 48));
		Ldp(x23, x24, MemOperand(sp, 32));
		Ldp(x21, x22, MemOperand(sp, 16));
		Ldp(x19, x20, MemOperand(sp, 160, PostIndex));
		Ret();

		//
		// int arm64_intc_sched(u32 pc, u32 cycle_counter)
		//
		Bind(&intc_sched);	// w0 is pc, w1 is cycle_counter

		Str(w0, sh4_context_mem_operand(&sh4ctx.pc));
		// Add timeslice to cycle counter
		Add(w1, w1, SH4_TIMESLICE);
		if (pinCycles) Mov(w17,w1);
		else Str(w1, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		Ldr(w0, sh4_context_mem_operand(&sh4ctx.CpuRunning));
		Cbz(w0, &end_mainloop);
		Mov(x29, lr);				// Save link register in case we return
		GenCallRuntime(UpdateSystem_INTC);
		Cbnz(w0, &do_interrupts);
		Mov(lr, x29);
		if (pinCycles) Mov(w0,w17);
		else Ldr(w0, sh4_context_mem_operand(&sh4ctx.cycle_counter));
		Ret();

		Bind(&do_interrupts);
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		B(&no_update);

		//
		// Exception handler
		//
		Label handleExceptionLabel;
		Bind(&handleExceptionLabel);
		if (mmu::enabled())
		{
			Ldr(x0, reinterpret_cast<uintptr_t>(&jmp_stack));
			Ldr(x1, MemOperand(x0));
			Mov(sp, x1);
			B(&reenterLabel);
		}

		// MMU Block check: SR.FD == 1 (FPU enabled)
		// w0: vaddr
		checkBlockFpu = GetCursorAddress<DynaCode *>();
		Label fpu_enabled;
		Ldr((pinGprs ? w2 : w10), sh4_context_mem_operand(&sh4ctx.sr.status));
		Tbz((pinGprs ? w2 : w10), 15, &fpu_enabled);			// test SR.FD bit

		Mov(w1, Sh4Ex_FpuDisabled);	// exception code
		GenCallRuntime(Do_Exception);
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		B(&no_update);
		Bind(&fpu_enabled);
		Ret();

		// MMU Block check: pc == vaddr
		// w0: vaddr, w1: addr
		checkBlockAddr = GetCursorAddress<DynaCode *>();
		Ldr(w2, sh4_context_mem_operand(&sh4ctx.pc));
		Cmp(w2, w0);
		Mov(w0, w1);
		Label blockCheckFailLabel;
		B(&blockCheckFailLabel, ne);
		Ret();

		// Block check fail
		// w0: addr
		Bind(&blockCheckFailLabel);
		GenCallRuntime(rdv_BlockCheckFail);
		if (mmu::enabled())
		{
			Label jumpblockLabel;
			Cbnz(x0, &jumpblockLabel);
			Ldr(w0, sh4_context_mem_operand(&sh4ctx.pc));
			GenCallRuntime(bm_GetCodeByVAddr);
			Bind(&jumpblockLabel);
		}
		Br(x0);

		// Block linking stubs
		linkBlockBranchStub = GetCursorAddress<DynaCode *>();
		Label linkBlockShared;
		Mov(w1, 1);
		B(&linkBlockShared);

		linkBlockNextStub = GetCursorAddress<DynaCode *>();
		Mov(w1, 0);
		B(&linkBlockShared);

		linkBlockGenericStub = GetCursorAddress<DynaCode *>();
		Mov(w1, w29);	// djump/pc -> in case we need it ..

		Bind(&linkBlockShared);
		Sub(x0, lr, 4);	// go before the call
		GenCallRuntime(rdv_LinkBlock);	// returns an RX addr
		Br(x0);

		// Store Queue write handlers
		Label writeStoreQueue32Label;
		Bind(&writeStoreQueue32Label);
		Lsr((pinGprs ? x2 : x7), x0, 26);
		Cmp((pinGprs ? x2 : x7), 0x38);
		GenBranchRuntime(addrspace::write32, Condition::ne);
		And(x0, x0, 0x3f);
		Str(w1, MemOperand(x28, x0));
		Ret();

		Label writeStoreQueue64Label;
		Bind(&writeStoreQueue64Label);
		Lsr((pinGprs ? x2 : x7), x0, 26);
		Cmp((pinGprs ? x2 : x7), 0x38);
		GenBranchRuntime(addrspace::write64, Condition::ne);
		And(x0, x0, 0x3f);
		Str(x1, MemOperand(x28, x0));
		Ret();


		// Shared tail-call stubs keep fault-rewrite slots to three instructions.
		memoryReadStub[0] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::read8SX32);
		memoryReadStub[1] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::read16SX32);
		memoryReadStub[2] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::read32);
		memoryReadStub[3] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::read64);
		memoryWriteStub[0] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::write8);
		memoryWriteStub[1] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::write16);
		memoryWriteStub[2] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::write32);
		memoryWriteStub[3] = GetCursorAddress<DynaCode *>();
		GenBranchRuntime(addrspace::write64);
		if (useWindow)
			emitWindowStubs(GetLabelAddress<DynaCode *>(&writeStoreQueue32Label),
				GetLabelAddress<DynaCode *>(&writeStoreQueue64Label));

		FinalizeCode();
		codeBuffer.advance(GetBuffer()->GetSizeInBytes());

		size_t unwindSize = unwinder.end(codeBuffer.getSize() - 128, (ptrdiff_t)CC_RW2RX(0));
		verify(unwindSize <= 128);

		arm64_no_update = GetLabelAddress<DynaCode *>(&no_update);
		handleException = (void (*)())CC_RW2RX(GetLabelAddress<uintptr_t>(&handleExceptionLabel));
		blockCheckFail = GetLabelAddress<DynaCode *>(&blockCheckFailLabel);
		writeStoreQueue32 = GetLabelAddress<DynaCode *>(&writeStoreQueue32Label);
		writeStoreQueue64 = GetLabelAddress<DynaCode *>(&writeStoreQueue64Label);

		// Flush and invalidate caches
		virtmem::flush_cache(
			CC_RW2RX(GetBuffer()->GetStartAddress<void*>()), CC_RW2RX(GetBuffer()->GetEndAddress<void*>()),
			GetBuffer()->GetStartAddress<void*>(), GetBuffer()->GetEndAddress<void*>());
	}

	void GenWriteStoreQueue(u32 size, bool zeroValue = false)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		if (zeroValue) Mov(w1, wzr);
		if (size == 4)
			GenCall(writeStoreQueue32);
		else
			GenCall(writeStoreQueue64);
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);
	}

private:
	// Runtime branches/calls need to be adjusted if rx space is different to rw space.
	// Therefore can't mix GenBranch with GenBranchRuntime!

	template <typename R, typename... P>
	void GenCallRuntime(R (*function)(P...))
	{
		if (pinGprs) {
			Mov(x16, reinterpret_cast<uintptr_t>(function));
			GenCall(pinThunk);
			return;
		}
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(function) - reinterpret_cast<uintptr_t>(CC_RW2RX(GetBuffer()->GetStartAddress<void*>()));
		verify((offset & 3) == 0);
		if (offset < -128 * 1024 * 1024 || offset > 128 * 1024 * 1024)
		{
			Mov(x4, reinterpret_cast<uintptr_t>(function));
			Blr(x4);
		}
		else
		{
			Label function_label;
			BindToOffset(&function_label, offset);
			Bl(&function_label);
		}
	}

	void GenCall(DynaCode *function)
	{
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(function) - GetBuffer()->GetStartAddress<uintptr_t>();
		verify(offset >= -128 * 1024 * 1024 && offset <= 128 * 1024 * 1024);
		verify((offset & 3) == 0);
		Label function_label;
		BindToOffset(&function_label, offset);
		Bl(&function_label);
	}

   template <typename R, typename... P>
	void GenBranchRuntime(R (*target)(P...), Condition cond = al)
	{
		if (pinGprs) {
			Label done;
			if (cond!=al) B(&done, (Condition)((u32)cond^1));
			Mov(x16, reinterpret_cast<uintptr_t>(target));
			GenBranch(pinThunk);
			Bind(&done);
			return;
		}
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(target) - reinterpret_cast<uintptr_t>(CC_RW2RX(GetBuffer()->GetStartAddress<void*>()));
		verify((offset & 3) == 0);
		if (offset < -128 * 1024 * 1024 || offset > 128 * 1024 * 1024)
		{
			if (cond == al)
			{
				Mov(x4, reinterpret_cast<uintptr_t>(target));
				Br(x4);
			}
			else
			{
				Label skip_target;
				Condition inverse_cond = (Condition)((u32)cond ^ 1);
				
				B(&skip_target, inverse_cond);
				Mov(x4, reinterpret_cast<uintptr_t>(target));
				Br(x4);
				Bind(&skip_target);
			}
		}
		else
		{
			Label target_label;
			BindToOffset(&target_label, offset);
			if (cond == al)
				B(&target_label);
			else
				B(&target_label, cond);
		}
	}

	void GenBranch(DynaCode *code, Condition cond = al)
	{
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(code) - GetBuffer()->GetStartAddress<uintptr_t>();
		verify(offset >= -128 * 1024 * 1024 && offset < 128 * 1024 * 1024);
		verify((offset & 3) == 0);
		Label code_label;
		BindToOffset(&code_label, offset);
		if (cond == al)
			B(&code_label);
		else
			B(&code_label, cond);
	}

	void genMmuLookup(const shil_opcode& op, u32 write)
	{
		if (mmu::enabled())
		{
			Label inCache;
			Label done;

			Lsr(w1, w0, 12);
			Ldr(w1, MemOperand(x27, x1, LSL, 2));
			Cbnz(w1, &inCache);
			Mov(w1, block->vaddr + op.guest_offs - (op.delay_slot ? 2 : 0));	// pc
			mmu::dynlookup_t dynLookup = mmu::getDynarecLookupFunc(write);
			GenCallRuntime(dynLookup);
			B(&done);
			Bind(&inCache);
			And(w0, w0, 0xFFF);
			Orr(w0, w0, w1);
			Bind(&done);
		}
	}

	void GenReadMemory(const shil_opcode& op, size_t opid, bool optimise)
	{
		if (GenReadMemoryImmediate(op))
			return;

		if (optimise && addrspace::virtmemEnabled() && !mmu::enabled())
		{
			// Preserve an allocated address register until the rewrite prefix.
			const Register& address = GenMemAddr(op);
			// This move must survive replacing the entire fast-access slot.
			if (!useWindow && address.GetCode() != w0.GetCode())
				Mov(w0, address);
			GenReadMemoryFast(op, opid, &address);
		}
		else
		{
			GenMemAddr(op, &w0);
			genMmuLookup(op, 0);
			if (!optimise || !GenReadMemoryFast(op, opid))
				GenReadMemorySlow(op.size);
		}

		if (op.size < 8)
			host_reg_to_shil_param(op.rd, w0);
		else
			host_reg_to_shil_param(op.rd, x0);
	}

	bool GenReadMemoryImmediate(const shil_opcode& op)
	{
		if (!op.rs1.is_imm())
			return false;
		void *ptr;
		bool isram;
		u32 addr;
		if (!rdv_readMemImmediate(op.rs1._imm, op.size, ptr, isram, addr, block))
			return false;

		if (isram)
		{
			Ldr(x1, reinterpret_cast<uintptr_t>(ptr));	// faster than Mov
			if (regalloc.IsAllocAny(op.rd))
			{
				switch (op.size)
				{
				case 1:
					Ldrsb(regalloc.MapRegister(op.rd), MemOperand(x1));
					break;

				case 2:
					Ldrsh(regalloc.MapRegister(op.rd), MemOperand(x1));
					break;

				case 4:
					if (op.rd.is_r32f())
						Ldr(regalloc.MapVRegister(op.rd), MemOperand(x1));
					else
						Ldr(regalloc.MapRegister(op.rd), MemOperand(x1));
					break;

				case 8:
					Ldp(regalloc.MapVRegister(op.rd, 0), regalloc.MapVRegister(op.rd, 1), MemOperand(x1));
					break;

				default:
					die("Invalid size");
					break;
				}
			}
			else
			{
				switch (op.size)
				{
				case 1:
					Ldrsb(w1, MemOperand(x1));
					break;

				case 2:
					Ldrsh(w1, MemOperand(x1));
					break;

				case 4:
					Ldr(w1, MemOperand(x1));
					break;

				case 8:
					Ldr(x1, MemOperand(x1));
					break;

				default:
					die("Invalid size");
					break;
				}
				if (op.size == 8)
					Str(x1, sh4_context_mem_operand(op.rd._reg));
				else
					Str(w1, sh4_context_mem_operand(op.rd._reg));
			}
		}
		else
		{
			// Not RAM
			if (op.size == 8)
			{
				// Need to call the handler twice
				Mov(w0, addr);
				GenCallRuntime((void (*)())ptr);
				if (regalloc.IsAllocf(op.rd))
					Fmov(regalloc.MapVRegister(op.rd, 0), w0);
				else
					Str(w0, sh4_context_mem_operand(op.rd._reg));

				Mov(w0, addr + 4);
				GenCallRuntime((void (*)())ptr);
				if (regalloc.IsAllocf(op.rd))
					Fmov(regalloc.MapVRegister(op.rd, 1), w0);
				else
					Str(w0, sh4_context_mem_operand((Sh4RegType)(op.rd._reg + 1)));
			}
			else
			{
				Mov(w0, addr);

				switch(op.size)
				{
				case 1:
					GenCallRuntime((void (*)())ptr);
					Sxtb(w0, w0);
					break;

				case 2:
					GenCallRuntime((void (*)())ptr);
					Sxth(w0, w0);
					break;

				case 4:
					GenCallRuntime((void (*)())ptr);
					break;

				default:
					die("Invalid size");
					break;
				}

				if (regalloc.IsAllocg(op.rd))
					Mov(regalloc.MapRegister(op.rd), w0);
				else
				{
					verify(regalloc.IsAllocf(op.rd));
					Fmov(regalloc.MapVRegister(op.rd), w0);
				}
			}
		}

		return true;
	}

	bool GenReadMemoryFast(const shil_opcode& op, size_t opid, const Register *directAddress = nullptr)
	{
		// Direct memory access. Need to handle SIGSEGV and rewrite block as needed. See rewrite()
		if (!addrspace::virtmemEnabled())
			return false;

		if (useWindow && directAddress)
		{
			const MemOperand mem(x27, directAddress->W(), UXTW);
			switch (op.size)
			{
			case 1: Ldrsb(w0, mem); break;
			case 2: Ldrsh(w0, mem); break;
			case 4: Ldr(w0, mem); break;
			case 8: Ldr(x0, mem); break;
			default: die("Invalid access size");
			}
			return true;
		}

		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		// WARNING: the rewrite code relies on having 2 ops before the memory access
		// Update rewrite (and perhaps read_memory_rewrite_size) if adding or removing code
		if (directAddress != nullptr)
		{
			// Exactly two instructions precede the faulting access. x0 must
			// hold the original guest address for slow-handler/SQ rewriting.
			Ubfx(x1, directAddress->X(), 0, 29);
			// Guest address preparation is outside this replaceable slot.
			Nop();
		}
		else
		{
			Ubfx(x1, x0, 0, 29);
			Add(x1, x1, sizeof(Sh4Context), LeaveFlags);
		}

		switch (op.size)
		{
		case 1:
			Ldrsb(w0, MemOperand(directAddress != nullptr ? x27 : x28, x1));
			break;

		case 2:
			Ldrsh(w0, MemOperand(directAddress != nullptr ? x27 : x28, x1));
			break;

		case 4:
			Ldr(w0, MemOperand(directAddress != nullptr ? x27 : x28, x1));
			break;

		case 8:
			Ldr(x0, MemOperand(directAddress != nullptr ? x27 : x28, x1));
			break;
		}
		EnsureCodeSize(start_instruction, read_memory_rewrite_size);

		return true;
	}

	void GenWriteMemory(const shil_opcode& op, size_t opid, bool optimise)
	{
		if (GenWriteMemoryImmediate(op))
			return;

		const Register *directAddress = nullptr;
		if (optimise && addrspace::virtmemEnabled() && !mmu::enabled())
		{
			directAddress = &GenMemAddr(op);
			if (!useWindow && directAddress->GetCode() != w0.GetCode())
				Mov(w0, *directAddress);
		}
		else
			GenMemAddr(op, &w0);
		genMmuLookup(op, 1);

		const bool zeroValue = directAddress != nullptr && op.rs2.is_imm() && op.rs2._imm == 0;
		if (!zeroValue) {
			if (op.size != 8) shil_param_to_host_reg(op.rs2, w1);
			else shil_param_to_host_reg(op.rs2, x1);
		}
		if (optimise && GenWriteMemoryFast(op, opid, directAddress, zeroValue))
			return;

		GenWriteMemorySlow(op.size);
	}

	bool GenWriteMemoryImmediate(const shil_opcode& op)
	{
		if (!op.rs1.is_imm())
			return false;

		void *ptr;
		bool isram;
		u32 addr;
		if (!rdv_writeMemImmediate(op.rs1._imm, op.size, ptr, isram, addr, block))
			return false;

		if (isram)
		{
			Register reg2;
			if (op.rs2.is_imm())
			{
				Mov(w1, op.rs2._imm);
				reg2 = w1;
			}
			else if (regalloc.IsAllocg(op.rs2))
			{
				reg2 = regalloc.MapRegister(op.rs2);
			}
			else if (op.size == 8)
			{
				shil_param_to_host_reg(op.rs2, x1);
				reg2 = x1;
			}
			else if (regalloc.IsAllocf(op.rs2))
			{
				Fmov(w1, regalloc.MapVRegister(op.rs2));
				reg2 = w1;
			}
			else
				die("Invalid rs2 param");

			Ldr(x0, reinterpret_cast<uintptr_t>(ptr));
			switch (op.size)
			{
			case 1:
				Strb(reg2, MemOperand(x0));
				break;

			case 2:
				Strh(reg2, MemOperand(x0));
				break;

			case 4:
				Str(reg2, MemOperand(x0));
				break;

			case 8:
				Str(reg2, MemOperand(x0));
				break;

			default:
				die("Invalid size");
				break;
			}
		}
		else
		{
			// Not RAM
			Mov(w0, addr);
			shil_param_to_host_reg(op.rs2, x1);
			if (op.size == 8)
			{
				// Need to call the handler twice
				GenCallRuntime((void (*)())ptr);

				Mov(w0, addr + 4);
				shil_param_to_host_reg(op.rs2, x1);
				Lsr(x1, x1, 32);
				GenCallRuntime((void (*)())ptr);
			}
			else
			{
				if (op.size == 1)
					Uxtb(w1, w1);
				else if (op.size == 2)
					Uxth(w1, w1);
				GenCallRuntime((void (*)())ptr);
			}
		}

		return true;
	}

	bool GenWriteMemoryFast(const shil_opcode& op, size_t opid, const Register *directAddress = nullptr, bool zeroValue = false)
	{
		// Direct memory access. Need to handle SIGSEGV and rewrite block as needed. See rewrite()
		if (!addrspace::virtmemEnabled())
			return false;

		if (useWindow && directAddress)
		{
			const MemOperand mem(x27, directAddress->W(), UXTW);
			switch (op.size)
			{
			case 1: Strb(zeroValue ? wzr : w1, mem); break;
			case 2: Strh(zeroValue ? wzr : w1, mem); break;
			case 4: Str(zeroValue ? wzr : w1, mem); break;
			case 8: Str(zeroValue ? xzr : x1, mem); break;
			default: die("Invalid access size");
			}
			return true;
		}

		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		// WARNING: the rewrite code relies on having 2 ops before the memory access
		// Update rewrite (and perhaps write_memory_rewrite_size) if adding or removing code
		if (directAddress != nullptr)
		{
			// Exactly two instructions precede the faulting access. x0 must
			// hold the original guest address for slow-handler/SQ rewriting.
			Ubfx(x7, directAddress->X(), 0, 29);
			// Guest address preparation is outside this replaceable slot.
			Nop();
		}
		else
		{
			Ubfx(x7, x0, 0, 29);
			Add(x7, x7, sizeof(Sh4Context), LeaveFlags);
		}

		switch(op.size)
		{
		case 1:
			Strb(zeroValue ? wzr : w1, MemOperand(directAddress != nullptr ? x27 : x28, x7));
			break;

		case 2:
			Strh(zeroValue ? wzr : w1, MemOperand(directAddress != nullptr ? x27 : x28, x7));
			break;

		case 4:
			Str(zeroValue ? wzr : w1, MemOperand(directAddress != nullptr ? x27 : x28, x7));
			break;

		case 8:
			Str(zeroValue ? xzr : x1, MemOperand(directAddress != nullptr ? x27 : x28, x7));
			break;
		}
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);

		return true;
	}

	void EnsureCodeSize(Instruction *start_instruction, int code_size)
	{
		while (GetCursorAddress<Instruction *>() - start_instruction < code_size * kInstructionSize)
			Nop();
		verify (GetCursorAddress<Instruction *>() - start_instruction == code_size * kInstructionSize);
	}

	void CheckBlock(bool force_checks, RuntimeBlockInfo* block)
	{
		if (mmu::enabled())
		{
			// Verify that pc == block->vaddr
			Mov(w0, block->vaddr);
			Mov(w1, block->addr);
			GenCall(checkBlockAddr);
		}

		if (force_checks)
		{
			// Verify that the block hasn't been modified
			Label blockcheck_fail;
			s32 sz = block->sh4_code_size;
			u8* ptr = GetMemPtr(block->addr, sz);
			if (ptr != NULL)
			{
				Ldr((pinGprs ? x1 : x9), reinterpret_cast<uintptr_t>(ptr));

				while (sz > 0)
				{
					if (sz >= 8)
					{
						Ldr((pinGprs ? x2 : x10), MemOperand((pinGprs ? x1 : x9), 8, PostIndex));
						Ldr((pinGprs ? x3 : x11), *(u64*)ptr);
						Cmp((pinGprs ? x2 : x10), (pinGprs ? x3 : x11));
						sz -= 8;
						ptr += 8;
					}
					else if (sz >= 4)
					{
						Ldr((pinGprs ? w2 : w10), MemOperand((pinGprs ? x1 : x9), 4, PostIndex));
						Ldr((pinGprs ? w3 : w11), *(u32*)ptr);
						Cmp((pinGprs ? w2 : w10), (pinGprs ? w3 : w11));
						sz -= 4;
						ptr += 4;
					}
					else
					{
						Ldrh((pinGprs ? w2 : w10), MemOperand((pinGprs ? x1 : x9), 2, PostIndex));
						Mov((pinGprs ? w3 : w11), *(u16*)ptr);
						Cmp((pinGprs ? w2 : w10), (pinGprs ? w3 : w11));
						sz -= 2;
						ptr += 2;
					}
					B(ne, &blockcheck_fail);
				}
			}

			Label blockcheck_success;
			B(&blockcheck_success);
			Bind(&blockcheck_fail);
			Mov(w0, block->addr);
			GenBranch(blockCheckFail);

			Bind(&blockcheck_success);
		}

		if (mmu::enabled() && block->has_fpu_op)
		{
			// Verify that the FPU is enabled
			Mov(w0, block->vaddr);
			GenCall(checkBlockFpu);
		}
	}

	void shil_param_to_host_reg(const shil_param& param, const Register& reg)
	{
		if (param.is_imm())
		{
			Mov(reg, param._imm);
		}
		else if (param.is_reg())
		{
			if (param.is_r64f() && !regalloc.IsAllocf(param))
			{
				Ldr(reg, sh4_context_mem_operand(param._reg));
			}
			else if (param.is_r32f() || param.is_r64f())
			{
				if (regalloc.IsAllocf(param))
					Fmov(reg.W(), regalloc.MapVRegister(param, 0));
				else
					Ldr(reg.W(), sh4_context_mem_operand(param._reg));
				if (param.is_r64f())
				{
					Fmov((pinGprs ? w3 : w15), regalloc.MapVRegister(param, 1));
					Bfm(reg, (pinGprs ? x3 : x15), 32, 31);
				}
			}
			else
			{
				if (regalloc.IsAllocg(param))
					Mov(reg.W(), regalloc.MapRegister(param));
				else
					Ldr(reg.W(), sh4_context_mem_operand(param._reg));
			}
		}
		else
		{
			verify(param.is_null());
		}
	}

	void host_reg_to_shil_param(const shil_param& param, const CPURegister& reg)
	{
		if (reg.Is64Bits())
		{
			if (regalloc.IsAllocf(param))
			{
				verify(param.count() == 2);
				Fmov(regalloc.MapVRegister(param, 0), reg.W());
				Lsr(reg.X(), reg.X(), 32);
				Fmov(regalloc.MapVRegister(param, 1), reg.W());
			}
			else
			{
				Str((const Register&)reg, sh4_context_mem_operand(param._reg));
			}
		}
		else if (regalloc.IsAllocg(param))
		{
			if (reg.IsRegister())
				Mov(regalloc.MapRegister(param), (const Register&)reg);
			else
				Fmov(regalloc.MapRegister(param), (const VRegister&)reg);
		}
		else if (regalloc.IsAllocf(param))
		{
			if (reg.IsVRegister())
				Fmov(regalloc.MapVRegister(param), (const VRegister&)reg);
			else
				Fmov(regalloc.MapVRegister(param), (const Register&)reg);
		}
		else
		{
			Str(reg, sh4_context_mem_operand(param._reg));
		}
	}

	struct CC_PS
	{
		CanonicalParamType type;
		const shil_param *prm;
	};
	std::vector<CC_PS> CC_pars;
	std::vector<const WRegister*> call_regs;
	std::vector<const XRegister*> call_regs64;
	std::vector<const VRegister*> call_fregs;
	Arm64RegAlloc regalloc;
	RuntimeBlockInfo* block = NULL;
	const int read_memory_rewrite_size = 3;	// two address instructions and access; slow handlers use nearby stubs
	const int write_memory_rewrite_size = 3; // ubfx, add, str
	Sh4Context& sh4ctx;
	Sh4CodeBuffer& codeBuffer;
};

class Arm64Dynarec : public Sh4Dynarec
{
public:
	Arm64Dynarec() {
		sh4Dynarec = this;
	}

	void init(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer) override
	{
		INFO_LOG(DYNAREC, "Initializing the ARM64 dynarec");
		this->sh4ctx = &sh4ctx;
		this->codeBuffer = &codeBuffer;
	}

	void reset() override
	{
		unwinder.clear();
		::mainloop = nullptr;

		if (sh4ctx->CpuRunning)
		{
			// Force the dynarec out of mainloop() to regenerate it
			sh4ctx->CpuRunning = 0;
			restarting = true;
		}
		else
			generate_mainloop();
	}

	void term() override
	{
		unwinder.clear();
		this->sh4ctx = nullptr;
		this->codeBuffer = nullptr;
	}

	void mainloop(void* v_cntx) override
	{
		try {
			do {
				restarting = false;
				generate_mainloop();

				::mainloop(v_cntx);
				if (restarting && !emu.restartCpu())
					restarting = false;
			} while (restarting);
		} catch (const SH4ThrownException&) {
			ERROR_LOG(DYNAREC, "SH4ThrownException in mainloop");
			throw FlycastException("Fatal: Unhandled SH4 exception");
		}
	}

	void compile(RuntimeBlockInfo* block, bool smc_checks, bool optimise) override
	{
		verify(codeBuffer->getFreeSpace() >= 16 * 1024);

		compiler = new Arm64Assembler(*sh4ctx, *codeBuffer);

		compiler->compileBlock(block, smc_checks, optimise);

		delete compiler;
		compiler = nullptr;
	}

	void canonStart(const shil_opcode *op) override
	{
		compiler->canonStart(op);
	}

	void canonParam(const shil_opcode *op, const shil_param *par, CanonicalParamType tp) override
	{
		compiler->canonParam(*op, par, tp);
	}

	void canonCall(const shil_opcode *op, void *function) override
	{
		compiler->canonCall(op, function);
	}

	void canonFinish(const shil_opcode *op) override {
	}

	void generate_mainloop()
	{
		if (::mainloop != nullptr)
			return;
		jitWriteProtect(*codeBuffer, false);
		compiler = new Arm64Assembler(*sh4ctx, *codeBuffer);

		compiler->GenMainloop();

		delete compiler;
		compiler = nullptr;
		jitWriteProtect(*codeBuffer, true);
	}

	RuntimeBlockInfo* allocateBlock() override
	{
		generate_mainloop();
		return new DynaRBI(*sh4ctx, *codeBuffer);
	}

	void handleException(host_context_t &context) override
	{
		context.pc = (uintptr_t)::handleException;
	}

	bool rewrite(host_context_t &context, void *faultAddress) override
	{
		constexpr u32 STR_LDR_MASK = 0xFFE0EC00;

		static const u32 armv8_mem_ops[] = {
				0x38E06800,		// Ldrsb
				0x78E06800,		// Ldrsh
				0xB8606800,		// Ldr w
				0xF8606800,		// Ldr x
				0x38206800,		// Strb
				0x78206800,		// Strh
				0xB8206800,		// Str w
				0xF8206800,		// Str x
		};
		static const bool read_ops[] = {
				true,
				true,
				true,
				true,
				false,
				false,
				false,
				false,
		};
		static const u32 op_sizes[] = {
				1,
				2,
				4,
				8,
				1,
				2,
				4,
				8,
		};

		if (codeBuffer == nullptr)
			// init() not called yet
			return false;
		//LOGI("Sh4Dynarec::rewrite pc %zx\n", context.pc);
		u32 *code_ptr = (u32 *)CC_RX2RW(context.pc);
		if ((u8 *)code_ptr < (u8 *)codeBuffer->getBase()
				|| (u8 *)code_ptr >= (u8 *)codeBuffer->getBase() + codeBuffer->getSize())
			return false;
		jitWriteProtect(*codeBuffer, false);
		u32 armv8_op = *code_ptr;
		bool is_read = false;
		u32 size = 0;
		bool found = false;
		u32 masked = armv8_op & STR_LDR_MASK;
		const bool compact = (armv8_op & 0x0000e000u) == 0x4000u
			&& ((armv8_op>>5)&31)==27 && useWindow;
		if (compact) masked |= 0x2000u;
		for (u32 i = 0; i < std::size(armv8_mem_ops); i++)
		{
			if (masked == armv8_mem_ops[i])
			{
				size = op_sizes[i];
				is_read = read_ops[i];
				found = true;
				break;
			}
		}
		verify(found);

		// A window access is one instruction. Its stub reconstructs the
		// full address from Rm even on every subsequent invocation.
		u32 *code_rewrite = compact ? code_ptr : code_ptr - 2;
		Arm64Assembler *assembler = new Arm64Assembler(*sh4ctx, *codeBuffer, code_rewrite);
		const bool zeroValue = !is_read && (armv8_op & 31) == 31;
		if (compact)
		{
			const unsigned rm=(armv8_op>>16)&31;
			const u32 va=u32(uintptr_t(faultAddress)-uintptr_t(virtmem::guestWindow()));
			const unsigned index = size==1?0:size==2?1:size==4?2:3;
			const bool sq=!is_read && size>=4 && (va>>26)==0x38;
			const unsigned k=sq ? 12+(zeroValue?2:0)+(size==8) :
				(is_read ? 0 : zeroValue ? 8 : 4)+index;
			assembler->redirectWindow(rm,k);
		}
		else if (is_read)
			assembler->GenReadMemorySlow(size);
		else if (!is_read && size >= 4 && (context.x0 >> 26) == 0x38)
			assembler->GenWriteStoreQueue(size, zeroValue);
		else
			assembler->GenWriteMemorySlow(size, zeroValue);
		assembler->Finalize(true);
		delete assembler;
		context.pc = (uintptr_t)CC_RW2RX(code_rewrite);
		jitWriteProtect(*codeBuffer, true);

		return true;
	}

private:
	Arm64Assembler* compiler = nullptr;
	bool restarting = false;
	Sh4Context *sh4ctx = nullptr;
	Sh4CodeBuffer *codeBuffer = nullptr;
};

static Arm64Dynarec instance;

u32 DynaRBI::Relink()
{
#ifndef NO_BLOCK_LINKING
	//printf("DynaRBI::Relink %08x\n", this->addr);
	jitWriteProtect(codeBuffer, false);
	Arm64Assembler *compiler = new Arm64Assembler(sh4ctx, codeBuffer, (u8 *)this->code + this->relink_offset);

	u32 code_size = compiler->RelinkBlock(this);
	if (tailBytes) {
		verify(code_size <= exitBytes);
		code_size = exitBytes + tailBytes;
	}
	compiler->Finalize(true);
	delete compiler;
	jitWriteProtect(codeBuffer, true);

	return code_size;
#else
	return 0;
#endif
}

void Arm64RegAlloc::Preload(u32 reg, eReg nreg)
{
	assembler->Ldr(Register(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Writeback(u32 reg, eReg nreg)
{
	assembler->Str(Register(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
bool Arm64RegAlloc::WritebackPair(u32 reg1, eReg host1, u32 reg2, eReg host2)
{
	u32 first = getRegOffset((Sh4RegType)reg1);
	u32 second = getRegOffset((Sh4RegType)reg2);
	if (second != first + 4 || first > 252 || (first & 3) != 0) return false;
	assembler->Stp(Register(host1, 32), Register(host2, 32), MemOperand(x28, first));
	return true;
}

void Arm64RegAlloc::Preload_FPU(u32 reg, eFReg nreg)
{
	assembler->Ldr(VRegister(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Writeback_FPU(u32 reg, eFReg nreg)
{
	assembler->Str(VRegister(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
#endif	// FEAT_SHREC == DYNAREC_JIT
