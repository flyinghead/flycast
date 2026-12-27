/*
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
#include "gtest/gtest.h"
#include "emulator.h"
#include "hw/aica/aica.h"
#include "hw/aica/aica_if.h"
#include "hw/aica/dsp.h"
#include "hw/arm7/arm7.h"
#include "hw/arm7/arm_mem.h"
#include "serialize.h"

namespace aica
{

class AicaStateTest : public ::testing::Test
{
protected:
	void SetUp() override {
		emu.init(DC_PLATFORM_DREAMCAST);
	}

	void TearDown() override {
		emu.term();
	}

	static std::vector<u8> save(bool rollback = false)
	{
		Serializer size(nullptr, std::numeric_limits<size_t>::max(), rollback);
		aica::serialize(size);
		std::vector<u8> data(size.size());
		Serializer ser(data.data(), data.size(), rollback);
		aica::serialize(ser);
		return data;
	}

	static void load(const std::vector<u8>& data, bool rollback = false)
	{
		Deserializer deser(data.data(), data.size(), rollback);
		aica::deserialize(deser);
		ASSERT_EQ(data.size(), deser.size());
	}
};

TEST_F(AicaStateTest, FilterAttack)
{
	for (int i = 0; i < 1024; i++)
		reinterpret_cast<s16 *>(&aica_ram[0])[i] = ((i % 32) - 16) * 900;
	writeAicaReg<u8>(0x280d, 0x40);	// filter envelope, channel 0
	writeAicaReg<u16>(0x0c, 1024);
	writeAicaReg<u16>(0x10, 31);
	writeAicaReg<u16>(0x14, 15 << 10);
	writeAicaReg<u16>(0x20, 15 << 4);	// send to DSP input 0 at full level
	writeAicaReg<u16>(0x28, 4);
	writeAicaReg<u16>(0x2c, 0x1200);
	writeAicaReg<u16>(0x30, 0x1e00);
	writeAicaReg<u16>(0x40, 24 << 8);
	writeAicaReg<u16>(0, 0xc200);	// looping PCM16
	arm::run(201);
	const u32 level = readAicaReg<u16>(0x2810) & 0x1fff;
	ASSERT_GT(level, 0x1200u);
	ASSERT_LT(level, 0x1e00u);
	// Changing key rate scaling after programming the filter must have the
	// same effect before and after reconstructing its rates on load.
	writeAicaReg<u8>(0x15, 10 << 2);
	const auto state = save();
	auto mix = [] {
		std::vector<s32> samples;
		for (int i = 0; i < 1024; i++)
		{
			timeStep();
			samples.push_back(dsp::state.MIXS[0]);
		}
		return samples;
	};
	const auto expected = mix();
	ASSERT_NE(expected, std::vector<s32>(expected.size()));
	load(state);
	EXPECT_TRUE(state == save());	// includes the filter history and fractional remainder
	EXPECT_EQ(expected, mix());
}

TEST_F(AicaStateTest, ReleaseAfterEndOfSound)
{
	writeAicaReg<u16>(0x0c, 16);
	writeAicaReg<u16>(0x10, 31);
	writeAicaReg<u16>(0x14, 31);
	writeAicaReg<u16>(0, 0xc000);	// one shot
	arm::run(100);
	ASSERT_EQ(0, readAicaReg<u16>(0x2814));
	writeAicaReg<u16>(0, 0x8000);	// key off after the last sample
	arm::run(5);
	const u32 level = readAicaReg<u16>(0x2810);
	ASSERT_EQ(3u, (level >> 13) & 3);
	ASSERT_LT(level & 0x1fff, 0x3c0u);
	const auto state = save();
	arm::run(100);
	const u32 expected = readAicaReg<u16>(0x2810);
	ASSERT_GT(expected & 0x1fff, level & 0x1fff);
	load(state);
	arm::run(100);
	EXPECT_EQ(expected, readAicaReg<u16>(0x2810));
}

TEST_F(AicaStateTest, LoopStartAlreadyPassed)
{
	writeAicaReg<u16>(0x0c, 1024);
	writeAicaReg<u16>(0x10, 31);
	writeAicaReg<u16>(0, 0xc200);
	arm::run(128);
	ASSERT_EQ(127, readAicaReg<u16>(0x2814));
	// Changing the loop points can't undo the crossing of the original start.
	writeAicaReg<u16>(0x08, 256);
	writeAicaReg<u16>(0x0c, 128);
	const auto state = save();
	timeStep();
	ASSERT_EQ(256, readAicaReg<u16>(0x2814));
	load(state);
	timeStep();
	EXPECT_EQ(256, readAicaReg<u16>(0x2814));
}

TEST_F(AicaStateTest, LegacyLoadIgnoresPreviousActivity)
{
	// A zero-filled V63 rollback payload has no queued MIDI or active voices.
	// Load the same bytes on either side of a change in envelope phase.
	std::vector<u8> data(65536);
	Serializer header(data.data(), data.size(), true);
	const auto version = Deserializer::V63;
	memcpy(data.data(), &version, sizeof(version));
	auto restore = [&] {
		Deserializer deser(data.data(), data.size(), true);
		aica::deserialize(deser);
		return save(true);
	};
	const auto expected = restore();
	arm::run(31);
	arm::interruptChange(2);
	ASSERT_EQ(2, arm::readReg<u8>(REG_L));
	writeAicaReg<u8>(0x280c, 1);
	dsp::state.MEMVAL[1] = 1;
	dsp::state.MEMVAL[3] = 2;
	writeAicaReg<u16>(0, 0xc200);
	EXPECT_TRUE(expected == restore());
}

TEST_F(AicaStateTest, SampleBoundary)
{
	// No stores to sound RAM here. Rollback normally restores it separately.
	const u32 code[] = { 0xe2800001, 0xeafffffd };	// add r0, r0, #1 / b back
	memcpy(&aica_ram[0x1000], code, sizeof(code));
	arm::arm_Reg[arm::R15_ARM_NEXT].I = 0x1000;
	arm::Arm7Enabled = true;
	for (int i = 0; i < 3; i++)
		writeAicaReg<u8>(0x280c, i);
	arm::run(7);
	arm::interruptChange(2);
	ASSERT_EQ(2, arm::readReg<u8>(REG_L));
	arm::interruptChange(4);
	writeAicaReg<u16>(0x0c, 256);
	writeAicaReg<u16>(0x10, 24);
	writeAicaReg<u16>(0, 0xc200);	// key on is due at the next sample
	const auto state = save();
	const auto rollback = save(true);
	const u32 count = arm::arm_Reg[0].I;
	arm::run(19);
	ASSERT_GT(arm::arm_Reg[0].I, count);
	const auto expected = save();
	ASSERT_NE(0, readAicaReg<u16>(0x2814));

	for (bool rewind : { false, true })
	{
		arm::reset();
		load(rewind ? rollback : state, rewind);
		EXPECT_TRUE(state == save());
		arm::run(19);
		EXPECT_TRUE(expected == save());
	}
}

// Reads at steps 125 and 127 can be consumed in the next sample.
TEST_F(AicaStateTest, PendingDspReads)
{
	writeAicaReg<u16>(0x3400 + 1 * 16 + 4, 0x40);	// IWT to MEMS[0]
	writeAicaReg<u16>(0x3400 + 3 * 16 + 4, 0x42);	// IWT to MEMS[1]
	writeAicaReg<u16>(0x3400 + 125 * 16 + 8, 0xa000);	// MRD from table
	writeAicaReg<u16>(0x3400 + 125 * 16 + 12, 0x80);	// next word
	writeAicaReg<u16>(0x3400 + 127 * 16 + 8, 0xa000);
	u16 *ram = reinterpret_cast<u16 *>(&aica_ram[0]);
	ram[0] = 0x1234;
	ram[1] = 0x4321;
	dsp::step();
	// The values in RAM are already different when we save.
	ram[0] = 0x2345;
	ram[1] = 0x5432;
	const auto state = save();
	const auto rollback = save(true);
	dsp::step();
	ASSERT_EQ(dsp::UNPACK(0x1234), dsp::state.MEMS[0]);
	ASSERT_EQ(dsp::UNPACK(0x4321), dsp::state.MEMS[1]);
	const auto expected = save();
	for (bool rewind : { false, true })
	{
		load(rewind ? rollback : state, rewind);
		dsp::step();
		EXPECT_TRUE(expected == save());
	}
}

TEST_F(AicaStateTest, RollbackDspProgram)
{
	constexpr u32 read = 0x3400 + 127 * 16 + 8;
	writeAicaReg<u16>(read, 0xa000);	// MRD from table
	writeAicaReg<u16>(0x3400 + 16 + 4, 0x40);	// IWT to MEMS[0]
	auto ram = reinterpret_cast<u16 *>(&aica_ram[0]);
	ram[0] = 0x1234;
	ram[1024] = 0x4321;
	dsp::step();
	ram[0] = 0x3456;
	const auto state = save(true);
	dsp::step();
	dsp::step();
	const auto expected = save(true);

	// First change the program, then only the ring buffer address.
	for (bool changeProgram : { true, false })
	{
		if (changeProgram)
			writeAicaReg<u16>(read, 0);
		else
			writeAicaReg<u16>(0x2804, 1);
		dsp::step();
		load(state, true);
		dsp::step();
		dsp::step();
		EXPECT_TRUE(expected == save(true));
	}
}

} // namespace aica
