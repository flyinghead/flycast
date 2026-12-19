/*
	Copyright 2021 flyinghead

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
#include "hw/sh4/dyna/idle_poll.h"
#include "emulator.h"
#include "hw/sh4/sh4_mem.h"

class Sh4InterpreterTest : public Sh4OpTest {
protected:
	void SetUp() override
	{
        emu.init(DC_PLATFORM_DREAMCAST);
		ctx = &p_sh4rcb->cntx;
		sh4 = Get_Sh4Interpreter();
		sh4->Init();
	}

	void TearDown() override {
		emu.term();
	}
	void PrepareOp(u16 op, u16 op2 = 0, u16 op3 = 0) override
	{
		ctx->pc = START_PC;
		addrspace::write16(ctx->pc, op);
		if (op2 != 0)
			addrspace::write16(ctx->pc + 2, op2);
		if (op3 != 0)
			addrspace::write16(ctx->pc + 4, op3);
	}
	void RunOp(int numOp = 1) override
	{
		ctx->pc = START_PC;
		for (int i = 0; i < numOp; i++)
			sh4->Step();
	}
};

TEST_F(Sh4InterpreterTest, MovRmRnTest)
{
	Sh4OpTest::MovRmRnTest();
}
TEST_F(Sh4InterpreterTest, MovImmRnTest)
{
	Sh4OpTest::MovImmRnTest();
}
TEST_F(Sh4InterpreterTest, MovMiscTest)
{
	Sh4OpTest::MovMiscTest();
}
TEST_F(Sh4InterpreterTest, LoadTest)
{
	Sh4OpTest::LoadTest();
}
TEST_F(Sh4InterpreterTest, LoadTest2)
{
	Sh4OpTest::LoadTest2();
}
TEST_F(Sh4InterpreterTest, StoreTest)
{
	Sh4OpTest::StoreTest();
}
TEST_F(Sh4InterpreterTest, StoreTest2)
{
	Sh4OpTest::StoreTest2();
}
TEST_F(Sh4InterpreterTest, ArithmeticTest)
{
	Sh4OpTest::ArithmeticTest();
}
TEST_F(Sh4InterpreterTest, MulDivTest)
{
	Sh4OpTest::MulDivTest();
}
TEST_F(Sh4InterpreterTest, CmpTest)
{
	Sh4OpTest::CmpTest();
}
TEST_F(Sh4InterpreterTest, StatusRegTest)
{
	Sh4OpTest::StatusRegTest();
}
TEST_F(Sh4InterpreterTest, FloatingPointTest)
{
	Sh4OpTest::FloatingPointTest();
}
TEST_F(Sh4InterpreterTest, DoubleFloatingPointTest)
{
	Sh4OpTest::DoubleFloatingPointTest();
}
TEST_F(Sh4InterpreterTest, MacLTest)
{
	Sh4OpTest::MacLTest();
}
TEST_F(Sh4InterpreterTest, MacWTest)
{
	Sh4OpTest::MacWTest();
}

TEST_F(Sh4InterpreterTest, StableRamPoll)
{
	ctx->pc = 0x8c001000;
	ctx->r[1] = 0x8c002000;
	ctx->r[2] = 0;
	ctx->sr.T = 1;
	addrspace::write32(ctx->r[1], 0);
	addrspace::write16(ctx->pc, 0x6212);
	addrspace::write16(ctx->pc + 2, 0x2228);
	addrspace::write16(ctx->pc + 4, 0x89fc);
	EXPECT_TRUE(sh4::stablePoll(*ctx));
	addrspace::write32(ctx->r[1], 1);
	EXPECT_FALSE(sh4::stablePoll(*ctx));
	ctx->r[2] = 1;
	EXPECT_FALSE(sh4::stablePoll(*ctx));
	ctx->sr.T = 0;
	addrspace::write16(ctx->pc + 4, 0x8bfc);
	EXPECT_TRUE(sh4::stablePoll(*ctx));
	addrspace::write16(ctx->pc + 4, 0x8ffc); // BF/S has a delay slot
	EXPECT_FALSE(sh4::stablePoll(*ctx));
	addrspace::write16(ctx->pc + 4, 0x8bfc);
	ctx->r[1] = 0xa05f0000;
	EXPECT_FALSE(sh4::stablePoll(*ctx));
}

TEST_F(Sh4InterpreterTest, PollConditionsAndTimeout)
{
	const u32 pc = ctx->pc = 0x8c001000;
	const u32 stack = 0x8c002000;
	ctx->r[1] = stack;
	ctx->r[2] = 0xffffffff;
	ctx->r[3] = 1;
	addrspace::write32(stack, ctx->r[2]);
	addrspace::write16(pc, 0x6212);
	addrspace::write16(pc + 4, 0x89fc);
	ctx->sr.T = 1;
	for (u16 op : {0x3232, 0x3236, 0x3233, 0x3237})
	{
		addrspace::write16(pc + 2, op);
		EXPECT_EQ((op & 1) == 0, sh4::stablePoll(*ctx));
	}
	addrspace::write32(stack, stack + 8);
	addrspace::write32(stack + 4, stack + 12);
	addrspace::write32(stack + 12, ctx->r[14]);
	addrspace::write32(stack + 8, 4);
	u32 carry = 0;
	EXPECT_TRUE(sh4::poll::decrementTimeout(stack, SH4_TIMESLICE / 2, carry));
	EXPECT_FALSE(sh4::poll::decrementTimeout(stack, SH4_TIMESLICE / 2, carry));
	EXPECT_EQ(2u, addrspace::read32(stack + 8));
	EXPECT_FALSE(sh4::poll::decrementTimeout(0x8cfffffc, 8, carry));
	sh4::poll::Wait2 wait{stack + 16, stack + 20, stack + 24, stack + 28};
	for (u32 p : {wait.a, wait.b, wait.c, wait.d})
		addrspace::write32(p, 1);
	EXPECT_TRUE(sh4::poll::wait2Spins(wait));
	addrspace::write32(wait.c, 4);
	EXPECT_FALSE(sh4::poll::wait2Spins(wait));
}
