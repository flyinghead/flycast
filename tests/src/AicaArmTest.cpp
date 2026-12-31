#include "types.h"

#include "hw/arm7/arm7.h"
#include "hw/arm7/arm7_clock.h"
#include "hw/arm7/arm_mem.h"
#include "hw/aica/aica.h"
#include "hw/aica/aica_if.h"
#include "hw/aica/dsp.h"
#include "hw/aica/sgc_if.h"
#include "emulator.h"
#include "serialize.h"

#include "gtest/gtest.h"

#include <array>
#include <random>
#include <set>
#include <vector>

static const u32 N_FLAG = 1 << 31;
static const u32 Z_FLAG = 1 << 30;
static const u32 C_FLAG = 1 << 29;
static const u32 V_FLAG = 1 << 28;
static const u32 NZCV_MASK = N_FLAG | Z_FLAG | C_FLAG | V_FLAG;


namespace aica::arm {

#if FEAT_AREC != DYNAREC_NONE
extern bool useRecompiler;
#endif

class AicaArmTest : public ::testing::Test {
protected:
	void SetUp() override
	{
		emu.init(DC_PLATFORM_DREAMCAST);
		Arm7Enabled = true;
	}

	void TearDown() override {
#if FEAT_AREC != DYNAREC_NONE
		useRecompiler = true;
#endif
		emu.term();
	}

	void PrepareOp(u32 op)
	{
		PrepareOps(1, &op);
	}

	void PrepareOps(int count, u32 *ops)
	{
		for (u32 i = 0; i < 0x1400; i += 4)
			*(u32*)&aica_ram[i] = 0xeafffffe;	// b .
		memcpy(&aica_ram[0x1000], ops, count * 4);
	}

	// The state of the processor, its memory, the voices and the DSP
	static void save(std::vector<u8>& state)
	{
		if (state.empty())
		{
			Serializer size;
			aica::serialize(size);
			state.resize(size.size());
		}
		Serializer ser(state.data(), state.size());
		aica::serialize(ser);
	}

	static void restore(const std::vector<u8>& state)
	{
		Deserializer deser(state.data(), state.size());
		aica::deserialize(deser);
	}

	static void runSamples(int count)
	{
		while (count-- > 0)
			timeStep();
	}

	// A new LFO speed waits for the end of the old period, up to 1020 samples.
	// Leaves the voice silent, with a change in every sample from now on.
	static void fastLfo(u32 voice)
	{
		writeAicaReg<u32>(voice + 0x1c, 31 << 10);
		writeAicaReg<u32>(voice + 0xc, 0xffff);
		writeAicaReg<u32>(voice + 0x10, 31);
		writeAicaReg<u32>(voice + 0x14, 31);
		writeAicaReg<u32>(voice, 0xc200);
		runSamples(1030);
		writeAicaReg<u32>(voice, 0x8000);
		runSamples(600);
	}

	// A looping voice at full volume that only the effects processor hears
	static void startVoice(int voice, u32 control, u32 pitch, u32 lfo, u32 input)
	{
		const u32 v = voice * 0x80;
		writeAicaReg<u32>(v + 4, 0);
		writeAicaReg<u32>(v + 8, 0);
		writeAicaReg<u32>(v + 0xc, 0x1000);
		writeAicaReg<u32>(v + 0x10, 31);
		writeAicaReg<u32>(v + 0x14, 31);
		writeAicaReg<u32>(v + 0x18, pitch);
		writeAicaReg<u32>(v + 0x1c, lfo);
		writeAicaReg<u32>(v + 0x20, 0xf0 | input);
		writeAicaReg<u32>(v + 0x24, 0);
		writeAicaReg<u32>(v + 0x28, 0x24);
		writeAicaReg<u32>(v, 0xc200 | control);
	}

	static u8 noiseByte(int input) {
		return dsp::state.MIXS[input] >> 12;
	}

#if FEAT_AREC != DYNAREC_NONE
	std::vector<u8> before, interpreter, recompiler;

	// Compare both engines from the same starting state.
	void RunSample()
	{
		save(before);
		restore(before);
		useRecompiler = false;
		run(1);
		arm_Reg[RN_PC].I = 0;	// set by each instruction
		save(interpreter);
		std::array<u32, RN_ARM_REG_COUNT> regs;
		memcpy(regs.data(), arm_Reg, sizeof(regs));
		const Timing time = timing;

		restore(before);
		useRecompiler = true;
		run(1);
		arm_Reg[RN_PC].I = 0;
		save(recompiler);
		for (size_t i = 0; i < regs.size(); i++)
			ASSERT_EQ(regs[i], arm_Reg[i].I) << "r" << i;
		ASSERT_EQ(time.now, timing.now);
		ASSERT_EQ(time.lastStep, timing.lastStep);
		ASSERT_EQ(time.previousStep, timing.previousStep);
		ASSERT_EQ(time.sampledFiqEnabled, timing.sampledFiqEnabled);
		ASSERT_TRUE(interpreter == recompiler);
	}

#else
	void RunSample() {
		run(1);
	}
#endif

	void RunOp()
	{
		arm_Reg[R15_ARM_NEXT].I = 0x1000;
		timing = {};
		timing.now = 8;		// the recompiler can run the first instruction
		RunSample();
	}
	void ResetNZCV()
	{
		arm_Reg[RN_PSR_FLAGS].I &= ~NZCV_MASK;
	}
};
#define ASSERT_NZCV_EQ(expected) ASSERT_EQ(arm_Reg[RN_PSR_FLAGS].I & NZCV_MASK, (expected));

TEST_F(AicaArmTest, ArithmeticOpsTest)
{
	PrepareOp(0xe0810002);	// add r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xbaad0000;
	arm_Reg[2].I = 0x0000cafe;
	arm_Reg[RN_PSR_FLAGS].I |= NZCV_MASK;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaadcafe);
	ASSERT_NZCV_EQ(NZCV_MASK);

	PrepareOp(0xe0810000);	// add r0, r1, r0
	arm_Reg[0].I = 11;
	arm_Reg[1].I = 22;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 33);

	PrepareOp(0xe0410002);	// sub r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xbaadcafe;
	arm_Reg[2].I = 0x0000cafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaad0000);
	ASSERT_NZCV_EQ(NZCV_MASK);

	PrepareOp(0xe0410000);	// sub r0, r1, r0
	arm_Reg[0].I = 11;
	arm_Reg[1].I = 22;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 11);

	PrepareOp(0xe0910002);	// adds r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x80000000;
	arm_Reg[2].I = 0x80000000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG | V_FLAG);	// Z,C,V

	PrepareOp(0xe0510002);	// subs r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xbaadcafe;
	arm_Reg[2].I = 0x0000cafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaad0000);
	ASSERT_NZCV_EQ(N_FLAG | C_FLAG);	// N,C
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xbaadcafe;
	arm_Reg[2].I = 0xbaadcafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG);	// Z,C
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x80000000;
	arm_Reg[2].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x7fffffff);
	ASSERT_NZCV_EQ(C_FLAG | V_FLAG);	// C,V
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xffffffff;
	arm_Reg[2].I = 0xffffffff;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG);	// Z,C

	PrepareOp(0xe0b10002);	// adcs r0, r1, r2
	arm_Reg[RN_PSR_FLAGS].I &= ~NZCV_MASK;
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 3);
	ASSERT_NZCV_EQ(0);	//
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG; // set C
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 4);
	ASSERT_NZCV_EQ(0);	//

	// from armwrestler
	PrepareOp(0xe0d22002);	// sbcs r2,r2,r2
	ResetNZCV();
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;	// set C
	arm_Reg[2].I = 0xFFFFFFFF;
	RunOp();
	ASSERT_EQ(arm_Reg[2].I, 0);
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG);

	// from armwrestler
	PrepareOp(0xe2d22000);	// sbcs r2,r2,#0
	ResetNZCV();
	arm_Reg[2].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[2].I, -1);
	ASSERT_NZCV_EQ(N_FLAG);

	PrepareOp(0xe0d10002);	// sbcs r0, r1, r2
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, -2);
	ASSERT_NZCV_EQ(N_FLAG);	// N

	PrepareOp(0xe0710002);	// rsbs r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	ASSERT_NZCV_EQ(C_FLAG);	// C, confirmed by interpreter and online arm sim

	PrepareOp(0xe0f10002);	// rscs r0, r1, r2
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG);	// Z,C
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG; // C set
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	ASSERT_NZCV_EQ(C_FLAG);	// C

	PrepareOp(0xe1500001);	// cmp r0, r1
	ResetNZCV();
	arm_Reg[0].I = 2;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_NZCV_EQ(C_FLAG);	// C

	PrepareOp(0xe1700001);	// cmn r0, r1
	ResetNZCV();
	arm_Reg[0].I = 2;
	arm_Reg[1].I = -1;
	RunOp();
	ASSERT_NZCV_EQ(C_FLAG);	// C
}

TEST_F(AicaArmTest, LogicOpsTest)
{
	PrepareOp(0xe1a00001);	// mov r0, r1
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xbaadcafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaadcafe);

	PrepareOp(0xe3c100ff);	// bic r0, r1, 0xff
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xffff;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xff00);

	PrepareOp(0xe0010002);	// and r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xff0f;
	arm_Reg[2].I = 0xf0f0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xf000);

	PrepareOp(0xe0010000);	// and r0, r1, r0
	arm_Reg[0].I = 0xf0f0f0f0;
	arm_Reg[1].I = 0xffffffff;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xf0f0f0f0);

	PrepareOp(0xe1a00251);	// asr r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xfffffff8;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xfffffffe);

	PrepareOp(0xe1a00241); // asr r0, r1, 4
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x0ffffff0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x00ffffff);

	PrepareOp(0xe0210002);	// eor r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0xffff0000;
	arm_Reg[2].I = 0xf0f0f0f0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x0f0ff0f0);

	PrepareOp(0xe0210000);	// eor r0, r1, r0
	arm_Reg[0].I = 0xf0f0f0f0;
	arm_Reg[1].I = 0xffffffff;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x0f0f0f0f);

	PrepareOp(0xe1810000);	// orr r0, r1, r0
	arm_Reg[0].I = 0xf0f0f0f0;
	arm_Reg[1].I = 0x0f0f0f0f;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xffffffff);

	PrepareOp(0xe1a00211);	// lsl r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 8;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x100);

	PrepareOp(0xe1a00231);	// lsr r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x100;
	arm_Reg[2].I = 4;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x10);

	PrepareOp(0xe1a00271);	// ror r0, r1, r2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x12345678;
	arm_Reg[2].I = 16;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x56781234);

	PrepareOp(0xe1300001);	// teq r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_NZCV_EQ(0);
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG | V_FLAG;	// set C,V
	arm_Reg[0].I = 1;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG | V_FLAG);	// Z,C,V

	PrepareOp(0xe1100001);	// tst r0, r1
	ResetNZCV();
	arm_Reg[0].I = 1;
	arm_Reg[1].I = 2;
	RunOp();
	ASSERT_NZCV_EQ(0x40000000);	// Z
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG | V_FLAG;	// set C,V
	arm_Reg[0].I = 3;
	arm_Reg[1].I = 2;
	RunOp();
	ASSERT_NZCV_EQ(C_FLAG | V_FLAG);	// C,V
}

