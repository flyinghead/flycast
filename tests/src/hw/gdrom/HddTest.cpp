#include "gtest/gtest.h"
#include "types.h"
#include "cfg/option.h"
#include "emulator.h"
#include "hw/gdrom/gdrom_if.h"
#include "hw/gdrom/gdromv3.h"
#include "hw/holly/holly_intc.h"
#include "hw/holly/sb.h"
#include "hw/mem/addrspace.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "serialize.h"
#include <cstdio>
#include <filesystem>
#include <vector>

class HddTest : public ::testing::Test
{
protected:
	static constexpr u32 SECTORS = 4096;
	static constexpr u32 BUFFER = 0x0c100000;

	void SetUp() override
	{
		path = (std::filesystem::temp_directory_path() / "flycast_hdd_test.img").string();
		std::vector<u16> data(SECTORS * 256);
		for (size_t i = 0; i < data.size(); i++)
			data[i] = pattern(i / 256, i % 256);
		FILE *f = std::fopen(path.c_str(), "wb");
		ASSERT_NE(nullptr, f);
		ASSERT_EQ(data.size(), std::fwrite(data.data(), 2, data.size(), f));
		std::fclose(f);
		config::HardDiskPath.override(path);
		emu.init(DC_PLATFORM_DREAMCAST);
		select(0xf0);
	}

	void TearDown() override
	{
		emu.term();
		config::HardDiskPath.override("");
		std::filesystem::remove(path);
	}

	static u16 pattern(u32 sector, u32 word) {
		return sector * 257 + word * 3;
	}
	u16 imageWord(u32 sector, u32 word)
	{
		u16 v = 0;
		FILE *f = std::fopen(path.c_str(), "rb");
		std::fseek(f, sector * 512 + word * 2, SEEK_SET);
		EXPECT_EQ(1u, std::fread(&v, 2, 1, f));
		std::fclose(f);
		return v;
	}

	void select(u8 device) {
		WriteMem_gdrom(GD_DRVSEL, device, 1);
	}
	u8 status() {
		return ReadMem_gdrom(GD_ALTSTAT_Read, 1);
	}
	bool interrupt() {
		return (SB_ISTEXT & 1) != 0;
	}
	bool dmaInterrupt() {
		return (SB_ISTNRM & (1 << 14)) != 0;
	}
	void command(u8 cmd, u32 lba, u8 count)
	{
		select(0xf0 | (lba >> 24));
		WriteMem_gdrom(GD_SECTCNT_Write, count, 1);
		WriteMem_gdrom(GD_SECTNUM, lba & 0xff, 1);
		WriteMem_gdrom(GD_BYCTLLO, (lba >> 8) & 0xff, 1);
		WriteMem_gdrom(GD_BYCTLHI, (lba >> 16) & 0xff, 1);
		WriteMem_gdrom(GD_COMMAND_Write, cmd, 1);
	}
	void commandExt(u8 cmd, u64 lba, u16 count)
	{
		for (int shift = 24; shift >= 0; shift -= 24)
		{
			WriteMem_gdrom(GD_SECTCNT_Write, (count >> (shift / 3)) & 0xff, 1);
			WriteMem_gdrom(GD_SECTNUM, (lba >> shift) & 0xff, 1);
			WriteMem_gdrom(GD_BYCTLLO, (lba >> (shift + 8)) & 0xff, 1);
			WriteMem_gdrom(GD_BYCTLHI, (lba >> (shift + 16)) & 0xff, 1);
		}
		WriteMem_gdrom(GD_COMMAND_Write, cmd, 1);
	}
	void startDma(u32 length, bool toMemory = true, u32 address = BUFFER)
	{
		sb_WriteMem(SB_GDSTAR_addr, address);
		sb_WriteMem(SB_GDLEN_addr, length);
		sb_WriteMem(SB_GDDIR_addr, toMemory);
		sb_WriteMem(SB_GDEN_addr, 1);
		sb_WriteMem(SB_GDST_addr, 1);
	}
	void run(int ms = 20)
	{
		for (int i = 0; i < ms * 100; i++)
		{
			constexpr int ticks = SH4_MAIN_CLOCK / 100000;
			Sh4cntx.sh4_sched_next -= ticks;
			sh4_sched_tick(ticks);
		}
	}
	void checkMemory(u32 sector, u32 size, u32 address = BUFFER)
	{
		for (u32 i = 0; i < size; i += 2)
			ASSERT_EQ(pattern(sector + i / 512, (i % 512) / 2), ReadMem16_nommu(address + i)) << "offset " << i;
	}

	std::string path;
};

