#include "arm7.h"
#include "log/BitSet.h"
#include "arm_mem.h"
#include "arm7_clock.h"
#include "arm7_steps.h"
#if FEAT_AREC != DYNAREC_NONE
#include "arm7_rec.h"
#endif
#include "oslib/oslib.h"

#include <array>

namespace aica::arm
{

#define CPUReadMemoryQuick(addr) (*(u32*)&aica_ram[(addr) & ARAM_MASK])
#define CPUReadByte readMem<u8>
#define CPUReadMemory readMem<u32>

#define CPUWriteMemory writeMem<u32>
#define CPUWriteByte writeMem<u8>

#define reg arm_Reg
#define armNextPC reg[R15_ARM_NEXT].I

alignas(8) reg_pair arm_Reg[RN_ARM_REG_COUNT];

static void CPUSwap(u32 *a, u32 *b)
{
	u32 c = *b;
	*b = *a;
	*a = c;
}

#define N_FLAG (reg[RN_PSR_FLAGS].FLG.N)
#define Z_FLAG (reg[RN_PSR_FLAGS].FLG.Z)
#define C_FLAG (reg[RN_PSR_FLAGS].FLG.C)
#define V_FLAG (reg[RN_PSR_FLAGS].FLG.V)

bool armIrqEnable;
bool armFiqEnable;
int armMode;

bool Arm7Enabled = false;

u8 cpuBitsSet[256];

static void CPUSwitchMode(int mode, bool saveState);
static void CPUUpdateFlags();
static void CPUSoftwareInterrupt(int comment);
static void CPUUndefinedException();

//
// ARM7 interpreter
//
Timing timing;

// The PC is stored as the address of the instruction + 12
static u32 storedValue(int r) {
	return reg[r].I + (r == 15 ? 4 : 0);
}

// This ARM7 has no halfword or signed loads and stores: they are SWP or MUL to it
static u32 withoutHalfwords(u32 opcode)
{
	if ((opcode & 0x0e000090) != 0x00000090)
		return opcode;
	return opcode & ((opcode & (1 << 24)) ? ~0x00b00f60 : ~0x60);
}

// Subtraction adds the complement of the second operand. At the top
// bit, two ones generate a carry. A single one propagates a carry
// when the result bit is zero. This includes ADC and SBC.
static inline void arithmeticFlags(u32 a, u32 b, u32 result)
{
	const bool carry = ((a & b) | ((a | b) & ~result)) >> 31;
	const u32 overflow = ((a ^ result) & (b ^ result)) >> 31;
	reg[RN_PSR_FLAGS].FLG.NZCV = ((result >> 28) & 8) | ((result == 0) << 2) | (carry << 1) | overflow;
}

// Executes one instruction. reg[15] must be its address + 8, armNextPC its address + 4.
static inline void execute(u32 opcode)
{
#ifndef _MSC_VER
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif
#include "arm-new.h"
#ifndef _MSC_VER
#pragma GCC diagnostic pop
#endif
}

static bool conditionPassed(u32 opcode) {
	return (conditions[opcode >> 28] >> reg[RN_PSR_FLAGS].FLG.NZCV) & 1;
}

// Register offsets on single transfers have an immediate shift. An
// encoded shift of zero denotes LSR #32, ASR #32 or RRX.
static u32 shiftedOffset(u32 opcode)
{
	const u32 value = reg[opcode & 15].I;
	const u32 amount = (opcode >> 7) & 31;
	if (likely((opcode & 0x60) == 0)) // LSL, including an unshifted register
		return value << amount;
	switch ((opcode >> 5) & 3)
	{
	case 1: // LSR
		return amount ? value >> amount : 0;
	case 2: // ASR
		return (s32)value >> (amount ? amount : 31);
	default: // ROR or RRX
		if (amount == 0)
			return ((u32)C_FLAG << 31) | (value >> 1);
		return (value >> amount) | (value << (32 - amount));
	}
}

static u32 transferBase(u32 opcode) {
	return reg[(opcode >> 16) & 15].I;
}

static u32 singleTransferAddress(u32 opcode)
{
	const bool regOffset = opcode & (1 << 25);
	const bool pre = opcode & (1 << 24);
	const bool up = opcode & (1 << 23);

	const u32 addr = transferBase(opcode);
	if (!pre)	// the offset is added after the access
		return addr;
	const u32 offset = regOffset ? shiftedOffset(opcode) : opcode & 0xfff;
	return up ? addr + offset : addr - offset;
}

// The ARM7 uses a 24-bit bus. AICA registers repeat every 32 KiB.
static bool isRegister(u32 address) {
	return (address & 0x00800000) != 0;
}

// Within the register window, 0x2c00 through 0x2fff take one internal step.
static bool isFastRegister(u32 address) {
	return (address & 0x7c00) == 0x2c00;
}

// The steps of the next instruction. The operands decide the length of a
// multiply, and whether a load or store uses sound RAM or a register.
ALWAYS_INLINE static Steps currentSteps(u32 opcode, int kind)
{
	Steps steps = stepsOf(opcode, kind);
	switch (kind)
	{
	case 0:	// calculations with registers, MUL, SWP
		if (isMultiply(opcode))
			steps.internal = multiplySteps(reg[(opcode >> 8) & 15].I);
		break;
	case 2:	// LDR, STR
	case 3:
		{
			const u32 address = singleTransferAddress(opcode);
			if (isRegister(address))
			{
				if (isFastRegister(address))
				{
					steps = Steps();
					steps.internal = 1;		// replaces the access and all that follows
				}
				else
					steps.useRegisters();
			}
		}
		break;
	case 4:	// LDM, STM
		if (isRegister(transferBase(opcode)))
			steps.useRegisters();
		break;
	}
	return steps;
}

template<class Clock>
ALWAYS_INLINE static bool spendTime(Clock clock, const Steps& steps)
{
	takeSteps(clock, steps);
	if (!clock.fits())
		return false;
	clock.commit();
	return true;
}

// Around cycle zero the time also depends on the step before, which the cache doesn't know.
// Also used after an interrupt that ends too late for this sample. Kept out of the main
// loop, because it is rare.
NOINLINE static bool spendTimeAtStart(Timing& t, u32 opcode, bool passed, const u32 *cachedEnds)
{
	const Steps steps = passed ? currentSteps(opcode, instructionKind(opcode)) : Steps();
	// A shortcut: here the cache is still right
	if (cacheIsRightAtStart(t, steps))
		return spendTime(SlotClock<true>(t, cachedEnds), steps);
	return spendTime(SlotClock<false>(t, cachedEnds), steps);
}

// Returns false, and changes nothing, if the instruction ends too late for this sample
static inline bool spendTime(Timing& t, u32 opcode, bool passed, const u32 *cachedEnds)
{
	if (!canUseCache(t))
		return spendTimeAtStart(t, opcode, passed, cachedEnds);
	const SlotClock<true> clock(t, cachedEnds);
	if (!passed)
		return spendTime(clock, Steps());	// only the fetch
	// This looks like a copy-paste mistake, but one call for all kinds made the
	// interpreter 8% slower on a Mac (M2). Written out, the compiler can build a
	// short version for each kind.
	switch (instructionKind(opcode))
	{
	case 0: return spendTime(clock, currentSteps(opcode, 0));	// calculations with registers, MUL, SWP
	case 1: return spendTime(clock, currentSteps(opcode, 1));	// calculations with a constant
	case 2:
	case 3: return spendTime(clock, currentSteps(opcode, 2));	// LDR, STR
	case 4: return spendTime(clock, currentSteps(opcode, 4));	// LDM, STM
	default: return spendTime(clock, currentSteps(opcode, 5));	// B, BL, SWI
	}
}

enum class InterpretMode { OneInstructionOrInterrupt, UntilSampleEnd };

// Returns false when the next instruction belongs to the next sample
template<InterpretMode mode>
static bool interpret(Timing& t, const u32 *cachedEnds)
{
	const u8 *ram = &aica_ram[0];
	const u32 pcMask = ARAM_MASK & ~3;
	do
	{
		if (t.fiqLine && t.sampledFiqEnabled && t.previousStep >= t.fiqLineChangedAt + FIQ_LINE_DELAY)
		{
			CPUFiq();
			SlotClock<false> clock(t, cachedEnds);
			clock.access(3);
			clock.commit();
			t.sampledFiqEnabled = false;
			continue;
		}
		const u32 pc = armNextPC;
		const u32 opcode = withoutHalfwords(*(const u32 *)&ram[pc & pcMask]);
		const bool passed = (opcode >> 28) == 14 || conditionPassed(opcode);
		reg[15].I = pc + 8;
		if (!spendTime(t, opcode, passed, cachedEnds))
			return false;
		t.sampledFiqEnabled = armFiqEnable;	// a change takes effect one instruction later
		armNextPC = pc + 4;
		if (passed)
		{
			execute(opcode);
			if (e68k_out != t.fiqLine)
			{
				t.fiqLine = e68k_out;
				t.fiqLineChangedAt = t.now;
			}
		}
	} while (mode == InterpretMode::UntilSampleEnd);
	return true;
}

#if FEAT_AREC != DYNAREC_NONE

bool useRecompiler = true;	// the unit tests also run without it

// A late interrupt can end past the table. At cycle zero, the next access may
// wait four more cycles after an internal step, which the table doesn't know.
static bool canRunCompiled(const Timing& t) {
	return t.now >= slotToCycle(0) && t.now <= LAST_INSTRUCTION_CYCLE && (t.now & 3) == 0 && !(t.now == 0 && t.internal);
}

// Return Interpret for a single instruction or interrupt that needs the interpreter.
static recompiler::Result runCompiled(Timing& t, recompiler::State& state)
{
	if (!canRunCompiled(t) || (armNextPC & 3) != 0 || armNextPC >= ARAM_SIZE
			|| (t.fiqLine && (t.sampledFiqEnabled || armFiqEnable)))
		return recompiler::Interpret;
	// state.previousStep needs no value: every instruction sets it, even a
	// skipped one. If none runs, t stays as it is.
	const int start = cycleToSlot(t.now);
	state.now = start;
	// The last step can start before the table: its slot is then negative
	state.lastStep = SAMPLE_START_SLOT + t.lastStep / CYCLES_PER_SLOT;
	const recompiler::Result result = recompiler::run(state);
	if (state.now != start)
	{
		t.now = slotToCycle(state.now);
		t.lastStep = slotToCycle(state.lastStep);
		t.previousStep = slotToCycle(state.previousStep);
		t.internal = false;		// compiled code never ends an internal step at cycle zero
		t.sampledFiqEnabled = armFiqEnable;
	}
	return result;
}

#endif

// Account for sound RAM contention and sample the interrupt line before
// running the ARM7. Keep the last two step times relative to the next sample.
static void runSample()
{
	updateBusySlots();
	Timing t = timing;
	if (e68k_out != t.fiqLine)
	{
		t.fiqLine = e68k_out;
		t.fiqLineChangedAt = 0;
	}
	const u32 *cachedEnds = cachedAccessEnds();
#if FEAT_AREC != DYNAREC_NONE
	if (useRecompiler)
	{
		recompiler::State state { 0, 0, 0, &aica_ram[0], cachedEnds };
		while (runCompiled(t, state) == recompiler::Interpret)
		{
			if (!interpret<InterpretMode::OneInstructionOrInterrupt>(t, cachedEnds))
				break;
		}
	}
	else
#endif
	{
		interpret<InterpretMode::UntilSampleEnd>(t, cachedEnds);
	}
	timing = t;
	timing.now -= CYCLES_PER_SAMPLE;
	timing.lastStep -= CYCLES_PER_SAMPLE;
	timing.previousStep -= CYCLES_PER_SAMPLE;
	timing.internal = timing.offGrid = false;	// not used again before the next access
	timing.fiqLineChangedAt = std::max(timing.fiqLineChangedAt - CYCLES_PER_SAMPLE, -CYCLES_PER_SAMPLE);
}

void run(u32 samples)
{
	for (u32 i = 0; i < samples; i++)
	{
		if (Arm7Enabled)
			runSample();
		timeStep(); // Advance timers and MIDI, mix voices and update the interrupt lines.
	}
}

void staticInit()
{
	for (std::size_t i = 0; i < std::size(cpuBitsSet); i++)
	{
		int count = 0;
		for (int j = 0; j < 8; j++)
			if (i & (1 << j))
				count++;

		cpuBitsSet[i] = count;
	}
}
OnLoad _staticInit(staticInit);

void init()
{
#if FEAT_AREC != DYNAREC_NONE
	recompiler::init();
#endif
	reset();
}

void term()
{
#if FEAT_AREC != DYNAREC_NONE
	recompiler::term();
#endif
}

static void CPUSwitchMode(int mode, bool saveState)
{
	CPUUpdateCPSR();

	switch(armMode)
	{
	case 0x10:
	case 0x1F:
		reg[R13_USR].I = reg[13].I;
		reg[R14_USR].I = reg[14].I;
		reg[RN_SPSR].I = reg[RN_CPSR].I;
		break;
	case 0x11:
		CPUSwap(&reg[R8_FIQ].I, &reg[8].I);
		CPUSwap(&reg[R9_FIQ].I, &reg[9].I);
		CPUSwap(&reg[R10_FIQ].I, &reg[10].I);
		CPUSwap(&reg[R11_FIQ].I, &reg[11].I);
		CPUSwap(&reg[R12_FIQ].I, &reg[12].I);
		reg[R13_FIQ].I = reg[13].I;
		reg[R14_FIQ].I = reg[14].I;
		reg[SPSR_FIQ].I = reg[RN_SPSR].I;
		break;
	case 0x12:
		reg[R13_IRQ].I  = reg[13].I;
		reg[R14_IRQ].I  = reg[14].I;
		reg[SPSR_IRQ].I =  reg[RN_SPSR].I;
		break;
	case 0x13:
		reg[R13_SVC].I  = reg[13].I;
		reg[R14_SVC].I  = reg[14].I;
		reg[SPSR_SVC].I =  reg[RN_SPSR].I;
		break;
	case 0x17:
		reg[R13_ABT].I  = reg[13].I;
		reg[R14_ABT].I  = reg[14].I;
		reg[SPSR_ABT].I =  reg[RN_SPSR].I;
		break;
	case 0x1b:
		reg[R13_UND].I  = reg[13].I;
		reg[R14_UND].I  = reg[14].I;
		reg[SPSR_UND].I =  reg[RN_SPSR].I;
		break;
	}

	u32 CPSR = reg[RN_CPSR].I;
	u32 SPSR = reg[RN_SPSR].I;

	switch(mode)
	{
	case 0x10:
	case 0x1F:
		reg[13].I = reg[R13_USR].I;
		reg[14].I = reg[R14_USR].I;
		reg[RN_CPSR].I = SPSR;
		break;
	case 0x11:
		CPUSwap(&reg[8].I, &reg[R8_FIQ].I);
		CPUSwap(&reg[9].I, &reg[R9_FIQ].I);
		CPUSwap(&reg[10].I, &reg[R10_FIQ].I);
		CPUSwap(&reg[11].I, &reg[R11_FIQ].I);
		CPUSwap(&reg[12].I, &reg[R12_FIQ].I);
		reg[13].I = reg[R13_FIQ].I;
		reg[14].I = reg[R14_FIQ].I;
		if(saveState)
			reg[RN_SPSR].I = CPSR;
		else
			reg[RN_SPSR].I = reg[SPSR_FIQ].I;
		break;
	case 0x12:
		reg[13].I = reg[R13_IRQ].I;
		reg[14].I = reg[R14_IRQ].I;
		reg[RN_CPSR].I = SPSR;
		if(saveState)
			reg[RN_SPSR].I = CPSR;
		else
			reg[RN_SPSR].I = reg[SPSR_IRQ].I;
		break;
	case 0x13:
		reg[13].I = reg[R13_SVC].I;
		reg[14].I = reg[R14_SVC].I;
		reg[RN_CPSR].I = SPSR;
		if(saveState)
			reg[RN_SPSR].I = CPSR;
		else
			reg[RN_SPSR].I = reg[SPSR_SVC].I;
		break;
	case 0x17:
		reg[13].I = reg[R13_ABT].I;
		reg[14].I = reg[R14_ABT].I;
		reg[RN_CPSR].I = SPSR;
		if(saveState)
			reg[RN_SPSR].I = CPSR;
		else
			reg[RN_SPSR].I = reg[SPSR_ABT].I;
		break;
	case 0x1b:
		reg[13].I = reg[R13_UND].I;
		reg[14].I = reg[R14_UND].I;
		reg[RN_CPSR].I = SPSR;
		if(saveState)
			reg[RN_SPSR].I = CPSR;
		else
			reg[RN_SPSR].I = reg[SPSR_UND].I;
		break;
	default:
		// An illegal mode causes the processor to enter an unrecoverable state
		ERROR_LOG(AICA_ARM, "Unsupported ARM mode %02x", mode);
		Arm7Enabled = false;
		break;
	}
	armMode = mode;
	CPUUpdateFlags();
	CPUUpdateCPSR();
}

void CPUUpdateCPSR()
{
	reg_pair CPSR;

	CPSR.I = reg[RN_CPSR].I & 0x40;

	CPSR.PSR.NZCV = reg[RN_PSR_FLAGS].FLG.NZCV;

	if (!armFiqEnable)
		CPSR.I |= 0x40;
	if(!armIrqEnable)
		CPSR.I |= 0x80;

	CPSR.PSR.M = armMode;
	
	reg[RN_CPSR].I = CPSR.I;
}

static void CPUUpdateFlags()
{
	u32 CPSR = reg[RN_CPSR].I;

	reg[RN_PSR_FLAGS].FLG.NZCV = reg[RN_CPSR].PSR.NZCV;

	armIrqEnable = (CPSR & 0x80) ? false : true;
	armFiqEnable = (CPSR & 0x40) ? false : true;
}

static void CPUSoftwareInterrupt(int comment)
{
	u32 PC = reg[R15_ARM_NEXT].I+4;
	CPUSwitchMode(0x13, true);
	reg[14].I = PC;
	
	armIrqEnable = false;
	armNextPC = 0x08;
}

static void CPUUndefinedException()
{
	WARN_LOG(AICA_ARM, "arm7: CPUUndefinedException(). SOMETHING WENT WRONG");
	u32 PC = reg[R15_ARM_NEXT].I+4;
	CPUSwitchMode(0x1b, true);
	reg[14].I = PC;
	armIrqEnable = false;
	armNextPC = 0x04;
}

void reset()
{
	INFO_LOG(AICA_ARM, "AICA ARM Reset");
#if FEAT_AREC != DYNAREC_NONE
	recompiler::flush();
#endif
	aica_interr = false;
	aica_reg_L = 0;
	e68k_out = false;
	e68k_reg_L = 0;
	e68k_reg_M = 0;
	e68k_inService = 0;

	Arm7Enabled = false;
	timing = {};
	// clean registers
	memset(&arm_Reg[0], 0, sizeof(arm_Reg));

	armMode = 0x13;

	reg[13].I = 0x03007F00;
	reg[15].I = 0x0000000;
	reg[RN_CPSR].I = 0x00000000;
	reg[R13_IRQ].I = 0x03007FA0;
	reg[R13_SVC].I = 0x03007FE0;
	armIrqEnable = false;
	armFiqEnable = false;

	C_FLAG = V_FLAG = N_FLAG = Z_FLAG = false;

	// disable IRQ and FIQ
	reg[RN_CPSR].I |= 0xc0;

	CPUUpdateCPSR();

	armNextPC = reg[15].I;
	reg[15].I += 4;
}

void CPUFiq()
{
	u32 PC = reg[R15_ARM_NEXT].I+4;
	CPUSwitchMode(0x11, true);
	reg[14].I = PC;
	armIrqEnable = false;
	armFiqEnable = false;

	armNextPC = 0x1c;
}

void enable(bool enabled)
{
	if(!Arm7Enabled && enabled)
		reset();
	
	Arm7Enabled=enabled;
}

} // namespace aica::arm