TEST_F(AicaArmTest, Operand2ImmTest)
{
	PrepareOp(0xe2810003);	// add r0, r1, #3
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 4);

	PrepareOp(0xe2a10003);	// adc r0, r1, #3
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 5);

	PrepareOp(0xe2410003);	// sub r0, r1, #3
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 7;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 4);

	PrepareOp(0xe2610003);	// rsb r0, r1, #3
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 2);

	PrepareOp(0xe2c10003);	// sbc r0, r1, #3
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 10;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 6);

	PrepareOp(0xe2e10010);	// rsc r0, r1, #16
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 6;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 9);

	PrepareOp(0xe3500010);	// cmp r0, #16
	ResetNZCV();
	arm_Reg[0].I = 16;
	RunOp();
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG);

	PrepareOp(0xe3700001);	// cmn r0, #1
	ResetNZCV();
	arm_Reg[0].I = 0xffffffff;
	RunOp();
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG);

	PrepareOp(0xe2010001);	// and r0, r1, #1
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 3;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0xe3810001);	// orr r0, r1, #1
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 3);

	PrepareOp(0xe2210001);	// eor r0, r1, #1
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 3;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 2);

	PrepareOp(0xe3c10001);	// bic r0, r1, #1
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 3;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 2);

	PrepareOp(0xe3100001);	// tst r0, #1
	ResetNZCV();
	arm_Reg[0].I = 2;
	RunOp();
	ASSERT_NZCV_EQ(Z_FLAG);
	ResetNZCV();
	arm_Reg[0].I = 1;
	RunOp();
	ASSERT_NZCV_EQ(0);

	PrepareOp(0xe3300001);	// teq r0, #1
	ResetNZCV();
	arm_Reg[0].I = 1;
	RunOp();
	ASSERT_NZCV_EQ(Z_FLAG);
	ResetNZCV();
	arm_Reg[0].I = 2;
	RunOp();
	ASSERT_NZCV_EQ(0);

	PrepareOp(0xe2522001);	// subs r2, #1
	ResetNZCV();
	arm_Reg[2].I = 1;
	RunOp();
	ASSERT_NZCV_EQ(Z_FLAG | C_FLAG);
	ResetNZCV();
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_NZCV_EQ(C_FLAG);
	ResetNZCV();
	arm_Reg[2].I = 0;
	RunOp();
	ASSERT_NZCV_EQ(N_FLAG);
}

TEST_F(AicaArmTest, Operand2ShiftImmTest)
{
	PrepareOp(0xe0810202);	// add r0, r1, r2, LSL #4
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x21);

	PrepareOp(0xe0810142); // add r0, r1, r2, ASR #2
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = -8;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, -1);

	PrepareOp(0xe08100a2); // add r0, r1, r2, LSR #1
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x80000000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x40000001);

	PrepareOp(0xe0810862); // add r0, r1, r2, ROR #16
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x56771234;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x12345678);

	PrepareOp(0xe0810062);	// add r0, r1, r2, RRX
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x22222221;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x11111111);
	ASSERT_NZCV_EQ(0);	//

	PrepareOp(0xe1910062);	// orrs r0, r1, r2, RRX
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;	// set C
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x22222221;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x91111111);
	ASSERT_NZCV_EQ(N_FLAG | C_FLAG); // N,C

	// When an Operand2 constant is used with the instructions MOVS, MVNS, ANDS, ORRS, ORNS, EORS, BICS, TEQ or TST, the carry flag is updated to bit[31] of the constant,
	// if the constant is greater than 255 and can be produced by shifting an 8-bit value.
	PrepareOp(0xe3b00102);	// movs r0, #0x80000000
	ResetNZCV();
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x80000000);
	ASSERT_NZCV_EQ(N_FLAG | C_FLAG); // N,C

	PrepareOp(0xe3f00000);	// mvns r0, #0
	arm_Reg[RN_PSR_FLAGS].I &= ~NZCV_MASK;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xffffffff);
	ASSERT_NZCV_EQ(N_FLAG); // N
}

TEST_F(AicaArmTest, Operand2RegShiftTest)
{
	PrepareOp(0xe1810312);	// orr r0, r1, r2, LSL r3
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x10;
	arm_Reg[3].I = 8;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x1001);

	PrepareOp(0xe1810352);	// orr r0, r1, r2, ASR r3
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x80000000;
	arm_Reg[3].I = 30;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xffffffff);

	PrepareOp(0xe1810332);	// orr r0, r1, r2, LSR r3
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x80000000;
	arm_Reg[3].I = 30;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 3);

	PrepareOp(0xe1810372);	// orr r0, r1, r2, ROR r3
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x43208765;
	arm_Reg[3].I = 16;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x87654321);

	PrepareOp(0xe1b0431f);	// movs r4, r15, lsl r3
	ResetNZCV();
	arm_Reg[3].I = 0;
	arm_Reg[4].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[4].I, 0x1000 + 12);
	ASSERT_NZCV_EQ(0);

	PrepareOp(0xe1b0400f);	// movs r4, r15, lsl #0
	ResetNZCV();
	arm_Reg[3].I = 0;
	arm_Reg[4].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[4].I, 0x1000 + 8);
	ASSERT_NZCV_EQ(0);
}

TEST_F(AicaArmTest, CarryTest)
{
	PrepareOp(0xe1910022); // orrs r0, r1, r2, LSR #32
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x80000000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	ASSERT_NZCV_EQ(C_FLAG); // C

	PrepareOp(0xe1910822); // orrs r0, r1, r2, LSR #16
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x80008000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x8001);
	ASSERT_NZCV_EQ(C_FLAG); // C

	PrepareOp(0xe1910042); // orrs r0, r1, r2, ASR #32
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x80000000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xffffffff);
	ASSERT_NZCV_EQ(N_FLAG | C_FLAG); // N,C

	PrepareOp(0xe1910842); // orrs r0, r1, r2, ASR #16
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x00008000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	ASSERT_NZCV_EQ(C_FLAG); // C
	arm_Reg[RN_PSR_FLAGS].I &= ~NZCV_MASK;
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x00004000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	ASSERT_NZCV_EQ(0); //

	PrepareOp(0xe1910802); // orrs r0, r1, r2, LSL #16
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	arm_Reg[2].I = 0x00010001;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x10001);
	ASSERT_NZCV_EQ(C_FLAG); // C
}

TEST_F(AicaArmTest, MemoryTest)
{
	PrepareOp(0xe5910004); // ldr r0, [r1, #4]
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x10000;
	*(u32*)&aica_ram[0x10004] = 0xbaadcafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaadcafe);

	PrepareOp(0xe5010008); // str r0, [r1, #-8]
	arm_Reg[0].I = 0xbaadcafe;
	arm_Reg[1].I = 0x10008;
	*(u32*)&aica_ram[0x10000] = 0;
	RunOp();
	ASSERT_EQ(*(u32*)&aica_ram[0x10000], 0xbaadcafe);

	PrepareOp(0xe5b10004);	// ldr r0, [r1, #4]!
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x10000;
	*(u32*)&aica_ram[0x10004] = 0xbaadcafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaadcafe);
	ASSERT_EQ(arm_Reg[1].I, 0x10004);

	PrepareOp(0xe4110004);	// ldr r0, [r1], #-4
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x10004;
	*(u32*)&aica_ram[0x10004] = 0xbaadcafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaadcafe);
	ASSERT_EQ(arm_Reg[1].I, 0x10000);

	PrepareOp(0xe4900004);	// ldr r0, [r0], #4
	arm_Reg[0].I = 0x10004;
	*(u32*)&aica_ram[0x10004] = 0xbaadcafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaadcafe);

	PrepareOp(0xe5b00004);	// ldr r0, [r0, #4]!
	arm_Reg[0].I = 0x10000;
	*(u32*)&aica_ram[0x10000] = 0xbaadcafe;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0xbaadcafe);

	PrepareOp(0xe51f0004);	// ldr r0, [r15, #-4]
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);

	PrepareOp(0xe79000a4);	// ldr r0, [r0, r4, LSR #1]
	arm_Reg[0].I = 0x1003;
	arm_Reg[4].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);

	PrepareOp(0xe7900084);	// ldr r0, [r0, r4, LSL #1]
	arm_Reg[0].I = 0x1002;
	arm_Reg[4].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);

	PrepareOp(0xe7900024);	// ldr r0, [r0, r4, LSR #32]
	arm_Reg[0].I = 0x1004;
	arm_Reg[4].I = 0x12345678;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[4].I, 0x12345678);

	PrepareOp(0xe7900044);	// ldr r0, [r0, r4, ASR #32]
	arm_Reg[0].I = 0x1005;
	arm_Reg[4].I = 0x80000000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[4].I, 0x80000000);

	PrepareOp(0xe7920002);	// ldr r0,[r2,r2]
	arm_Reg[0].I = 5;
	arm_Reg[2].I = 0x1004 / 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[2].I, 0x1004 / 2);

	PrepareOp(0xe7920063);	// ldr r0,[r2,r3, rrx]
	ResetNZCV();
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;	// set C
	arm_Reg[0].I = 5;
	arm_Reg[2].I = 0x1006;
	arm_Reg[3].I = -4;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[2].I, 0x1006);
	ASSERT_EQ(arm_Reg[3].I, -4);

	// unaligned read
	PrepareOp(0xe7900002);	// ldr r0,[r0,r2]
	arm_Reg[0].I = 0x1004;
	arm_Reg[2].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, (*(u32*)&aica_ram[0x1004]) >> 16 | (*(u32*)&aica_ram[0x1004]) << 16);
	ASSERT_EQ(arm_Reg[2].I, 2);

	PrepareOp(0xe69000a4);	// ldr r0,[r0],r4, lsr #1
	arm_Reg[0].I = 0x1004;
	arm_Reg[4].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[4].I, 2);

	PrepareOp(0xe6920104);	// ldr r0,[r2],r4, lsl #2
	arm_Reg[0].I = 0;
	arm_Reg[2].I = 0x1004;
	arm_Reg[4].I = 2;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[2].I, 0x1004 + 8);
	ASSERT_EQ(arm_Reg[4].I, 2);

	PrepareOp(0xe6920000);	// ldr r0,[r2],r0
	arm_Reg[0].I = 123;
	arm_Reg[2].I = 0x1004;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[2].I, 0x1004 + 123);

	PrepareOp(0xe6920043);	// ldr r0,[r2],r3, asr #32
	arm_Reg[0].I = 0;
	arm_Reg[2].I = 0x1004;
	arm_Reg[3].I = 0xc0000000;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[2].I, 0x1004 - 1);
	ASSERT_EQ(arm_Reg[3].I, 0xc0000000);

	PrepareOp(0xe6920063);	// ldr r0,[r2],r3, rrx
	ResetNZCV();
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;	// set C
	arm_Reg[0].I = 5;
	arm_Reg[2].I = 0x1004;
	arm_Reg[3].I = 0xfffffffc;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, *(u32*)&aica_ram[0x1004]);
	ASSERT_EQ(arm_Reg[2].I, 0x1002);
	ASSERT_NZCV_EQ(C_FLAG); // C
	ASSERT_EQ(arm_Reg[3].I, 0xfffffffc);

	// unaligned read
	PrepareOp(0xe6900002);	// ldr r0,[r0],r2
	arm_Reg[0].I = 0x1006;
	arm_Reg[2].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, (*(u32*)&aica_ram[0x1004]) >> 16 | (*(u32*)&aica_ram[0x1004]) << 16);
	ASSERT_EQ(arm_Reg[2].I, 1);

	// conditional with write-back, false condition
	PrepareOp(0x04910004);	// ldreq r0, [r1], #4
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 0x1004;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	ASSERT_EQ(arm_Reg[1].I, 0x1004);

}

