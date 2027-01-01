#include "gtest/gtest.h"
#include "types.h"
#include "hw/sh4/modules/modules.h"
#include "hw/sh4/sh4_mmr.h"
#include "emulator.h"

class SciTest : public ::testing::Test {
	void SetUp() override {
		emu.init(DC_PLATFORM_DREAMCAST);
	}
	void TearDown() override {
		emu.term();
	}

protected:
	static constexpr u8 TDRE = 0x80;
	static constexpr u8 RDRF = 0x40;
	static constexpr u8 ORER = 0x20;
	static constexpr u8 TEND = 0x04;

	u8 status() {
		return sci.read<u8>(SCI_SCSSR1_addr);
	}
	void clear(u8 flags) {
		sci.write<u8>(SCI_SCSSR1_addr, status() & ~flags);
	}
	void setup(u8 mode, u8 control) {
		sci.write<u8>(SCI_SCSMR1_addr, mode);
		sci.write<u8>(SCI_SCSCR1_addr, control);
	}
	void send(u8 data) {
		sci.write<u8>(SCI_SCTDR1_addr, data);
		clear(TDRE);
	}
};

TEST_F(SciTest, init)
{
	ASSERT_EQ(0, sci.read<u8>(SCI_SCSMR1_addr));
	ASSERT_EQ(0xff, sci.read<u8>(SCI_SCBRR1_addr));
	ASSERT_EQ(0, sci.read<u8>(SCI_SCSCR1_addr));
	ASSERT_EQ(0xff, sci.read<u8>(SCI_SCTDR1_addr));
	ASSERT_EQ(TDRE | TEND, status());
}

// SPI as used by KallistiOS to look for an SD card: a byte is received for each one sent
TEST_F(SciTest, synchronous)
{
	setup(0x80, 0x30);
	for (int i = 0; i < 3; i++)
	{
		send(0x40);
		ASSERT_EQ(TDRE | RDRF | TEND, status());
		ASSERT_EQ(0xff, sci.read<u8>(SCI_SCRDR1_addr));
		clear(RDRF);
		ASSERT_EQ(TDRE | TEND, status());
	}
}

TEST_F(SciTest, overrun)
{
	setup(0x80, 0x30);
	send(1);
	send(2);
	ASSERT_EQ(TDRE | RDRF | ORER | TEND, status());
	// suspended until the error is cleared
	send(3);
	ASSERT_EQ(0, status() & TDRE);
	clear(RDRF);
	ASSERT_EQ(0, status() & (TDRE | RDRF));
	clear(ORER);
	ASSERT_EQ(TDRE | RDRF | TEND, status());
}

TEST_F(SciTest, transmitOnly)
{
	setup(0x80, 0x20);
	send(0x55);
	ASSERT_EQ(TDRE | TEND, status());
}

TEST_F(SciTest, asynchronous)
{
	setup(0, 0x30);
	send(0x55);
	// nothing is received
	ASSERT_EQ(TDRE | TEND, status());
}

TEST_F(SciTest, flags)
{
	// can't be set by software
	sci.write<u8>(SCI_SCSSR1_addr, 0xff);
	ASSERT_EQ(TDRE | TEND | 1, status());
	// TDRE and TEND are always set when the transmitter is disabled
	sci.write<u8>(SCI_SCSSR1_addr, 0);
	ASSERT_EQ(TDRE | TEND, status());
}
