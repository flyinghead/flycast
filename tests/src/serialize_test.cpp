#include "gtest/gtest.h"
#include "types.h"
#include "hw/maple/maple_cfg.h"
#include "hw/maple/maple_devs.h"
#include "emulator.h"
#include "hw/aica/aica_if.h"
#include "hw/aica/aica_thread.h"
#include "cfg/option.h"

class SerializeTest : public ::testing::Test {
protected:
	void SetUp() override
	{
        emu.init(DC_PLATFORM_DREAMCAST);
	}

	void TearDown() override {
		emu.term();
	}
};

TEST_F(SerializeTest, SizeTest)
{
	using namespace config;
	Settings::instance().reset();
	MapleMainDevices[0] = MDT_SegaController;
	MapleExpansionDevices[0][0] = MDT_SegaVMU;
	MapleExpansionDevices[0][1] = MDT_SegaVMU;
	MapleMainDevices[1] = MDT_SegaController;
	MapleExpansionDevices[1][0] = MDT_SegaVMU;
	MapleExpansionDevices[1][1] = MDT_SegaVMU;
	mcfg_CreateDevices();

	std::vector<char> data(30000000);
	Serializer ser(data.data(), data.size());
	dc_serialize(ser);
	ASSERT_EQ(28050906u, ser.size());
}

TEST(SerializerBufferTest, BufferOverflowThrowsException)
{
	std::vector<char> smallBuffer(10);
	Serializer ser(smallBuffer.data(), smallBuffer.size());
	std::vector<int> largeData(100);
	ASSERT_THROW(ser.serialize(largeData.data(), largeData.size()), Serializer::Exception);
}

TEST(SerializerBufferTest, BufferWithinLimitSucceeds)
{
	std::vector<char> buffer(100);
	Serializer ser(buffer.data(), buffer.size());

	// Record the header size (which includes e.g. version)
	size_t initialSize = ser.size();

	std::vector<int> data(10);
	ASSERT_NO_THROW(ser.serialize(data.data(), data.size()));
	ASSERT_EQ(ser.size(), initialSize + sizeof(int) * 10);
}

TEST(SerializerBufferTest, ExactBufferSizeSucceeds)
{
	// Determine the header size (which includes e.g. version)
	Serializer dryRun(nullptr, 1000);
	size_t headerSize = dryRun.size();

	// Serialize data to buffer of equal size
	std::vector<char> buffer(headerSize + sizeof(int) * 10);
	std::vector<int> data(10);
	Serializer ser(buffer.data(), buffer.size());
	ASSERT_NO_THROW(ser.serialize(data.data(), data.size()));
	ASSERT_EQ(ser.size(), buffer.size());
}

TEST(SerializerBufferTest, OffByOneOverflowThrowsException)
{
	// Create a buffer that's 1 byte too small
	std::vector<char> buffer(sizeof(int) * 10 - 1);
	std::vector<int> data(10);
	Serializer ser(buffer.data(), buffer.size());
	ASSERT_THROW(ser.serialize(data.data(), data.size()), Serializer::Exception);
}

TEST_F(SerializeTest, AudioWorkerDrain)
{
	if (!aica::thread::requested())
		GTEST_SKIP() << "Set FLYCAST_AICA_WORKER=1 to run the catch-up test";
	ASSERT_TRUE(aica::thread::active());
	aica::writeAicaReg<u16>(0x2890, 0);
	// Cross a CD-DA sector boundary and drain the last partial batch.
	for (int i = 0; i < 601; ++i)
		aica::thread::sh4Tick();
	{
		aica::thread::Sync drain;
		EXPECT_EQ(601 & 255, aica::readAicaReg<u16>(0x2890) & 255);
		s16 sector[2352 / 2];
		EXPECT_FALSE(aica::thread::takeSector(sector));
		aica::thread::resync();
	}
	for (int i = 0; i < 588 * 3; ++i)
		aica::thread::sh4Tick();
	aica::thread::Sync drain;
	EXPECT_EQ((601 + 588 * 3) & 255, aica::readAicaReg<u16>(0x2890) & 255);
	s16 sector[2352 / 2];
	EXPECT_FALSE(aica::thread::takeSector(sector));
}