TEST_F(AicaArmTest, PcRelativeTest)
{
	PrepareOp(0xe38f0010);	// orr r0, r15, #16
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x1008 + 16);

	PrepareOp(0xe180011f); // orr r0, r15, LSL r1
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0x100C << 1);

	PrepareOp(0xe28f5c7d); // add r5, r15, #32000
	arm_Reg[5].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[5].I, 32000 + 0x1008);

	// Change a literal without modifying the instructions that use it.
	u32 ops[] = {
		0xe59f0019,    // ldr r0, [pc, #25] at 0x1000, rotates by one byte
		0xe5df1016,    // ldrb r1, [pc, #22] at 0x1004
	};
	PrepareOps(std::size(ops), ops);
	for (u32 value : { 0x12345678u, 0x89abcdefu })
	{
		*(u32 *)&aica_ram[0x1020] = value;
		RunOp();
		ASSERT_EQ(arm_Reg[0].I, (value >> 8) | (value << 24));
		ASSERT_EQ(arm_Reg[1].I, (value >> 16) & 0xff);
	}
}

TEST_F(AicaArmTest, ConditionalTest)
{
	PrepareOp(0x01a00001);	// moveq r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= Z_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0x11a00001);	// movne r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= Z_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);

	PrepareOp(0x21a00001);	// movcs r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0x31a00001);	// movcc r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);

	PrepareOp(0x41a00001);	// movmi r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= N_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0x51a00001);	// movpl r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= N_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);

	PrepareOp(0x61a00001);	// movvs r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= V_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0x71a00001);	// movvc r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= V_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);

	PrepareOp(0x81a00001);	// movhi r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= Z_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);

	PrepareOp(0x91a00001);	// movls r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= C_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I = Z_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0xa1a00001);	// movge r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= N_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= V_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0xb1a00001);	// movlt r0, r1
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= N_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[RN_PSR_FLAGS].I |= V_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);

	PrepareOp(0xc1a00001);	// movgt r0, r1
	// Z==0 && N==V
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	ResetNZCV();
	arm_Reg[RN_PSR_FLAGS].I |= Z_FLAG;
	arm_Reg[0].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	ResetNZCV();
	arm_Reg[RN_PSR_FLAGS].I |= V_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= N_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);

	PrepareOp(0xd1a00001);	// movle r0, r1
	// Z==1 || N!=V
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[1].I = 1;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
	arm_Reg[RN_PSR_FLAGS].I |= Z_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	ResetNZCV();
	arm_Reg[0].I = 0;
	arm_Reg[RN_PSR_FLAGS].I |= V_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 1);
	arm_Reg[0].I = 0;
	arm_Reg[RN_PSR_FLAGS].I |= N_FLAG;
	RunOp();
	ASSERT_EQ(arm_Reg[0].I, 0);
}

TEST_F(AicaArmTest, JumpTest)
{
	PrepareOp(0xea00003e);	// b +248
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x1100);

	PrepareOp(0xeb00003e);	// bl +248
	arm_Reg[14].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x1100);
	ASSERT_EQ(arm_Reg[14].I, 0x1004);

	PrepareOp(0xe1a0f000);	// mov pc, r0
	arm_Reg[0].I = 0x100;
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x100);

	PrepareOp(0xc1a0f000);	// movgt pc, r0
	ResetNZCV();
	arm_Reg[RN_PSR_FLAGS].I |= N_FLAG;
	arm_Reg[0].I = 0x100;
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x1004);
	ResetNZCV();
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x100);

	PrepareOp(0xe590f000); // ldr r15, [r0]
	arm_Reg[0].I = 0x10000;
	*(u32*)&aica_ram[0x10000] = 0xbaadcafc;
	*(u32*)&aica_ram[0xbaadcafc & ARAM_MASK] = 0xeafffffe;	// b .
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0xbaadcafc);

	PrepareOp(0x1b00003e);	// blne +248
	ResetNZCV();
	arm_Reg[14].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x1100);
	ASSERT_EQ(arm_Reg[14].I, 0x1004);
	ResetNZCV();
	arm_Reg[RN_PSR_FLAGS].I |= Z_FLAG;
	arm_Reg[14].I = 0;
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x1004);
	ASSERT_EQ(arm_Reg[14].I, 0);
}

TEST_F(AicaArmTest, LdmStmTest)
{
	PrepareOp(0xe8bd8000);	// ldm sp!, {pc}
	arm_Reg[13].I = 0x1100;
	*(u32*)&aica_ram[0x1100] = 0x1234;
	RunOp();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x1234);

	PrepareOp(0xe92d8000);	// stmdb sp!, {pc}
	arm_Reg[13].I = 0x1104;
	RunOp();
	ASSERT_EQ(arm_Reg[13].I, 0x1100);
	ASSERT_EQ(*(u32*)&aica_ram[0x1100], 0x1000 + 12);
}

TEST_F(AicaArmTest, RegAllocTest)
{
	u32 ops[] = {
			0xe3a00000,	// mov r0, #0
			0xe3a01001,	// mov r1, #1
			0xe3a02002,	// mov r2, #2
			0xe3a03003,	// mov r3, #3
			0xe3a04004,	// mov r4, #4
			0xe3a05005,	// mov r5, #5
			0xe3a06006,	// mov r6, #6
			0xe0800001,	// add r0, r0, r1
			0xe0811002,	// add r1, r1, r2
			0xe0822003,	// add r2, r2, r3
			0xe0833004,	// add r3, r3, r4
			0xe0844005,	// add r4, r4, r5
			0xe0855006,	// add r5, r5, r6
			0xe0866000,	// add r6, r6, r0
	};
	PrepareOps(std::size(ops), ops);
	for (int i = 0; i < 15; i++)
		arm_Reg[i].I = 0;

	RunOp();

	ASSERT_EQ(arm_Reg[0].I, 1);
	ASSERT_EQ(arm_Reg[1].I, 3);
	ASSERT_EQ(arm_Reg[2].I, 5);
	ASSERT_EQ(arm_Reg[3].I, 7);
	ASSERT_EQ(arm_Reg[4].I, 9);
	ASSERT_EQ(arm_Reg[5].I, 11);
	ASSERT_EQ(arm_Reg[6].I, 7);
}

TEST_F(AicaArmTest, ConditionRegAllocTest)
{
	u32 ops1[] = {
			0x03a0004d,	// moveq r0, #77
			0xe1a01000	// mov r1, r0
	};
	PrepareOps(std::size(ops1), ops1);
	arm_Reg[0].I = 22;
	arm_Reg[1].I = 22;
	ResetNZCV();

	RunOp();

	ASSERT_EQ(arm_Reg[0].I, 22);
	ASSERT_EQ(arm_Reg[1].I, 22);

	u32 ops2[] = {
			0x01a01000,	// moveq r1, r0
			0xe1a02000	// mov r2, r0
	};
	PrepareOps(std::size(ops2), ops2);
	arm_Reg[0].I = 22;
	arm_Reg[1].I = 0;
	arm_Reg[2].I = 0;
	ResetNZCV();

	RunOp();

	ASSERT_EQ(arm_Reg[0].I, 22);
	ASSERT_EQ(arm_Reg[1].I, 0);
	ASSERT_EQ(arm_Reg[2].I, 22);
}