TEST_F(HddTest, Identify)
{
	WriteMem_gdrom(GD_COMMAND_Write, 0xec, 1);
	ASSERT_EQ(0x58, status());
	ASSERT_TRUE(interrupt());
	// Reading the status register acknowledges the interrupt
	ASSERT_EQ(0x58u, ReadMem_gdrom(GD_STATUS_Read, 1));
	ASSERT_FALSE(interrupt());
	u16 id[256];
	u8 sum = 0;
	for (u16& word : id)
	{
		word = ReadMem_gdrom(GD_DATA, 2);
		sum += (word & 0xff) + (word >> 8);
	}
	ASSERT_EQ(0, sum);
	ASSERT_EQ(0x50, status());
	ASSERT_EQ(SECTORS, id[60] | (id[61] << 16));
	ASSERT_EQ(SECTORS, id[100] | (id[101] << 16));
	ASSERT_EQ(0x300, id[49] & 0x300);	// LBA and DMA
	ASSERT_EQ(0x400, id[83] & 0x400);	// LBA48
	ASSERT_EQ(0x464c, id[27]);			// "FL"
}

TEST_F(HddTest, MasterIsUnchanged)
{
	select(0xa0);
	// GD-ROM signature
	WriteMem_gdrom(GD_COMMAND_Write, 0x08, 1);
	ASSERT_EQ(0x14u, ReadMem_gdrom(GD_BYCTLLO, 1));
	ASSERT_EQ(0xebu, ReadMem_gdrom(GD_BYCTLHI, 1));
}

TEST_F(HddTest, NoDisk)
{
	emu.term();
	config::HardDiskPath.override("");
	emu.init(DC_PLATFORM_DREAMCAST);
	select(0xf0);
	ASSERT_EQ(0u, ReadMem_gdrom(GD_STATUS_Read, 1));
	WriteMem_gdrom(GD_COMMAND_Write, 0xec, 1);
	ASSERT_EQ(0u, ReadMem_gdrom(GD_STATUS_Read, 1));
}

TEST_F(HddTest, PioRead)
{
	command(0x20, 100, 3);
	ASSERT_EQ(0xd0, status());
	ASSERT_FALSE(interrupt());
	run(1);
	for (int s = 0; s < 3; s++)
	{
		ASSERT_TRUE(interrupt());
		ASSERT_EQ(0x58u, ReadMem_gdrom(GD_STATUS_Read, 1));
		for (int w = 0; w < 256; w++)
			ASSERT_EQ(pattern(100 + s, w), ReadMem_gdrom(GD_DATA, 2));
	}
	ASSERT_FALSE(interrupt());
	ASSERT_EQ(0x50, status());
}

TEST_F(HddTest, PioWrite)
{
	command(0x30, 200, 2);
	ASSERT_EQ(0x58, status());
	ASSERT_FALSE(interrupt());
	for (int s = 0; s < 2; s++)
	{
		for (int w = 0; w < 256; w++)
			WriteMem_gdrom(GD_DATA, 0x8000 + s * 256 + w, 2);
		ASSERT_TRUE(interrupt());
		ReadMem_gdrom(GD_STATUS_Read, 1);
	}
	ASSERT_EQ(0x50, status());
	WriteMem_gdrom(GD_COMMAND_Write, 0xe7, 1);
	ASSERT_EQ(0x50, status());
	ASSERT_EQ(pattern(199, 255), imageWord(199, 255));
	ASSERT_EQ(0x8000, imageWord(200, 0));
	ASSERT_EQ(0x81ff, imageWord(201, 255));
	ASSERT_EQ(pattern(202, 0), imageWord(202, 0));
}

TEST_F(HddTest, DmaRead)
{
	command(0xc8, 300, 0);	// 256 sectors
	startDma(256 * 512);
	ASSERT_EQ(1u, SB_GDST);
	run();
	ASSERT_EQ(0u, SB_GDST);
	ASSERT_EQ(256u * 512, SB_GDLEND);
	ASSERT_TRUE(interrupt());
	ASSERT_TRUE(dmaInterrupt());
	ASSERT_EQ(0x50, status());
	checkMemory(300, 256 * 512);
}

TEST_F(HddTest, DmaStartedBeforeCommand)
{
	startDma(1024);
	run(1);
	ASSERT_EQ(1u, SB_GDST);
	commandExt(0x25, 1000, 2);
	run(2);
	ASSERT_EQ(0u, SB_GDST);
	checkMemory(1000, 1024);
}

