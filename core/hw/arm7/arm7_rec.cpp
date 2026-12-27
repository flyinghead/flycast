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

#if	FEAT_AREC != DYNAREC_NONE

#include "arm7_rec.h"
#include "arm7_clock.h"
#include "hw/aica/aica_if.h"
#include "oslib/virtmem.h"

#include <map>
#include <vector>

namespace aica::arm::recompiler
{

constexpr int MAX_INSTRUCTIONS = 32;		// compiled at a time
constexpr u32 MAX_CODE_SIZE = 128_KB;		// for that many, more than enough

DECLARE_CODE_CACHE(ARM7_TCB, CACHE_SIZE)

u8 *codeCache;
ptrdiff_t rx_offset;
u32 entryPoints[ARAM_SIZE_MAX / 4];
RunFunction runCode;

static u32 opcodes[ARAM_SIZE_MAX / 4];	// what was compiled
static std::vector<u32> compiled;		// addresses with an entry point
static u32 codeSize;

static u32 readOpcode(u32 pc) {
	return *(u32 *)&aica_ram[pc];
}

class Compiler
{
	Emitter& e;
	u32 pc = 0;
	u32 opcode = 0;
	std::map<u32, Emitter::Label> targets;
	Emitter::Label interpretLabel = -1;
	Emitter::Label changedLabel = -1;
	Emitter::Label sampleEndLabel = -1;
	struct Exit {
		Emitter::Label label;
		u32 pc;
		Result result;
	};
	std::vector<Exit> exits;

	Emitter::Label exitLabel(Emitter::Label& label, Result result)
	{
		if (label == -1)
		{
			label = e.newLabel();
			exits.push_back({ label, pc, result });
		}
		return label;
	}
	Emitter::Label toInterpreter() { return exitLabel(interpretLabel, Interpret); }
	Emitter::Label changed() { return exitLabel(changedLabel, Compile); }
	Emitter::Label sampleEnd() { return exitLabel(sampleEndLabel, SampleEnd); }

	// A time that is known when the code runs: a register + offset, in slots
	struct SlotTime
	{
		Reg reg;
		int offset;
		SlotTime operator+(int slots) const { return { reg, offset + slots }; }
	};

	// SlotClock, but it emits code that works the same times out
	class CompiledSlotClock : public StepClock<SlotTime>
	{
		Compiler& c;
		int lookups = 0;

		// The end of up to four accesses in a row, and of all but the last if previous is a register
		void emitAccessEnd(Reg end, int count, Reg previous) {
			c.e.cachedAccessEnd(end, now.reg, 4 * now.offset + count - 1, previous);
		}

	public:
		explicit CompiledSlotClock(Compiler& c) : StepClock({ NOW, 0 }, { LAST, 0 }, { PREVIOUS, 0 }), c(c) {}

		void access(int count)
		{
			constexpr int ACCESS_SLOTS = ACCESS_CYCLES / CYCLES_PER_SLOT;
			for (; count > 0; count -= 4)
			{
				// Only the last two are needed
				auto temp = [&] { return (Reg)(T0 + lookups++ % 3); };
				const Reg previous = count > 1 && count <= 4 ? temp() : NO_REG;
				const Reg end = temp();
				emitAccessEnd(end, std::min(count, 4), previous);
				if (previous != NO_REG)
					step({ previous, -ACCESS_SLOTS }, { previous, 0 });
				step({ end, -ACCESS_SLOTS }, { end, 0 });
			}
		}

		void internal(int count)
		{
			for (; count > 0; count--)
			{
				// SlotClock may have to wait after a step that ends at cycle zero
				c.e.jumpIfBelow(now.reg, SAMPLE_START_SLOT - now.offset, c.toInterpreter());
				step(now, now + 1);
			}
		}

		// The interpreter runs these
		void registerAccess(int count) { verify(count == 0); }

		// Leave before the instruction changes anything if it doesn't fit in the sample.
		void commit()
		{
			c.e.jumpIfAbove(now.reg, LAST_END_SLOT - now.offset, c.sampleEnd());
			c.e.add(PREVIOUS, previousStep.reg, previousStep.offset);
			c.e.add(LAST, lastStep.reg, lastStep.offset);
			c.e.add(NOW, now.reg, now.offset);
		}
	};

	// Changes T0 to T2
	void spendTime(const Steps& steps)
	{
		CompiledSlotClock clock(*this);
		takeSteps(clock, steps);
		clock.commit();
	}