// The steps and the results of the next two tests come from a Dreamcast
TEST_F(AicaArmTest, InterruptLineTest)
{
	const auto level = [] { return (int)readReg<u8>(REG_L); };
	const auto end = [] { writeReg<u8>(REG_M, 1); };

	reset();
	// level 2 comes while level 1 is in service
	interruptChange(1);
	ASSERT_TRUE(e68k_out);
	ASSERT_EQ(1, level());
	ASSERT_FALSE(e68k_out);
	ASSERT_EQ(1, level());
	interruptChange(2);
	ASSERT_TRUE(e68k_out);
	ASSERT_EQ(2, level());
	ASSERT_FALSE(e68k_out);
	end();
	ASSERT_TRUE(e68k_out);	// still pending
	ASSERT_EQ(2, level());
	ASSERT_FALSE(e68k_out);
	interruptChange(1);
	end();
	ASSERT_FALSE(e68k_out);	// level 1 is still in service
	interruptChange(0);
	end();
	ASSERT_FALSE(e68k_out);

	// level 2 comes before level 1 is read
	interruptChange(1);
	interruptChange(2);
	ASSERT_EQ(1, level());
	ASSERT_TRUE(e68k_out);
	ASSERT_EQ(2, level());
	ASSERT_FALSE(e68k_out);
	interruptChange(0);
	end();
	end();

	// a lower level has to wait
	interruptChange(2);
	ASSERT_EQ(2, level());
	interruptChange(1);
	ASSERT_FALSE(e68k_out);
	end();
	ASSERT_TRUE(e68k_out);
	ASSERT_EQ(1, level());
	interruptChange(0);
	end();

	// the line stays up until the level is read, even if nothing is pending any more
	interruptChange(1);
	interruptChange(0);
	ASSERT_TRUE(e68k_out);
	end();
	ASSERT_TRUE(e68k_out);
	ASSERT_EQ(1, level());
	ASSERT_FALSE(e68k_out);

	// a reset forgets the interrupt in service
	interruptChange(1);
	ASSERT_FALSE(e68k_out);
	reset();
	ASSERT_EQ(0, level());
	interruptChange(1);
	ASSERT_TRUE(e68k_out);
	reset();
}

TEST_F(AicaArmTest, InterruptLevelTest)
{
	constexpr u16 TIMER_A_INT = 1 << 6;
	constexpr u16 TIMER_B_INT = 1 << 7;
	const auto levelOf = [](u16 level1, u16 level2, u16 pending) {
		reset();
		writeReg<u16>(SCIEB_addr, 0);
		writeReg<u16>(SCIRE_addr, 0x7ff);
		writeReg<u16>(SCILV0_addr, level1);
		writeReg<u16>(SCILV1_addr, level2);
		writeReg<u16>(SCILV2_addr, 0);
		SCIPD->full = pending;
		writeReg<u16>(SCIEB_addr, TIMER_A_INT | TIMER_B_INT);
		return e68k_out ? (int)readReg<u8>(REG_L) : -1;
	};
	// the highest level comes first
	ASSERT_EQ(2, levelOf(TIMER_A_INT, TIMER_B_INT, TIMER_A_INT | TIMER_B_INT));
	ASSERT_EQ(2, levelOf(TIMER_B_INT, TIMER_A_INT, TIMER_A_INT | TIMER_B_INT));
	ASSERT_EQ(1, levelOf(TIMER_A_INT, TIMER_B_INT, TIMER_A_INT));
	// Masking the last pending source still clears the input to the interrupt controller.
	ASSERT_TRUE(aica_interr);
	writeReg<u16>(SCIEB_addr, 0);
	ASSERT_FALSE(aica_interr);
	writeReg<u8>(REG_M, 1);
	ASSERT_FALSE(e68k_out);
	// level 0 is no interrupt
	ASSERT_EQ(-1, levelOf(0, TIMER_B_INT, TIMER_A_INT));
	reset();
}

// Measured on a Dreamcast
TEST_F(AicaArmTest, MidiOutputTest)
{
	constexpr u32 MIDI_OUT = 1 << 9;
	const auto flag = [] { return (readAicaReg<u32>(0x28a0) & MIDI_OUT) != 0; };
	const auto status = [] { return (readAicaReg<u32>(0x2808) >> 11) & 3; };	// 1: empty, 2: full

	Arm7Enabled = false;
	ASSERT_FALSE(flag());
	// the voice number next to it is no MIDI data
	writeAicaReg<u8>(0x280d, 5);
	timeStep();
	ASSERT_FALSE(flag());
	// one byte leaves the queue at once
	writeAicaReg<u8>(0x280c, 0);
	ASSERT_EQ(status(), 0u);
	timeStep();
	ASSERT_TRUE(flag());
	ASSERT_EQ(status(), 1u);
	// it stays cleared
	writeAicaReg<u32>(0x28a4, MIDI_OUT);
	for (int i = 0; i < 100; i++)
		timeStep();
	ASSERT_FALSE(flag());
	// four bytes fit, each of them takes 14 samples
	for (int i = 0; i < 6; i++)
		writeAicaReg<u16>(0x280c, 0);
	ASSERT_EQ(status(), 2u);
	for (int i = 0; i < 1 + 3 * 14; i++)
	{
		ASSERT_FALSE(flag());
		timeStep();
	}
	ASSERT_TRUE(flag());
	ASSERT_EQ(status(), 1u);
	// a write cancels it
	writeAicaReg<u8>(0x280c, 0);
	ASSERT_FALSE(flag());
}

// The last channel uses the top bit of the mask. A format write takes effect
// without a new key on, and restoring a state must restore the old format.
TEST_F(AicaArmTest, ChannelMemoryUseTest)
{
	constexpr u32 V = 63 * 0x80;
	constexpr u64 bit = 1ull << 63;
	writeAicaReg<u16>(V + 4, 0);
	writeAicaReg<u16>(V + 8, 0);
	writeAicaReg<u16>(V + 0xc, 1000);
	writeAicaReg<u16>(V + 0x10, 31);
	writeAicaReg<u16>(V + 0x18, 0);
	writeAicaReg<u16>(V, 0xc200);	// looping PCM16
	timeStep();
	ASSERT_EQ(bit, sgc::memoryUse() & bit);

	writeAicaReg<u8>(V + 1, 0x43);	// ADPCM, still at position zero
	ASSERT_EQ(0u, sgc::memoryUse() & bit);
	std::vector<u8> state;
	save(state);
	timeStep();
	timeStep();
	ASSERT_EQ(bit, sgc::memoryUse() & bit);

	writeAicaReg<u8>(V + 1, 0x42);
	restore(state);
	ASSERT_EQ(0u, sgc::memoryUse() & bit);
	writeAicaReg<u8>(V + 1, 0x42);
	ASSERT_EQ(bit, sgc::memoryUse() & bit);
}

// Pitch changes take effect on the next sample. The square LFO phase and
// the fractional sample position both have to survive a state restore.
TEST_F(AicaArmTest, ChannelPitchTest)
{
	constexpr u32 V = 5 * 0x80;
	const auto position = [](int samples) {
		while (samples-- > 0)
			timeStep();
		return readAicaReg<u16>(0x2814);
	};
	Arm7Enabled = false;
	fastLfo(V);
	writeAicaReg<u8>(0x280d, 5);
	writeAicaReg<u16>(V + 4, 0);
	writeAicaReg<u16>(V + 8, 0);
	writeAicaReg<u16>(V + 0xc, 4000);
	writeAicaReg<u16>(V + 0x10, 31);
	writeAicaReg<u16>(V + 0x14, 31);
	writeAicaReg<u16>(V + 0x18, 0);
	writeAicaReg<u16>(V + 0x1c, 31 << 10);
	writeAicaReg<u16>(V, 0xc200);
	ASSERT_EQ(0u, position(1));	// key on takes effect at the end of this sample
	ASSERT_EQ(8u, position(8));
	writeAicaReg<u8>(V + 0x19, 8);
	ASSERT_EQ(24u, position(8));

	// At one LFO tick per sample the two halves advance by 1150/1024
	// and 896/1024 respectively for 128 samples each.
	writeAicaReg<u8>(V + 0x19, 0);
	writeAicaReg<u16>(V + 0x1c, 0x8000 | (31 << 10) | (1 << 8) | (7 << 5));
	writeAicaReg<u16>(V + 0x1c, (31 << 10) | (1 << 8) | (7 << 5));
	ASSERT_EQ(166u, position(127));
	std::vector<u8> state;
	save(state);
	ASSERT_EQ(167u, position(1));
	ASSERT_EQ(279u, position(128));
	writeAicaReg<u16>(V + 0x1c, 0);
	writeAicaReg<u16>(V + 0x18, 0x200);
	ASSERT_EQ(291u, position(8));
	restore(state);
	ASSERT_EQ(167u, position(1));
	ASSERT_EQ(279u, position(128));
}

// The three shapes of the pitch LFO, with a change in every sample. The rule
// behind these positions matched a Dreamcast in 27 recordings of 1100 samples.
TEST_F(AicaArmTest, PitchLfoTest)
{
	constexpr u32 V = 5 * 0x80;
	struct { u32 wave, depth, fns; u32 positions[4]; } cases[] = {
		{ 0, 7, 1008, { 16744, 34504, 49216, 64945 } },
		{ 0, 3, 471, { 11974, 23994, 35874, 47802 } },
		{ 1, 7, 1008, { 18256, 36512, 50736, 64960 } },
		{ 1, 4, 628, { 13408, 26816, 39824, 52832 } },
		{ 2, 7, 1008, { 17252, 34504, 49724, 64945 } },
		{ 2, 5, 785, { 14687, 29374, 43609, 57844 } },
	};
	Arm7Enabled = false;
	fastLfo(V);
	writeAicaReg<u8>(0x280d, 5);
	for (const auto& c : cases)
	{
		const u32 lfo = 31 << 10 | c.wave << 8 | c.depth << 5;
		writeAicaReg<u32>(V + 0x14, 0x1f);
		writeAicaReg<u32>(V, 0x8000);
		for (int i = 0; i < 600; i++)
			timeStep();
		writeAicaReg<u32>(V + 4, 0);
		writeAicaReg<u32>(V + 8, 0);
		writeAicaReg<u32>(V + 0xc, 0xfff0);
		writeAicaReg<u32>(V + 0x10, 0x1f);
		writeAicaReg<u32>(V + 0x18, 7 << 11 | c.fns);
		writeAicaReg<u32>(V + 0x1c, 0x8000 | lfo);	// the reset bit holds the LFO
		writeAicaReg<u32>(V, 0xc200);
		timeStep();
		writeAicaReg<u32>(V + 0x1c, lfo);
		for (u32 expected : c.positions)
		{
			for (int i = 0; i < 64; i++)
				timeStep();
			ASSERT_EQ(expected, readAicaReg<u32>(0x2814)) << "wave " << c.wave << " depth " << c.depth;
		}
	}

	// the random shape changes the pitch in every sample
	writeAicaReg<u32>(V + 0x1c, 3 << 8 | 7 << 5);
	std::vector<u32> steps;
	u32 last = readAicaReg<u32>(0x2814);
	for (int i = 0; i < 32; i++)
	{
		timeStep();
		const u32 position = readAicaReg<u32>(0x2814);
		steps.push_back((position - last) & 0xffff);
		last = position;
	}
	std::sort(steps.begin(), steps.end());
	ASSERT_LT(16, std::unique(steps.begin(), steps.end()) - steps.begin());
}