// One command, several DMA transfers not aligned to the sector size
TEST_F(HddTest, DmaReadInParts)
{
	commandExt(0x25, 50, 4);
	run(1);
	ASSERT_EQ(0x58, status());
	startDma(96);
	run(1);
	ASSERT_EQ(0u, SB_GDST);
	ASSERT_EQ(96u, SB_GDLEND);
	ASSERT_EQ(0x58, status());
	ASSERT_FALSE(interrupt());
	startDma(2048 - 96, true, BUFFER + 96);
	run(1);
	ASSERT_EQ(0u, SB_GDST);
	ASSERT_EQ(0x50, status());
	ASSERT_TRUE(interrupt());
	checkMemory(50, 2048);
}

TEST_F(HddTest, DmaWrite)
{
	for (u32 i = 0; i < 1024; i += 4)
		WriteMem32_nommu(BUFFER + i, 0xabcd0000 + i);
	command(0xca, 10, 2);
	startDma(1024, false);
	run(2);
	ASSERT_EQ(0u, SB_GDST);
	ASSERT_EQ(0x50, status());
	WriteMem_gdrom(GD_COMMAND_Write, 0xea, 1);
	ASSERT_EQ(0x0000, imageWord(10, 0));
	ASSERT_EQ(0xabcd, imageWord(10, 1));
	ASSERT_EQ(1020, imageWord(11, 254));
	ASSERT_EQ(pattern(12, 0), imageWord(12, 0));
}

TEST_F(HddTest, Abort)
{
	command(0xc8, 0, 0);
	startDma(256 * 512);
	run(2);
	ASSERT_EQ(1u, SB_GDST);
	ASSERT_NE(0u, SB_GDLEND);
	sb_WriteMem(SB_GDEN_addr, 0);
	ASSERT_EQ(0u, SB_GDST);
	WriteMem_gdrom(GD_COMMAND_Write, 0, 1);
	ASSERT_EQ(0x51, status());
	ASSERT_EQ(4u, ReadMem_gdrom(GD_ERROR_Read, 1));
	run(5);
	// Works after an abort
	command(0xc8, 7, 1);
	startDma(512);
	run(2);
	ASSERT_EQ(0x50, status());
	checkMemory(7, 512);
}

TEST_F(HddTest, InvalidSector)
{
	command(0x20, SECTORS - 1, 2);
	ASSERT_EQ(0x51, status());
	ASSERT_EQ(0x10u, ReadMem_gdrom(GD_ERROR_Read, 1));
	commandExt(0x24, 0x100000000ull, 1);
	ASSERT_EQ(0x51, status());
	command(0x20, SECTORS - 1, 1);
	run(1);
	ASSERT_EQ(0x58, status());
	ASSERT_EQ(pattern(SECTORS - 1, 0), ReadMem_gdrom(GD_DATA, 2));
}

TEST_F(HddTest, InterruptDisabled)
{
	WriteMem_gdrom(GD_DEVCTRL_Write, 2, 1);
	command(0x20, 0, 1);
	run(1);
	ASSERT_EQ(0x58, status());
	ASSERT_FALSE(interrupt());
	WriteMem_gdrom(GD_DEVCTRL_Write, 0, 1);
	ASSERT_TRUE(interrupt());
	ReadMem_gdrom(GD_STATUS_Read, 1);
	ASSERT_FALSE(interrupt());
}

TEST_F(HddTest, SoftReset)
{
	command(0x20, 0, 1);
	WriteMem_gdrom(GD_DEVCTRL_Write, 6, 1);
	ASSERT_EQ(0x80, status() & 0x80);
	WriteMem_gdrom(GD_DEVCTRL_Write, 2, 1);
	ASSERT_EQ(0x50, status());
	ASSERT_EQ(1u, ReadMem_gdrom(GD_SECTNUM, 1));
	ASSERT_EQ(0u, ReadMem_gdrom(GD_BYCTLLO, 1));
	run(1);
	ASSERT_EQ(0x50, status());
}

TEST_F(HddTest, Serialize)
{
	command(0xc8, 20, 0);
	startDma(256 * 512);
	run(2);
	ASSERT_EQ(1u, SB_GDST);
	std::vector<char> data(30000000);
	Serializer ser(data.data(), data.size());
	dc_serialize(ser);
	run();
	ASSERT_EQ(0u, SB_GDST);
	emu.term();
	emu.init(DC_PLATFORM_DREAMCAST);

	Deserializer deser(data.data(), data.size());
	dc_deserialize(deser);
	ASSERT_EQ(1u, SB_GDST);
	run();
	ASSERT_EQ(0u, SB_GDST);
	ASSERT_EQ(0x50, status());
	checkMemory(20, 256 * 512);
}