	void loadReg(Reg rd, int armReg, u32 pcOffset = 8)
	{
		if (armReg == RN_PC)
			e.mov(rd, pc + pcOffset);
		else
			e.loadArmReg(rd, armReg);
	}

	void jumpTo(u32 target)
	{
		if ((target & 3) != 0 || target >= ARAM_SIZE)
		{
			e.exit(target, Interpret);
			return;
		}
		if (entryPoints[target / 4] != 0)
		{
			e.jumpToCode(entryPoints[target / 4]);
			return;
		}
		auto it = targets.find(target);
		if (it == targets.end())
			it = targets.emplace(target, e.newLabel()).first;
		e.jump(it->second);
	}

	enum class Outcome
	{
		NotSupported,	// the interpreter must run it
		Continues,		// the next instruction follows
		Jumps			// nothing follows
	};

	Outcome multiply()
	{
		// rd and rn are the other way round than in other instructions
		const int rd = (opcode >> 16) & 15;
		const int rn = (opcode >> 12) & 15;
		const int rs = (opcode >> 8) & 15;
		const int rm = opcode & 15;
		const bool accumulate = opcode & (1 << 21);
		if (rd == RN_PC || rs == RN_PC || rm == RN_PC || (accumulate && rn == RN_PC))
			return Outcome::NotSupported;
		e.loadArmReg(T3, rs);
		e.multiplySteps(T1, T3);
		e.cachedAccessEnd(T0, NOW, 0);
		e.jumpIfBelow(T0, SAMPLE_START_SLOT, toInterpreter());
		e.alu(Alu::ADD, T1, T0);
		e.jumpIfAbove(T1, LAST_END_SLOT, sampleEnd());
		// The hidden step has no length. The step before it took one slot.
		e.add(PREVIOUS, T1, -1);
		e.mov(LAST, T1);
		e.mov(NOW, T1);

		e.loadArmReg(T0, rm);
		e.mul(T0, T3);
		if (accumulate)
		{
			e.loadArmReg(T1, rn);
			e.alu(Alu::ADD, T0, T1);
		}
		e.storeArmReg(rd, T0);
		if (opcode & (1 << 20))
			e.logicFlags(T0, NO_REG);
		return Outcome::Continues;
	}

	Outcome readStatus()
	{
		const int rd = (opcode >> 12) & 15;
		if (rd == RN_PC)
			return Outcome::NotSupported;
		spendTime(stepsOf(opcode));
		if (opcode & (1 << 22))
			e.loadArmReg(T0, RN_SPSR);
		else
		{
			// CPUUpdateCPSR preserves the F bit even when FIQ is enabled.
			e.loadValue(T0, &armMode, false);
			e.alu(Alu::AND, T0, 0x1fu);
			e.loadValue(T1, &armIrqEnable, true);
			e.shift(Shift::LSL, T1, 7);
			e.alu(Alu::ORR, T0, T1);
			e.loadValue(T1, &armFiqEnable, true);
			e.shift(Shift::LSL, T1, 6);
			e.alu(Alu::ORR, T0, T1);
			e.alu(Alu::EOR, T0, 0xc0u);
			e.loadArmReg(T1, RN_CPSR);
			e.alu(Alu::AND, T1, 0x40u);
			e.alu(Alu::ORR, T0, T1);
			e.loadArmReg(T1, RN_PSR_FLAGS);
			e.alu(Alu::AND, T1, 0xf0000000u);
			e.alu(Alu::ORR, T0, T1);
			e.storeArmReg(RN_CPSR, T0);
		}
		e.storeArmReg(rd, T0);
		return Outcome::Continues;
	}

	// The PC is one more word ahead when an instruction shifts by a register
	static bool shiftsByReg(u32 op) {
		return (op & (1 << 25)) == 0 && (op & 0x10) != 0;
	}
	u32 pcOffset() const {
		return shiftsByReg(opcode) ? 12 : 8;
	}

	struct SecondOperand
	{
		Operand value;
		Operand carry;		// NO_REG: the flag doesn't change
	};