// The LFO of one game must not go on in the next.
TEST_F(AicaArmTest, LfoInitTest)
{
	const auto play = [] {
		constexpr u32 V = 5 * 0x80;
		Arm7Enabled = false;
		writeAicaReg<u8>(0x280d, 5);
		writeAicaReg<u32>(V + 0xc, 0xfff0);
		writeAicaReg<u32>(V + 0x10, 0x1f);
		writeAicaReg<u32>(V + 0x1c, 8 << 10 | 7 << 5);	// a new pitch every 252 samples
		writeAicaReg<u32>(V, 0xc200);
		std::vector<u32> positions;
		for (int i = 0; i < 3000; i++)
		{
			timeStep();
			positions.push_back(readAicaReg<u32>(0x2814));
		}
		return positions;
	};
	const auto first = play();
	emu.term();
	emu.init(DC_PLATFORM_DREAMCAST);
	ASSERT_EQ(first, play());
}

// The volume LFO at full depth takes away 0 to 254 steps of 3/32 dB. The rule
// matched a Dreamcast in 108 recordings of 1100 samples.
TEST_F(AicaArmTest, VolumeLfoTest)
{
	constexpr int VOICE = 5;
	constexpr u32 V = VOICE * 0x80;
	Arm7Enabled = false;
	for (u32 i = 0; i < 0x2100; i += 4)
		*(u32 *)&aica_ram[i] = 0x7fff7fff;
	fastLfo(V);
	startVoice(VOICE, 0, 0, 0x8000 | 31 << 10, 0);
	runSamples(100);
	// each step of the total level is 4 steps of the LFO
	std::vector<s32> levels;
	for (u32 tl = 0; tl < 64; tl++)
	{
		writeAicaReg<u32>(V + 0x28, tl << 8 | 0x24);
		runSamples(1);
		levels.push_back(dsp::state.MIXS[0]);
	}
	writeAicaReg<u32>(V + 0x28, 0x24);
	for (u32 wave = 0; wave < 3; wave++)
		for (u32 depth = 0; depth < 8; depth++)
		{
			const u32 lfo = 31 << 10 | wave << 3 | depth;
			writeAicaReg<u32>(V + 0x1c, 0x8000 | lfo);
			runSamples(1);
			writeAicaReg<u32>(V + 0x1c, lfo);
			for (int i = 0; i < 300; i++)
			{
				runSamples(1);
				const u32 state = i & 0xff;
				const u32 value = wave == 0 ? state : wave == 1 ? (state < 128 ? 0 : 255) : (state < 128 ? state : 255 - state) * 2;
				const u32 attenuation = depth == 0 ? 0 : (value & 254) >> (7 - depth);
				ASSERT_EQ(levels[attenuation / 4], dsp::state.MIXS[0]) << "wave " << wave << " depth " << depth << " sample " << i;
			}
		}

	// a new speed waits for the end of the old period, here 1020 samples
	writeAicaReg<u32>(V + 0x1c, 0x8000);
	runSamples(2);
	writeAicaReg<u32>(V + 0x1c, 31 << 10 | 1 << 3 | 7);
	runSamples(1019 + 126);
	ASSERT_EQ(levels[0], dsp::state.MIXS[0]);
	runSamples(3);
	ASSERT_EQ(levels[63], dsp::state.MIXS[0]);
}

// Noise and the random LFO shapes of all voices come from one shift register.
// The rules matched a Dreamcast in every sample of 47 recordings.
TEST_F(AicaArmTest, NoiseTest)
{
	Arm7Enabled = false;
	for (u32 i = 0; i < 0x2100; i += 4)
		*(u32 *)&aica_ram[i] = 0x7fff7fff;
	startVoice(10, 0x400, 0, 0, 0);
	startVoice(11, 0x400, 13 << 11, 0, 1);	// the pitch doesn't matter
	startVoice(8, 0, 0, 3 << 3 | 7, 3);	// random volume, the LFO speed doesn't matter
	runSamples(100);
	std::vector<u8> state;
	std::vector<u8> bytes;
	for (int i = 0; i < 200; i++)
	{
		if (i == 100)
			save(state);
		runSamples(1);
		const u8 n = noiseByte(0);
		bytes.push_back(n);
		// one step of the register from voice to voice
		ASSERT_EQ(n >> 1, noiseByte(1) & 0x7f);
		if (i >= 17)
			ASSERT_EQ(bytes[i - 17] ^ bytes[i - 12], n);
	}
	ASSERT_LT(100, std::set<u8>(bytes.begin(), bytes.end()).size());

	// voice 8's random volume is the noise of voice 10
	std::array<s32, 256> byNoise {};
	for (int i = 0; i < 3000; i++)
	{
		runSamples(1);
		s32& level = byNoise[noiseByte(0) & 0xfe];
		if (level == 0)
			level = dsp::state.MIXS[3];
		ASSERT_EQ(level, dsp::state.MIXS[3]);
	}
	ASSERT_GT(byNoise[0], byNoise[64]);
	ASSERT_GT(byNoise[64], byNoise[254]);

	restore(state);
	for (int i = 100; i < 200; i++)
	{
		runSamples(1);
		ASSERT_EQ(bytes[i], noiseByte(0));
	}
}

// Envelope and end of a sound, as read on a Dreamcast
TEST_F(AicaArmTest, VoiceTest)
{
	constexpr u32 V = 5 * 0x80;
	u32 state, level;
	const auto read = [&] {
		const u32 r = readAicaReg<u32>(0x2810);
		state = (r >> 13) & 3;
		level = r & 0x1fff;
	};
	const auto run = [&](int samples) {
		for (int i = 0; i < samples; i++)
			timeStep();
		read();
	};
	const auto start = [&](bool loop, u32 env1, u32 env2, u32 pitch = 0) {
		writeAicaReg<u32>(V + 0x14, 0x1f);
		writeAicaReg<u32>(V, 0x8000);
		run(600);
		ASSERT_EQ(0x1fffu, level);
		writeAicaReg<u32>(V + 4, 0);
		writeAicaReg<u32>(V + 8, 0);
		writeAicaReg<u32>(V + 0xc, 1000);
		writeAicaReg<u32>(V + 0x10, env1);
		writeAicaReg<u32>(V + 0x14, env2);
		writeAicaReg<u32>(V + 0x18, pitch);
		writeAicaReg<u32>(V, 0xc080 | (loop ? 0x200 : 0));
		timeStep();
		read();
	};
	Arm7Enabled = false;
	writeAicaReg<u8>(0x280d, 5);

	// attack rate 48: 1/16 of the rest every second sample
	start(true, 24, 0x1f | 15 << 10);
	ASSERT_EQ(0x280u, level);
	std::vector<u32> levels;
	while (levels.size() < 6)
	{
		const u32 last = level;
		run(1);
		if (level != last)
			levels.push_back(level);
	}
	ASSERT_EQ((std::vector<u32>{ 0x257, 0x231, 0x20d, 0x1ec, 0x1cd, 0x1b0 }), levels);

	// decay 2 of rate 28: one level in 64 samples
	start(true, 0x1f | 14 << 11, 0x1f | 15 << 10);
	run(100);
	ASSERT_EQ(2u, state);
	const u32 before = level;
	run(6400);
	ASSERT_EQ(before + 100, level);

	// the upper half of an octave adds one step, but not when key scaling plus octave is below 0
	start(true, 0x1f | 14 << 11, 0x1f, 0x200);
	run(100);
	const u32 scaled = level;
	run(6400);
	ASSERT_EQ(scaled + 125, level);
	start(true, 0x1f | 14 << 11, 0x1f, 0x5a00);
	run(100);
	const u32 low = level;
	run(6400);
	ASSERT_EQ(low + 100, level);

	// the pitch keeps 14 fraction bits: 127 / 16384 of a sample per tick here
	start(true, 0x1f, 0x1f, 0x43ff);
	run(100000);
	ASSERT_EQ(775u, readAicaReg<u32>(0x2814));

	// rate 0 doesn't move, even at a high pitch
	start(true, 0x1f, 0x1f | 14 << 10, 0x3800);
	run(20000);
	ASSERT_EQ(0u, level);

	// a loop start behind the loop end: from there on LSA - LEA is added once per sample
	const auto position = [] { return readAicaReg<u32>(0x2814); };
	start(true, 0x1f, 0x1f);
	writeAicaReg<u32>(V + 8, 600);
	writeAicaReg<u32>(V + 0xc, 300);
	while (position() < 599)
		timeStep();
	for (u32 expected : { 600, 901, 1202, 1503 })
	{
		timeStep();
		ASSERT_EQ(expected, position());
	}

	// a sound can be seen at its end for one sample, and its KYONB stays set
	start(false, 0x1f, 0x1f);
	while (position() < 998)
		timeStep();
	for (u32 expected : { 999, 1000, 0, 0 })
	{
		timeStep();
		ASSERT_EQ(expected, position());
		ASSERT_EQ(0x4000u, readAicaReg<u32>(V) & 0x4000);
	}

	// the last possible end of an ADPCM stream
	for (bool loop : { true, false })
	{
		start(loop, 0x1f, 0x1f);
		writeAicaReg<u32>(V + 8, 0x100);
		writeAicaReg<u32>(V + 0xc, 0xfffe);
		writeAicaReg<u32>(V, 0x4180 | (loop ? 0x200 : 0));
		while (position() < 0xfffd)
			timeStep();
		timeStep();
		ASSERT_EQ(loop ? 0x100u : 0xfffeu, position());
		timeStep();
		ASSERT_EQ(loop ? 0x101u : 0u, position());
	}

	// an ADPCM stream is decoded in whole words of 4 samples, wherever it loops
	for (u32 i = 0; i < 32; i++)
		aica_ram[i] = i * 151 + 43;
	const auto secondPass = [&](u32 begin, u32 end) {
		start(true, 0x1f, 0x1f);
		writeAicaReg<u32>(V + 0x20, 0xf0);	// send to DSP input 0 at full level
		writeAicaReg<u32>(V + 0x28, 0x24);
		writeAicaReg<u32>(V + 8, begin);
		writeAicaReg<u32>(V + 0xc, end);
		writeAicaReg<u32>(V, 0x8000);
		run(600);
		writeAicaReg<u32>(V, 0xc380);
		run(end + 1);
		std::vector<s32> samples;
		for (u32 i = begin; i < 40; i++)
		{
			run(1);
			samples.push_back(dsp::state.MIXS[0]);
		}
		return samples;
	};
	auto whole = secondPass(0, 64);
	ASSERT_EQ(whole, secondPass(0, 63));
	ASSERT_EQ(whole, secondPass(0, 61));
	whole.erase(whole.begin(), whole.begin() + 2);
	ASSERT_EQ(whole, secondPass(2, 63));

	// at 3.23 times the speed, the console is late in these samples and plays nothing
	for (u32 i = 0; i < 256; i++)
		aica_ram[i] = i * 151 + 43;
	start(false, 0x1f, 0x1f);
	writeAicaReg<u32>(V + 0x18, 0x0a77);
	writeAicaReg<u32>(V + 0x20, 0xf0);
	writeAicaReg<u32>(V + 0x28, 0x24);
	writeAicaReg<u32>(V + 0xc, 0xfff0);
	writeAicaReg<u32>(V, 0x8000);
	run(600);
	writeAicaReg<u32>(V, 0xc180);
	run(2);
	std::vector<int> silent;
	for (int i = 1; i < 100; i++)
	{
		run(1);
		if (dsp::state.MIXS[0] == 0)
			silent.push_back(i);
	}
	ASSERT_EQ((std::vector<int>{ 22, 48, 69, 74, 95 }), silent);

	// the envelope goes on after the end of the sound
	start(false, 0x1f, 0x1f);
	run(1100);
	ASSERT_EQ(2u, state);
	ASSERT_EQ(0u, level);
	ASSERT_EQ(0u, readAicaReg<u32>(0x2814));
	// it can't start again without a key off
	writeAicaReg<u32>(V, 0xc080);
	run(10);
	ASSERT_EQ(0u, readAicaReg<u32>(0x2814));
	// off and on within a sample does nothing
	writeAicaReg<u32>(V, 0x8080);
	writeAicaReg<u32>(V, 0xc080);
	run(10);
	ASSERT_EQ(0u, readAicaReg<u32>(0x2814));
	writeAicaReg<u32>(V, 0x8080);
	run(5);
	ASSERT_EQ(3u, state);
	writeAicaReg<u32>(V, 0xc080);
	run(10);
	ASSERT_NE(0u, readAicaReg<u32>(0x2814));
}

