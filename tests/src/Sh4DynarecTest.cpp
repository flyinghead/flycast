/*
	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "sh4_ops.h"

#if FEAT_SHREC != DYNAREC_NONE
#include "cfg/option.h"
#include "emulator.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "oslib/oslib.h"
#include <cfenv>

class Sh4DynarecTest : public Sh4OpTest {
protected:
	void SetUp() override
	{
		fegetenv(&hostFpEnv);
		config::DynarecEnabled.override(true);
		emu.init(DC_PLATFORM_DREAMCAST);
		ctx = &p_sh4rcb->cntx;
		sh4 = emu.getSh4Executor();
		// The block table is populated by the fault handler
		os_InstallFaultHandler();
		schedId = sh4_sched_register(0, stopCpu, ctx);
	}
	void TearDown() override
	{
		sh4_sched_unregister(schedId);
		os_UninstallFaultHandler();
		emu.term();
		config::DynarecEnabled.reset();
		// The recompiler changes the host rounding mode
		fesetenv(&hostFpEnv);
	}
	void PrepareOp(u16 op, u16 op2 = 0, u16 op3 = 0) override
	{
		ops[0] = op;
		ops[1] = op2;
		ops[2] = op3;
	}
	void RunOp(int numOp = 1) override
	{
		u32 pc = START_PC;
		for (int i = 0; i < numOp; i++, pc += 2)
			addrspace::write16(pc, ops[i]);
		// Then loop until the end of the time slice
		addrspace::write16(pc, 0xaffe);		// bra self
		addrspace::write16(pc + 2, 0x0009);	// nop

		ctx->pc = START_PC;
		ctx->cycle_counter = SH4_TIMESLICE;
		sh4->ResetCache();
		sh4_sched_request(schedId, 1);
		sh4->Start();
		sh4->Run();
	}

private:
	static int stopCpu(int tag, int cycles, int jitter, void *arg)
	{
		((Sh4Context *)arg)->CpuRunning = 0;
		return 0;
	}

	u16 ops[3] {};
	int schedId = -1;
	fenv_t hostFpEnv;
};

// Linked machines must get the same result, with or without a fused multiply-add
TEST_F(Sh4DynarecTest, FmacNetplayTest)
{
	for (auto option : { &config::GGPOEnable, &config::NetworkEnable })
	{
		option->override(true);
		ClearRegs();
		fr(0) = fr(5) = 1.f + 0x1p-12f;
		fr(4) = -(1.f + 0x1p-11f);
		PrepareOp(0xF45E);	// fmac fr0, fr5, fr4
		RunOp();
		option->reset();
		ASSERT_EQ(fr(4), 0.f);	// fused: 0x1p-24
	}
}

TEST_F(Sh4DynarecTest, MovRmRnTest)
{
	Sh4OpTest::MovRmRnTest();
}
TEST_F(Sh4DynarecTest, MovImmRnTest)
{
	Sh4OpTest::MovImmRnTest();
}
TEST_F(Sh4DynarecTest, MovMiscTest)
{
	Sh4OpTest::MovMiscTest();
}
TEST_F(Sh4DynarecTest, LoadTest)
{
	Sh4OpTest::LoadTest();
}
TEST_F(Sh4DynarecTest, LoadTest2)
{
	Sh4OpTest::LoadTest2();
}
TEST_F(Sh4DynarecTest, StoreTest)
{
	Sh4OpTest::StoreTest();
}
TEST_F(Sh4DynarecTest, StoreTest2)
{
	Sh4OpTest::StoreTest2();
}
TEST_F(Sh4DynarecTest, ArithmeticTest)
{
	Sh4OpTest::ArithmeticTest();
}
TEST_F(Sh4DynarecTest, MulDivTest)
{
	Sh4OpTest::MulDivTest();
}
TEST_F(Sh4DynarecTest, CmpTest)
{
	Sh4OpTest::CmpTest();
}
TEST_F(Sh4DynarecTest, StatusRegTest)
{
	Sh4OpTest::StatusRegTest();
}
TEST_F(Sh4DynarecTest, FloatingPointTest)
{
	Sh4OpTest::FloatingPointTest();
}
TEST_F(Sh4DynarecTest, RoundingModeTest)
{
	Sh4OpTest::RoundingModeTest();
}
TEST_F(Sh4DynarecTest, DoubleFloatingPointTest)
{
	Sh4OpTest::DoubleFloatingPointTest();
}
TEST_F(Sh4DynarecTest, MacLTest)
{
	Sh4OpTest::MacLTest();
}
TEST_F(Sh4DynarecTest, MacWTest)
{
	Sh4OpTest::MacWTest();
}

#endif // FEAT_SHREC != DYNAREC_NONE