	// An immediate, or a shifted register in T1. The new carry flag, if needed, goes to T2.
	SecondOperand secondOperand(bool needCarry)
	{
		if (opcode & (1 << 25))
		{
			const int rotate = (opcode >> 7) & 0x1e;
			const u32 v = opcode & 0xff;
			if (rotate == 0)
				return { v, NO_REG };
			const u32 rotated = (v >> rotate) | (v << (32 - rotate));
			return { rotated, rotated >> 31 };
		}

		loadReg(T1, opcode & 15, pcOffset());
		const Shift type = (Shift)((opcode >> 5) & 3);
		if (shiftsByReg(opcode))
		{
			e.loadArmReg(T3, (opcode >> 8) & 15);
			e.shift(type, T1, T3, needCarry ? T2 : NO_REG);
			return { T1, T2 };
		}
		const u32 amount = (opcode >> 7) & 31;
		if (amount != 0)
		{
			if (needCarry)
				e.getBit(T2, T1, type == Shift::LSL ? 32 - amount : amount - 1);
			e.shift(type, T1, amount);
			return { T1, T2 };
		}
		if (type == Shift::LSL)
			return { T1, NO_REG };

		// LSR and ASR by 32, RRX
		if (needCarry)
			e.getBit(T2, T1, type == Shift::ROR ? 0 : 31);
		if (type == Shift::LSR)
			return { 0u, T2 };
		if (type == Shift::ASR)
			e.shift(type, T1, 31);
		else
			e.rrx(T1);
		return { T1, T2 };
	}

	Outcome dataProcessing()
	{
		enum { AND, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN };

		const int op = (opcode >> 21) & 15;
		const bool setFlags = opcode & (1 << 20);
		const bool shiftByReg = shiftsByReg(opcode);
		const int rn = (opcode >> 16) & 15;
		const int rd = (opcode >> 12) & 15;
		const int rs = (opcode >> 8) & 15;
		const bool compare = op >= TST && op <= CMN;
		const bool logical = op <= EOR || op == TST || op == TEQ || op >= ORR;

		if (shiftByReg && ((opcode & 0x80) || rs == RN_PC))		// not a data processing instruction, or unusual
			return Outcome::NotSupported;
		if (compare && !setFlags)	// MRS, MSR
			return Outcome::NotSupported;
		if (rd == RN_PC && setFlags)	// back to the previous mode
			return Outcome::NotSupported;

		spendTime(stepsOf(opcode));

		const bool needCarry = setFlags && logical;
		const auto [op2, carry] = secondOperand(needCarry);
		Reg result = T0;
		if (op == MOV || op == MVN)
		{
			if (op2.isImm())
				e.mov(T0, op == MVN ? ~op2.imm : op2.imm);
			else
			{
				result = op2.reg;
				if (op == MVN)
					e.invert(result);
			}
		}
		else
		{
			loadReg(T0, rn, pcOffset());
			if (op == RSB || op == RSC)
			{
				if (op2.isImm())
					e.mov(T1, op2);
				result = T1;
				e.alu(op == RSB ? Alu::SUB : Alu::SBC, T1, T0, setFlags);
			}
			else
			{
				static const Alu ops[] = { Alu::AND, Alu::EOR, Alu::SUB, Alu::SUB, Alu::ADD, Alu::ADC, Alu::SBC, Alu::SBC,
						Alu::AND, Alu::EOR, Alu::SUB, Alu::ADD, Alu::ORR, Alu::ORR, Alu::BIC, Alu::BIC };
				e.alu(ops[op], T0, op2, setFlags && !logical);
			}
		}
		if (needCarry)
			e.logicFlags(result, carry);
		if (rd == RN_PC)
		{
			if (result != T0)
				e.mov(T0, result);
			e.alu(Alu::AND, T0, ~3u);
			e.dispatch();
			return Outcome::Jumps;
		}
		if (!compare)
			e.storeArmReg(rd, result);
		return Outcome::Continues;
	}