#if FEAT_AREC != DYNAREC_NONE
// Fetches near cycle zero can wait for the DSP. An internal step can also
// end at the boundary, for example in a multiply or a register shift.
TEST_F(AicaArmTest, SampleBoundaryTest)
{
	for (bool busy : { false, true })
	{
		for (int i : { 105, 106, 109, 110, 112 })
			writeAicaReg<u16>(0x3408 + i * 16, busy ? 0x2000 : 0);
		for (u32 op : { 0xe0800002u, 0xe0800312u, 0xe5910000u, 0xe0000291u })
		{
			u32 ops[] = { op, 0xe28cc001, 0xeafffffc };	// count iterations
			PrepareOps(std::size(ops), ops);
			for (int start = -32; start <= 0; start += 4)
			{
				arm_Reg[R15_ARM_NEXT].I = 0x1000;
				arm_Reg[1].I = 0x10000;
				arm_Reg[2].I = 0x12345678;
				arm_Reg[3].I = 3;
				arm_Reg[12].I = 0;
				timing = {};
				timing.now = start;
				timing.lastStep = start - 4;
				timing.previousStep = start - 12;
				RunSample();
				ASSERT_FALSE(HasFatalFailure()) << "start " << start << " op " << std::hex << op;
			}
		}
	}
}

TEST_F(AicaArmTest, DirectTargetsTest)
{
	for (u32 dist : { 4u, 5u, 8u, 11u, 29u, 30u, 31u, 32u, 33u, 42u, 128u })
	{
		for (bool link : { false, true })
		{
			u32 ops[144];
			std::fill_n(ops, std::size(ops), 0xe2822001);	// add r2, r2, #1
			ops[0] = 0xe3500000;                           // cmp r0, #0
			ops[1] = (link ? 0x0b000000u : 0x0a000000u) + dist - 3;
			ops[2] = 0xe5843000;                           // str r3, [r4]
			ops[3] = 0xea000000 + dist - 4;                // b dist+1
			ops[dist + 3] = 0xe2555001;                    // subs r5, r5, #1
			ops[dist + 4] = 0x1a000000 | ((0u - dist - 6) & 0xffffff);
			ops[dist + 5] = 0xea000000;                    // b dist+7
			ops[dist + 7] = 0xeafffffe;                    // b .
			PrepareOps(std::size(ops), ops);
			for (int i = 0; i < 14; ++i)
			{
				arm_Reg[0].I = i % 3;
				arm_Reg[2].I = 7;
				arm_Reg[3].I = 0xe2822000 + i;
				arm_Reg[4].I = 0x1000 + 4 * (dist + 1);
				arm_Reg[5].I = 2;
				arm_Reg[14].I = 42;
				if (i == 7)
					*(u32 *)&aica_ram[0x1000 + 4 * dist] = 0xe2822040;
				arm_Reg[R15_ARM_NEXT].I = (i == 10) ? 0x1000 + 4 * (dist + 2) : 0x1000;
				timing = {};
				timing.now = (i < 5) ? 8 : 500 - (i - 4) * 8;
				timing.lastStep = timing.now - 8;
				timing.previousStep = timing.now - 16;
				RunSample();
				ASSERT_FALSE(HasFatalFailure()) << dist << " " << i;
			}
		}
	}

	// Jump to address zero, then follow 40 non-adjacent direct branches.
	u32 jump[] = { 0xeafffbfe };
	PrepareOps(1, jump);
	for (int i = 0; i < 40; ++i)
		*(u32 *)&aica_ram[i * 8] = 0xea000000;
	RunOp();
	ASSERT_FALSE(HasFatalFailure());
	for (int i = 0; i < 3; ++i)
	{
		RunSample();
		ASSERT_FALSE(HasFatalFailure());
	}
	ASSERT_EQ(320u, arm_Reg[R15_ARM_NEXT].I);
}

// Each instruction depends on the flags set by the first one. The sample
// can end after any of them, and one changes between two runs.
TEST_F(AicaArmTest, PartialSequenceTest)
{
	const auto check = [this](int start, u32 expected, u32 pc) {
		arm_Reg[0].I = 0xffffffff;
		arm_Reg[1].I = 0;
		arm_Reg[R15_ARM_NEXT].I = 0x1000;
		timing = {};
		timing.now = start;
		timing.lastStep = start - 8;
		timing.previousStep = start - 16;
		RunSample();
		EXPECT_EQ(0u, arm_Reg[0].I);
		EXPECT_EQ(expected, arm_Reg[1].I);
		EXPECT_EQ(pc, arm_Reg[R15_ARM_NEXT].I);
	};

	u32 ops[] = {
		0xe2900001,	// adds r0, r0, #1
		0x02811002,	// addeq r1, r1, #2
		0x12811004,	// addne r1, r1, #4
		0xe2811008,	// add r1, r1, #8
	};
	PrepareOps(std::size(ops), ops);
	check(468, 10, 0x1010);
	check(476, 2, 0x100c);
	check(484, 2, 0x1008);
	check(492, 0, 0x1004);
	*(u32 *)&aica_ram[0x1004] = 0x02811003;	// addeq r1, r1, #3
	check(468, 11, 0x1010);
}

// A branch right after the instruction that sets its flags. The branch can
// miss the end of the sample. Also change it between runs.
TEST_F(AicaArmTest, FlagBranchTest)
{
	// A taken BL needs two more fetches than a skipped one.
	u32 pair[] = { 0xe3100001, 0x0b000000 };	// tst r0, #1 then bleq 0x100c
	PrepareOps(std::size(pair), pair);
	const auto check = [this](int start, u32 r0, int end, u32 pc, u32 lr) {
		arm_Reg[0].I = r0;
		arm_Reg[14].I = 42;
		arm_Reg[R15_ARM_NEXT].I = 0x1000;
		timing = {};
		timing.now = start;
		timing.lastStep = start - 8;
		timing.previousStep = start - 16;
		RunSample();
		EXPECT_EQ(end - 512, timing.now);
		EXPECT_EQ(end - 8 - 512, timing.lastStep);
		EXPECT_EQ(end - 16 - 512, timing.previousStep);
		EXPECT_EQ(pc, arm_Reg[R15_ARM_NEXT].I);
		EXPECT_EQ(lr, arm_Reg[14].I);
	};
	check(468, 0, 500, 0x100c, 0x1008);	// taken
	check(472, 0, 480, 0x1004, 42);		// taken but too late
	check(484, 1, 500, 0x1008, 42);		// skipped
	check(492, 1, 500, 0x1004, 42);		// skipped but too late

	for (u32 cond : { 0u, 1u, 4u, 5u })
		for (u32 op : { 0xe3100001u, 0xe2501001u, 0xe1b010e0u, 0xe1500001u })
		{
			u32 ops[] = {
				0xe2800001,    // add r0, r0, #1
				0xe2800001,    // add r0, r0, #1
				op,            // tst, subs, movs ror #1, cmp
				(cond << 28) | 0x0a000000,
				0xe2822001,    // add r2, r2, #1
				0xe2822004,    // add r2, r2, #4
			};
			PrepareOps(std::size(ops), ops);
			for (int i = 0; i < 16; i++)
			{
				if (i == 8)
					*(u32 *)&aica_ram[0x100c] ^= 0x11000000;    // invert and link
				arm_Reg[0].I = i % 4 == 0 ? 0xffffffffu : i % 4 == 1 ? 0x7fffffffu : i - 2;
				arm_Reg[1].I = i - 8;
				arm_Reg[2].I = 0;
				arm_Reg[RN_PSR_FLAGS].I = (i & 1) ? N_FLAG | C_FLAG : Z_FLAG | V_FLAG;
				arm_Reg[R15_ARM_NEXT].I = i % 3 == 0 ? 0x1008 : 0x1000;
				timing = {};
				timing.now = 440 + 4 * (i & 7);
				timing.lastStep = timing.now - 8;
				timing.previousStep = timing.now - 16;
				RunSample();
				ASSERT_FALSE(HasFatalFailure()) << "iteration " << i << " cond " << cond << " op " << std::hex << op;
			}
		}
}

