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
#pragma once
#include "types.h"
#include "arm7.h"

#include <memory>

//
// The recompiler runs whole instructions whose time it knows. For all others it returns to the interpreter:
// accesses to AICA registers, changes of mode, interrupts, rare forms and some steps at the start of a sample.
//
namespace aica::arm::recompiler
{

// Times here are table slots
struct State
{
	int now;
	int lastStep;
	int previousStep;
	u8 *ram;
	const u32 *times;		// [t]: when up to four accesses starting at t will finish
};

enum Result : u32
{
	Interpret,		// the interpreter must run the next instruction
	Compile,		// the next instruction isn't compiled, or it has changed
	SampleEnd,		// the next instruction doesn't fit in this sample
};

void init();
void term();
void flush();
// Runs from R15_ARM_NEXT on, which must be a multiple of 4 inside the sound memory. state.now is a table index.
Result run(State& state);

enum Reg { T0, T1, T2, T3, T4, NOW, LAST, PREVIOUS, NO_REG };
enum class Alu { AND, EOR, SUB, ADD, ADC, SBC, ORR, BIC };
enum class Shift { LSL, LSR, ASR, ROR };

struct Operand
{
	Operand(Reg reg) : reg(reg) {}
	Operand(u32 imm) : imm(imm), immediate(true) {}
	bool isImm() const { return immediate; }
	bool isReg() const { return reg != NO_REG; }

	Reg reg = NO_REG;
	u32 imm = 0;
	bool immediate = false;
};

// Writes the host's instructions
class Emitter
{
public:
	virtual ~Emitter() = default;

	using Label = int;
	virtual Label newLabel() = 0;
	virtual void bind(Label label) = 0;

	virtual void jumpIfConditionFails(u32 condition, Label label) = 0;
	virtual void jumpIfChanged(u32 pc, u32 opcode, Label label) = 0;
	virtual void jumpIfAbove(Reg reg, u32 imm, Label label) = 0;
	virtual void jumpIfBelow(Reg reg, u32 imm, Label label) = 0;
	virtual void jumpIfBitSet(Reg reg, int bit, Label label) = 0;

	virtual void jump(Label label) = 0;
	// jumps to code that was compiled earlier
	virtual void jumpToCode(u32 offset) = 0;

	// by 1 to 31
	virtual void shift(Shift type, Reg reg, u32 amount) = 0;
	// by the low byte of amount. carry: receives the new carry flag.
	virtual void shift(Shift type, Reg reg, Reg amount, Reg carry) = 0;
	// reg = (C << 31) | (reg >> 1)
	virtual void rrx(Reg reg) = 0;
	// rd = bit of rs
	virtual void getBit(Reg rd, Reg rs, int bit) = 0;

	virtual void mov(Reg rd, Operand op) = 0;
	// rd = rs + imm
	virtual void add(Reg rd, Reg rs, int imm) = 0;
	virtual void invert(Reg reg) = 0;
	virtual void mul(Reg rd, Reg rs) = 0;
	// Write the multiply step count to rd. Preserve rs for the multiply itself.
	virtual void multiplySteps(Reg rd, Reg rs) = 0;
	// rd = rd op operand. Changes the ARM's flags for arithmetic operations if setFlags is true.
	virtual void alu(Alu op, Reg rd, Operand operand, bool setFlags = false) = 0;
	// N and Z from the result, C from carry unless it is NO_REG
	virtual void logicFlags(Reg result, Operand carry) = 0;

	virtual void loadRam(Reg rd, Reg address, int offset, bool byte) = 0;
	virtual void storeRam(Reg address, int offset, Reg value, bool byte) = 0;
	// Rotates a word that was loaded from an address that isn't a multiple of 4
	virtual void rotateLoaded(Reg reg, Reg address) = 0;
	// Load byte offset from times[time], and the preceding byte if needed.
	// Byte n in a word holds the end of n + 1 consecutive accesses.
	virtual void cachedAccessEnd(Reg rd, Reg time, int offset, Reg previous = NO_REG) = 0;
	virtual void loadValue(Reg rd, const void *address, bool byte) = 0;

	// Continues at the address in T0
	virtual void dispatch() = 0;
	// Returns to the caller, pc being the next instruction
	virtual void exit(u32 pc, Result result) = 0;

	// from the start of the code cache
	virtual u32 offset() = 0;
	// Makes the code ready to run
	virtual void finish() = 0;
	// The entry point, and what the code of the instructions jumps to
	virtual void runtime() = 0;

	virtual void loadArmReg(Reg rd, int armReg) = 0;
	virtual void storeArmReg(int armReg, Operand value) = 0;
};

// These depend on the host's processor. code is where to write, size how much space there is.
std::unique_ptr<Emitter> newEmitter(void *code, size_t size);
void clearUnwindInfo();

// The start of the code cache, where the code is written
extern u8 *codeCache;
// from there to where it is executed
extern ptrdiff_t rx_offset;
constexpr u32 CACHE_SIZE = 4_MB;
// Where the code of each instruction is, from the start of the cache.
// 0 if it isn't compiled, so runtime() must start with code that returns Result::Compile.
extern u32 entryPoints[ARAM_SIZE_MAX / 4];
using RunFunction = u32 (*)(State *state);
extern RunFunction runCode;

} // namespace aica::arm::recompiler