	Outcome loadStore()
	{
		const bool regOffset = opcode & (1 << 25);
		const bool pre = opcode & (1 << 24);
		const bool up = opcode & (1 << 23);
		const bool byte = opcode & (1 << 22);
		const bool w = opcode & (1 << 21);
		const bool load = opcode & (1 << 20);
		const bool writeBack = !pre || w;
		const int rn = (opcode >> 16) & 15;
		const int rd = (opcode >> 12) & 15;
		const int rm = opcode & 15;
		const int offset = up ? (opcode & 0xfff) : -(int)(opcode & 0xfff);

		if (rd == RN_PC && (!load || byte || (w && !pre)))
			return Outcome::NotSupported;
		if (rn == RN_PC && writeBack)
			return Outcome::NotSupported;
		if (regOffset && ((opcode & 0x70) != 0 || rm == RN_PC))		// only LSL
			return Outcome::NotSupported;

		// T3: address
		const auto addOffset = [&]() {
			if (regOffset)
				e.alu(up ? Alu::ADD : Alu::SUB, T3, T4);
			else if (offset != 0)
				e.add(T3, T3, offset);
		};
		if (rn == RN_PC && !regOffset)
			e.mov(T3, pc + 8 + offset);
		else
		{
			loadReg(T3, rn);
			if (regOffset)
			{
				e.loadArmReg(T4, rm);
				const u32 amount = (opcode >> 7) & 31;
				if (amount != 0)
					e.shift(Shift::LSL, T4, amount);
			}
			if (pre)
				addOffset();
		}
		e.jumpIfBitSet(T3, 23, toInterpreter());

		spendTime(stepsOf(opcode));

		e.mov(T1, T3);
		e.alu(Alu::AND, T1, ARAM_MASK & (byte ? ~0u : ~3u));
		if (load)
		{
			e.loadRam(T0, T1, 0, byte);
			if (!byte)
				e.rotateLoaded(T0, T3);
			if (rd != RN_PC)
				e.storeArmReg(rd, T0);
		}
		else
		{
			e.loadArmReg(T0, rd);
			e.storeRam(T1, 0, T0, byte);
		}
		if (!pre && (!load || rd != rn))
		{
			addOffset();
			e.storeArmReg(rn, T3);
		}
		else if (pre && w && (!load || rd != rn))
			e.storeArmReg(rn, T3);
		if (rd == RN_PC)
		{
			e.alu(Alu::AND, T0, ~3u);
			e.dispatch();
			return Outcome::Jumps;
		}
		return Outcome::Continues;
	}

	void branch()
	{
		spendTime(stepsOf(opcode));
		if (opcode & (1 << 24))	// BL
			e.storeArmReg(RN_LR, pc + 4);
		jumpTo(pc + 8 + ((s32)(opcode << 8) >> 6));
	}

	Outcome blockTransfer()
	{
		const bool pre = opcode & (1 << 24);
		const bool up = opcode & (1 << 23);
		const bool user = opcode & (1 << 22);
		const bool writeBack = opcode & (1 << 21);
		const bool load = opcode & (1 << 20);
		const int rn = (opcode >> 16) & 15;
		const u32 list = opcode & 0xffff;
		int count = 0;
		for (int i = 0; i < 16; i++)
			count += (list >> i) & 1;
		if (user || rn == RN_PC || count == 0)
			return Outcome::NotSupported;

		// T3: lowest address, T4: base
		e.loadArmReg(T4, rn);
		e.add(T3, T4, (up ? 0 : -4 * count) + (pre == up ? 4 : 0));
		// Check the whole transfer, including the base used for timing.
		// The base is one word outside the list for pre-indexed transfers.
		// Leave mirrors, registers and wraparound to the interpreter.
		const int span = 4 * (pre ? count : count - 1);
		e.jumpIfAbove(up ? T4 : T3, ARAM_SIZE - 1 - span, toInterpreter());
		e.alu(Alu::AND, T3, ~3u);

		spendTime(stepsOf(opcode));

		if (writeBack)
			e.add(T4, T4, up ? 4 * count : -4 * count);
		int offset = 0;
		for (int i = 0; i < 16; i++)
		{
			if (!(list & (1 << i)))
				continue;
			if (load)
			{
				e.loadRam(T0, T3, offset, false);
				if (i != RN_PC)
					e.storeArmReg(i, T0);
			}
			else
			{
				loadReg(T0, i, 12);
				e.storeRam(T3, offset, T0, false);
				if (offset == 0 && writeBack)
					// the registers that follow are stored after this
					e.storeArmReg(rn, T4);
			}
			offset += 4;
		}
		if (load && writeBack && !(list & (1 << rn)))
			e.storeArmReg(rn, T4);
		if (load && (list & (1 << RN_PC)))
		{
			e.dispatch();
			return Outcome::Jumps;
		}
		return Outcome::Continues;
	}

	Outcome instruction()
	{
		switch (instructionKind(opcode))
		{
		case 0:
			if ((opcode & 0x0fbf0fff) == 0x010f0000)	// MRS
				return readStatus();
			if ((opcode & 0x0fc000f0) == 0x00000090)
				return multiply();
			[[fallthrough]];
		case 1:
			return dataProcessing();
		case 2:
		case 3:
			return loadStore();
		case 4:
			return blockTransfer();
		case 5:	// B, BL
			branch();
			return Outcome::Jumps;
		default:
			return Outcome::NotSupported;
		}
	}

public:
	Compiler(Emitter& e) : e(e) {}