#endif

// Both engines use the same slot table, so comparing them can't find a mistake
// in it. Check the times themselves.
TEST_F(AicaArmTest, LastAccessTest)
{
	const auto check = [this](u32 op, int start, int end, int last, int before, u32 addr = 0x10000) {
		PrepareOp(op);
		arm_Reg[R15_ARM_NEXT].I = 0x1000;
		arm_Reg[1].I = addr;
		timing = {};
		timing.now = start;
		timing.lastStep = start - 8;
		timing.previousStep = start - 16;
		RunSample();
		EXPECT_EQ(end - 512, timing.now);
		EXPECT_EQ(last - 512, timing.lastStep);
		EXPECT_EQ(before - 512, timing.previousStep);
	};
	check(0xe0800002, 492, 500, 492, 484);	// add
	check(0xe5810000, 484, 500, 492, 484);	// str
	check(0xeafffffe, 476, 500, 492, 484);	// b .
	check(0xe5910000, 480, 500, 496, 488);		// ldr
	check(0xe5910000, 484, 484, 476, 468);	// ldr ends too late
	// A multiply takes one to four internal steps. Interrupts see one
	// more step, of length zero.
	check(0xe0000192, 488, 500, 500, 496, 0xff);	// mul r0, r2, r1
	check(0xe0303192, 484, 500, 500, 496, 0xffff0000);	// mlas r0, r2, r1, r3
	check(0xe0000192, 480, 500, 500, 496, 0x10000);
	check(0xe0000192, 476, 500, 500, 496, 0x1000000);
	check(0xe0000192, 480, 480, 472, 464, 0x1000000);
	check(0xe88101fc, 436, 500, 492, 484);	// stm r1, {r2-r8}
	check(0xe89101fc, 432, 500, 496, 488);		// ldm r1, {r2-r8}
	check(0xe89181fc, 408, 500, 492, 484);	// ldm r1, {r2-r8, pc}
	check(0xe89181fc, 412, 412, 404, 396);	// the second fetch would end too late
	check(0xe5910000, 488, 500, 496, 488, 0x802c00);	// reset register
	writeAicaReg<u16>(0x3408 + 105 * 16, 0x2000);	// DSP takes cycle 484
	check(0xe5910000, 476, 500, 496, 488);
	// A register read need not wait for the DSP to finish using sound RAM.
	check(0xe5910000, 476, 496, 492, 484, 0x802800);
}

// An internal step that ends at the start of a sample delays the next
// access by four cycles if the last memory access was off the 8-cycle grid.
TEST_F(AicaArmTest, WaitAtSampleStartTest)
{
	const auto check = [this](u32 op, int start, bool waits, u32 r1) {
		u32 ops[] = { op, 0xeafffffe };	// b .
		PrepareOps(std::size(ops), ops);
		arm_Reg[R15_ARM_NEXT].I = 0x1000;
		arm_Reg[1].I = r1;
		timing = {};
		timing.now = start;
		timing.lastStep = start - 8;
		timing.previousStep = start - 16;
		RunSample();
		// 20 branches of 24 cycles fit from cycle 0. After a wait the 21st is still too long.
		EXPECT_EQ((waits ? 484 : 480) - 512, timing.now) << std::hex << op;
	};
	check(0xe0000192, -12, true, 0xff);		// mul r0, r2, r1: one step
	check(0xe0000192, -16, false, 0x100);	// two
	check(0xe0000192, -20, true, 0x10000);
	check(0xe0000192, -24, false, 0x1000000);
	check(0xe5910000, -20, true, 0x10000);	// ldr r0, [r1]
	check(0xe5910000, -20, false, 0x802800);	// from a register
	check(0xe5910000, -12, true, 0x802c00);	// from the reset register: one step
}

// Each group accesses one register using six addressing forms. The
// Dreamcast took the same time for all six forms, even when the base
// and the final address were in different register ranges.
TEST_F(AicaArmTest, ShiftedRegisterTiming)
{
	struct Transfer {
		u32 instruction; // r0, [r1, +/- offset]
		u32 base;
		u32 offset;
		int cycles;
	};
	constexpr Transfer transfers[] = {
		{ 0xe5910000, 0x802bfc, 0x004, 12 }, // LDR from reset
		{ 0xe5110000, 0x802c00, 0x400, 20 }, // LDR from main control
		{ 0xe5810000, 0x802bfc, 0x108, 12 }, // STR to interrupt end
		{ 0xe5010000, 0x802d04, 0x460, 16 }, // STR to interrupt clear
	};
	for (const Transfer& transfer : transfers)
	{
		auto check = [&](u32 offsetBits, u32 r2) {
			for (u32 byte : { 0u, 1u << 22 })
			{
				const u32 opcode = transfer.instruction | byte | offsetBits;
				SCOPED_TRACE(::testing::Message() << std::hex << opcode);
				PrepareOp(opcode);
				arm_Reg[R15_ARM_NEXT].I = 0x1000;
				arm_Reg[0].I = 0;
				arm_Reg[1].I = transfer.base;
				arm_Reg[2].I = r2;
				arm_Reg[RN_PSR_FLAGS].I = 0; // RRX shifts in a zero
				timing = {};
				timing.now = 500 - transfer.cycles;
				timing.lastStep = timing.now - 8;
				timing.previousStep = timing.now - 16;
				RunSample();
				EXPECT_EQ(0x1004u, arm_Reg[R15_ARM_NEXT].I);
				EXPECT_EQ(500 - 512, timing.now);
			}
		};
		check(transfer.offset, 0);
		check(0x02000082, transfer.offset / 2); // r2, LSL #1
		check(0x020000a2, transfer.offset * 2); // r2, LSR #1
		check(0x020000c2, transfer.offset * 2); // r2, ASR #1
		check(0x020000e2, transfer.offset * 2); // r2, ROR #1
		check(0x02000062, transfer.offset * 2); // r2, RRX
	}
}

// Taking an interrupt can run well into the next sample if the DSP
// occupies the slots needed to fetch the vector.
TEST_F(AicaArmTest, LateInterruptTest)
{
	PrepareOp(0xeafffffe);
	for (int i = 0; i < 128; i++)
		writeAicaReg<u16>(0x3408 + i * 16, i == 32 ? 0 : 0x2000);
	arm_Reg[R15_ARM_NEXT].I = 0x1000;
	armFiqEnable = true;
	interruptChange(1);
	timing = {};
	timing.now = 492;
	timing.lastStep = 484;
	timing.previousStep = 476;
	timing.sampledFiqEnabled = true;
	RunSample();
	ASSERT_EQ(arm_Reg[R15_ARM_NEXT].I, 0x1cu);
	ASSERT_GT(timing.now, 500);
	RunSample();
}

#if FEAT_AREC != DYNAREC_NONE
// MRS combines the current flags with the interrupt masks and mode.
// MSR can change the masks between reads.
TEST_F(AicaArmTest, ReadStatusTest)
{
	u32 ops[] = {
		0xe10f0000,	// mrs r0, cpsr
		0xe14f1000,	// mrs r1, spsr
		0x010f2000,	// mrseq r2, cpsr
		0xe3530000,	// cmp r3, #0
		0xe10f4000,	// mrs r4, cpsr
		0xe121f005,	// msr cpsr_c, r5
		0xe10f6000,	// mrs r6, cpsr
		0xeafffffe,
	};
	PrepareOps(std::size(ops), ops);
	for (u32 flags = 0; flags < 16; ++flags)
		for (u32 mask = 0; mask < 4; ++mask)
		{
			reset();
			Arm7Enabled = true;
			armFiqEnable = mask & 1;
			armIrqEnable = mask & 2;
			arm_Reg[RN_PSR_FLAGS].I = flags << 28;
			arm_Reg[RN_CPSR].I = (flags & 1) ? 0x40 : 0;
			arm_Reg[RN_SPSR].I = 0x12345673;
			arm_Reg[3].I = flags;
			arm_Reg[5].I = 0x13 | (mask << 6);
			arm_Reg[R15_ARM_NEXT].I = 0x1000;
			timing.now = 8;
			RunSample();
			ASSERT_FALSE(HasFatalFailure());
		}
}

#endif