	void compile(u32 start)
	{
		pc = start;
		for (int count = 0; ; count++, pc += 4)
		{
			if (count > 0 && (count == MAX_INSTRUCTIONS || pc >= ARAM_SIZE
					|| (entryPoints[pc / 4] != 0 && opcodes[pc / 4] == readOpcode(pc))))
			{
				jumpTo(pc);
				break;
			}
			// A forward branch to an instruction compiled in this block
			// can go straight to its opcode check.
			auto target = targets.find(pc);
			if (target != targets.end())
			{
				e.bind(target->second);
				targets.erase(target);
			}
			opcode = readOpcode(pc);
			interpretLabel = changedLabel = sampleEndLabel = -1;
			if (entryPoints[pc / 4] == 0)
				compiled.push_back(pc);
			entryPoints[pc / 4] = e.offset();
			opcodes[pc / 4] = opcode;

			e.jumpIfChanged(pc, opcode, changed());
			const u32 condition = opcode >> 28;
			const bool conditional = condition != 14;
			const Emitter::Label failed = conditional ? e.newLabel() : -1;
			if (conditional)
				e.jumpIfConditionFails(condition, failed);
			const Outcome outcome = instruction();
			const bool continues = outcome == Outcome::Continues;
			if (outcome == Outcome::NotSupported)
				e.jump(toInterpreter());
			if (conditional)
			{
				const Emitter::Label done = continues ? e.newLabel() : -1;
				if (continues)
					e.jump(done);
				e.bind(failed);
				spendTime(Steps());	// only the fetch
				if (continues)
					e.bind(done);
			}
			else if (outcome == Outcome::Jumps || isSoftwareInterrupt(opcode))
				break;		// nothing after it can be reached from here
		}
		for (const Exit& exit : exits)
		{
			e.bind(exit.label);
			e.exit(exit.pc, exit.result);
		}
		// The targets that are left were not compiled here. The dispatcher finds them.
		for (const auto& [target, label] : targets)
		{
			verify(entryPoints[target / 4] == 0);
			e.bind(label);
			e.mov(T0, target);
			e.dispatch();
		}
		e.finish();
	}
};

static void setExecutable(bool executable)
{
#ifdef TARGET_IPHONE
	if (executable)
		virtmem::region_set_exec(codeCache, CACHE_SIZE);
	else
		virtmem::region_unlock(codeCache, CACHE_SIZE);
#elif HOST_CPU == CPU_ARM64
	JITWriteProtect(executable);
#else
	virtmem::jit_set_exec(codeCache, CACHE_SIZE, executable);
#endif
}

template<typename Func>
static void emit(Func func)
{
	setExecutable(false);
	std::unique_ptr<Emitter> emitter = newEmitter(codeCache + codeSize, CACHE_SIZE - codeSize);
	func(*emitter);
	codeSize = (emitter->offset() + 15) & ~15;
	emitter.reset();
	setExecutable(true);
}

static void compile(u32 pc)
{
	if (codeSize + MAX_CODE_SIZE > CACHE_SIZE)
		flush();
	emit([pc](Emitter& e) { Compiler(e).compile(pc); });
}

void flush()
{
	for (u32 pc : compiled)
		entryPoints[pc / 4] = 0;
	compiled.clear();
	clearUnwindInfo();
	codeSize = 0;
	emit([](Emitter& e) {
		e.runtime();
		e.finish();
	});
}

void init()
{
#ifdef FEAT_NO_RWX_PAGES
	bool rc = virtmem::prepare_jit_block(ARM7_TCB, CACHE_SIZE, (void **)&codeCache, &rx_offset);
#else
	bool rc = virtmem::prepare_jit_block(ARM7_TCB, CACHE_SIZE, (void **)&codeCache);
#endif
	verify(rc);

	flush();
}

void term()
{
	clearUnwindInfo();
#ifdef FEAT_NO_RWX_PAGES
	if (codeCache != nullptr)
		virtmem::release_jit_block(ARM7_TCB, codeCache, CACHE_SIZE);
#else
	if (codeCache != nullptr && codeCache != ARM7_TCB)
		virtmem::release_jit_block(codeCache, CACHE_SIZE);
#endif
	codeCache = nullptr;
}

Result run(State& state)
{
	for (;;)
	{
		// The dispatcher and each compiled instruction already check for missing or changed code.
		const Result result = (Result)runCode(&state);
		if (result != Compile)
			return result;
		const u32 pc = arm_Reg[R15_ARM_NEXT].I;
		if (entryPoints[pc / 4] == 0 || opcodes[pc / 4] != readOpcode(pc))
			compile(pc);
	}
}

} // namespace aica::arm::recompiler
#endif // FEAT_AREC != DYNAREC_NONE