TEST_F(AicaArmTest, InstructionTimeTest)
{
	// cycles per round of a loop with this instruction in it
	const auto measure = [this](u32 op) {
		u32 ops[] = { op, 0xe28cc001, 0xeafffffc };		// add r12, r12, #1; b 0x1000
		auto countRounds = [&] {
			PrepareOps(std::size(ops), ops);
			arm_Reg[R15_ARM_NEXT].I = 0x1000;
			arm_Reg[1].I = 0x10000;
			arm_Reg[12].I = 0;
			timing = {};
			run(1000);
			return arm_Reg[12].I;
		};
#if FEAT_AREC != DYNAREC_NONE
		useRecompiler = false;
#endif
		const u32 rounds = countRounds();
#if FEAT_AREC != DYNAREC_NONE
		useRecompiler = true;
		EXPECT_EQ(rounds, countRounds());
#endif
		return (512000 + rounds / 2) / rounds - 32;
	};
	EXPECT_EQ(8, measure(0xe0800002));	// add r0, r0, r2
	EXPECT_EQ(12, measure(0xe0800312));	// add r0, r0, r2, lsl r3
	EXPECT_EQ(20, measure(0xe5910000));	// ldr r0, [r1]
	EXPECT_EQ(16, measure(0xe5810000));	// str r0, [r1]
	EXPECT_EQ(24, measure(0xe1010092));	// swp r0, r2, [r1]
	EXPECT_EQ(8, measure(0xe10f0000));	// mrs r0, cpsr
	EXPECT_EQ(44, measure(0xe891001d));	// ldmia r1, {r0, r2-r4}
	EXPECT_EQ(40, measure(0xe881001d));	// stmia r1, {r0, r2-r4}
	arm_Reg[2].I = 5;
	EXPECT_EQ(12, measure(0xe0000291));	// mul r0, r1, r2
	arm_Reg[2].I = 0x12345678;
	EXPECT_EQ(24, measure(0xe0000291));
}

// What a Dreamcast does. The status saved for the current mode is 0x500000d3.
TEST_F(AicaArmTest, HardwareTest)
{
	constexpr u32 C = 1 << 29;
	constexpr u32 Z = 1 << 30;
	constexpr u32 N = 1u << 31;
	constexpr u32 NZCV = 0xf0000000;
	constexpr u32 DATA = 0x3010;
	constexpr u32 PC = 0x1000;
	const struct {
		u32 op;
		u32 flags;
		int reg;		// this register or, if -1, the memory at address
		u32 address;
		u32 value;
		u32 newFlags;
	} tests[] = {
		{ 0xe581f000, 0, -1, DATA, PC + 12, 0 },			// str pc, [r1]
		{ 0xe5c1f000, 0, -1, DATA, 0x100 | ((PC + 12) & 0xff), 0 },	// strb pc, [r1]
		{ 0xe8818000, 0, -1, DATA, PC + 12, 0 },			// stmia r1, {pc}
		{ 0xe5a11004, 0, -1, DATA + 4, DATA, 0 },			// str r1, [r1, #4]!
		{ 0xe5a11004, 0, 1, 0, DATA + 4, 0 },
		{ 0xe7a11003, 0, -1, DATA + 4, DATA, 0 },			// str r1, [r1, r3]!
		{ 0xe4811004, 0, -1, DATA, DATA, 0 },				// str r1, [r1], #4
		{ 0xe5b11004, 0, 1, 0, 0xa6b7c8d5, 0 },				// ldr r1, [r1, #4]!
		{ 0xe8a10003, 0, -1, DATA + 4, DATA + 8, 0 },			// stmia r1!, {r0, r1}
		{ 0xe1b03274, 0, 3, 0, 0x12345678, 0 },				// movs r3, r4, ror r2
		{ 0xe1b03274, NZCV, 3, 0, 0x12345678, NZCV & ~(N | Z) },
		{ 0xe1b03270, 0, 3, 0, 0x80000001, N },				// movs r3, r0, ror r2
		{ 0xe1b03570, 0, 3, 0, 0x80000001, N | C },			// movs r3, r0, ror r5
		{ 0xe1b03770, 0, 3, 0, 0xc0000000, N | C },			// movs r3, r0, ror r7
		{ 0xe1d130b0, 0, 3, 0, 0x0e, 0 },				// ldrh r3, [r1]: swpb r3, r0, [r1]
		{ 0xe1d130b0, 0, -1, DATA, 0x101, 0 },
		{ 0xe19130b2, 0, 3, 0, 0x10e, 0 },				// ldrh r3, [r1, r2]: swp r3, r2, [r1]
		{ 0xe19130b2, 0, -1, DATA, 0, 0 },
		{ 0xe0834590, 0, 3, 0, 0, 0 },					// umull r4, r3, r0, r5
		{ 0xe0834590, 0, 4, 0, 0x12345678, 0 },
		{ 0xe0434590, 0, 3, 0, 0, 0 },
		{ 0xe351f000, 0, 1, 0, DATA, 0x50000000 },			// cmpp r1, #0
		{ 0xe331f000, NZCV, 1, 0, DATA, 0x50000000 },			// teqp r1, #0
		{ 0xe311f000, 0, 1, 0, DATA, 0x50000000 },			// tstp r1, #0
		{ 0xe371f000, 0, 1, 0, DATA, 0x50000000 },			// cmnp r1, #0
		{ 0xe151f001, 0, 1, 0, DATA, 0x50000000 },			// cmpp r1, r1
		{ 0xe25ff004, NZCV, 1, 0, DATA, 0x50000000 },			// subs pc, pc, #4
		{ 0xe10f3000, NZCV, 3, 0, 0xf00000d3, NZCV },			// mrs r3, cpsr
	};
	const u32 regs[] = { 0x80000001, DATA, 0, 4, 0x12345678, 32, DATA + 3, 33 };
	for (const auto& test : tests)
	{
		reset();
		Arm7Enabled = true;
		PrepareOp(test.op);
		for (size_t i = 0; i < std::size(regs); i++)
			arm_Reg[i].I = regs[i];
		arm_Reg[RN_SPSR].I = 0x500000d3;
		arm_Reg[RN_PSR_FLAGS].I = test.flags;
		*(u32 *)&aica_ram[DATA] = 0x10e;
		*(u32 *)&aica_ram[DATA + 4] = 0xa6b7c8d5;
		arm_Reg[R15_ARM_NEXT].I = PC;
		timing = {};
		timing.now = 8;
		RunSample();
		const u32 value = test.reg >= 0 ? arm_Reg[test.reg].I : *(u32 *)&aica_ram[test.address];
		EXPECT_EQ(test.value, value) << std::hex << test.op;
		EXPECT_EQ(PC + 4, arm_Reg[R15_ARM_NEXT].I) << std::hex << test.op;	// endless loop
		EXPECT_EQ(test.newFlags, arm_Reg[RN_PSR_FLAGS].I & NZCV_MASK) << std::hex << test.op;
	}
}

// The cache must give the answers of the reference
TEST_F(AicaArmTest, CachedAccessEndTest)
{
	std::mt19937_64 random(1);
	for (int i = 0; i < 2000; i++)
	{
		// From almost free to almost full
		for (u64& busy : busySlots)
		{
			busy = random();
			if (i % 4 == 0)
				busy &= random() & random();
			else if (i % 4 == 1)
				busy |= random() | random();
		}
		if (i < 2)
			busySlots[0] = busySlots[1] = i == 0 ? 0 : ~0ull;
		const u32 *cached = cachedAccessEnds();
		for (int start = slotToCycle(0); start <= LAST_INSTRUCTION_CYCLE; start += CYCLES_PER_SLOT)
		{
			int end = start;
			for (int count = 1; count <= 4; count++)
			{
				end = findAccessEnd(end);
				// After the end of the sample, the cache only says that it is late
				ASSERT_EQ(std::min(end, CYCLES_PER_SAMPLE), std::min(cachedAccessEnd(cached, start, count), CYCLES_PER_SAMPLE))
					<< "pattern " << i << " start " << start << " count " << count;
			}
		}
	}
	updateBusySlots();
}

#if FEAT_AREC != DYNAREC_NONE
// Compare both engines after each sample of a random program.
TEST_F(AicaArmTest, RandomProgramTest)
{
	u32 seed = 1;
	const auto random = [&seed]() {
		seed ^= seed << 13;
		seed ^= seed >> 17;
		seed ^= seed << 5;
		return seed;
	};
	constexpr u32 CODE = 0x1000;
	constexpr int LENGTH = 64;
	for (int program = 0; program < 500; program++)
	{
		// DSP steps that read memory delay the processor
		const u32 density = random() % 5;
		for (u32 i = 0; i < 128; i++)
			writeAicaReg<u16>(0x3400 + i * 16 + 8, density != 0 && random() % 4 < density - 1 ? 0x2000 : 0);
		for (u32 i = 0; i < 0x20000; i += 4)
			*(u32 *)&aica_ram[i] = 0xeafffffe;
		for (int i = 0; i < LENGTH; i++)
		{
			u32 op = random();
			if (random() % 4 != 0)
				op = (op & 0x0fffffff) | 0xe0000000;
			switch (random() % 8)
			{
			case 0:		// multiplication
				op = (op & 0xf03fff0f) | 0x90;
				break;
			case 1:		// short branch
				op = (op & 0xf1000000) | 0x0a000000 | ((random() % LENGTH - i - 2) & 0xffffff);
				break;
			case 2:		// loads and stores
			case 3:
				op = (op & 0xf3f0f0ff) | 0x04000000 | ((random() % 5) << 16);
				if (random() & 1)
					op |= 1 << 24;
				break;
			case 4:		// block transfers
				op = (op & 0xf1b0ffff) | 0x08000000 | ((random() % 5) << 16);
				if (random() % 4)
					op &= ~0xf000;
				break;
			case 5:
				break;
			default:	// data processing
				op &= 0xf3ffffff;
				if (random() % 16)
					op &= ~0x8000;		// not to the PC
				break;
			}
			*(u32 *)&aica_ram[CODE + i * 4] = op;
		}
		reset();
		Arm7Enabled = true;
		for (int i = 0; i < 15; i++)
			arm_Reg[i].I = i < 5 ? 0x8000 + random() % 0x4000 : random() >> (random() % 32);
		if (random() % 4 == 0)
			arm_Reg[4].I = 0x802d00;	// interrupt registers
		if (random() % 8 == 0)
			arm_Reg[3].I = CODE + (random() % LENGTH) * 4;	// changes the program
		if (random() % 16 == 0)
			arm_Reg[2].I = ARAM_SIZE - random() % 64;
		arm_Reg[RN_PSR_FLAGS].I = random() & NZCV_MASK;
		arm_Reg[R15_ARM_NEXT].I = CODE;
		armFiqEnable = random() & 1;
		for (int sample = 0; sample < 8; sample++)
		{
			if (random() % 3 == 0)
				interruptChange(random() % 8);
			RunSample();
			ASSERT_FALSE(HasFatalFailure()) << "program " << program << " sample " << sample;
		}
	}
}
#endif
}
