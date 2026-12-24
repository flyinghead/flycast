#include "gtest/gtest.h"
#include "types.h"
#include "emulator.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/pvr/spg.h"
#include "serialize.h"
#include "../../../../shell/libretro/av_timing.h"

#include <cmath>
#include <limits>
#include <vector>

class SpgTest : public ::testing::Test
{
protected:
	int savedSystem = DC_PLATFORM_DREAMCAST;

	void SetUp() override
	{
		savedSystem = settings.platform.system;
		emu.init(DC_PLATFORM_ATOMISWAVE);
	}

	void TearDown() override
	{
		emu.term();
		settings.platform.system = savedSystem;
	}
};

TEST_F(SpgTest, PowerOnResetSyncMathMatches5983Hz)
{
	// pvr_regInit() sets SPG_LOAD = 0x01060359 (vcount=262, hcount=857)
	// with FB_R_CTRL.vclk_div = 0 and SPG_CONTROL.interlace = 0.
	// pixel_clock = 13.5 MHz, Line_Cycles = floor(200e6 * 858 / 13.5e6) = 12711,
	// pvr_numscanlines = 263 -> 200e6 / (12711 * 263) = 59.82662841... Hz (59.83 Hz).
	EXPECT_EQ(SPG_LOAD.vcount, 262u);
	EXPECT_EQ(SPG_LOAD.hcount, 857u);
	EXPECT_EQ(FB_R_CTRL.vclk_div, 0u);
	EXPECT_EQ(SPG_CONTROL.interlace, 0u);

	const double expected = 200000000.0 / (12711.0 * 263.0);
	EXPECT_NEAR(spg_getRefreshRate(), expected, 1e-6);
	EXPECT_NEAR(spg_getRefreshRate(), 59.826628, 1e-5);
}

TEST_F(SpgTest, StandardVideoModesComputeExpectedRefreshRates)
{
	// 480p VGA / Atomiswave 31 kHz: hcount=857, vcount=524, vclk_div=1, interlace=0
	// Line_Cycles = floor(200e6 * 858 / 27e6) = 6355, pvr_numscanlines = 525
	// 200e6 / (6355 * 525) = 59.9453000187... Hz (59.95 Hz).
	pvr_WriteReg(SPG_LOAD_addr, (524u << 16) | 857u);
	// Intermediate state before vclk_div=1: 200e6 / (12711 * 525) = 29.9703... Hz
	EXPECT_NEAR(spg_getRefreshRate(), 200000000.0 / (12711.0 * 525.0), 1e-6);

	pvr_WriteReg(SPG_CONTROL_addr, 0x00000100u); // sync_direction=1, VGA
	pvr_WriteReg(FB_R_CTRL_addr, 1u << 23);      // vclk_div=1
	EXPECT_NEAR(spg_getRefreshRate(), 200000000.0 / (6355.0 * 525.0), 1e-6);
	EXPECT_NEAR(spg_getRefreshRate(), 59.945300, 1e-5);

	// 480i NTSC: hcount=857, vcount=524, vclk_div=0, interlace=1 -> 59.945300 Hz
	pvr_WriteReg(FB_R_CTRL_addr, 0u);
	pvr_WriteReg(SPG_CONTROL_addr, 0x00000150u); // sync_direction=1, NTSC=1, interlace=1
	EXPECT_NEAR(spg_getRefreshRate(), 59.945300, 1e-5);

	// 240p NTSC: hcount=857, vcount=262, vclk_div=0, interlace=0 -> 59.826628 Hz (59.83 Hz)
	pvr_WriteReg(SPG_LOAD_addr, (262u << 16) | 857u);
	pvr_WriteReg(SPG_CONTROL_addr, 0x00000140u); // sync_direction=1, NTSC=1, interlace=0
	EXPECT_NEAR(spg_getRefreshRate(), 59.826628, 1e-5);

	// 576i PAL: hcount=863, vcount=624, vclk_div=0, interlace=1 -> 50.000000 Hz
	pvr_WriteReg(SPG_LOAD_addr, (624u << 16) | 863u);
	pvr_WriteReg(SPG_CONTROL_addr, 0x00000190u); // sync_direction=1, PAL=1, interlace=1
	EXPECT_NEAR(spg_getRefreshRate(), 50.0, 1e-6);

	// NAOMI 31 kHz: hcount=851, vcount=529, vclk_div=1, interlace=0
	// Line_Cycles = floor(200e6 * 852 / 27e6) = 6311, pvr_numscanlines = 530 -> 59.79370... Hz
	pvr_WriteReg(SPG_LOAD_addr, (529u << 16) | 851u);
	pvr_WriteReg(SPG_CONTROL_addr, 0x00000100u);
	pvr_WriteReg(FB_R_CTRL_addr, 1u << 23);
	EXPECT_NEAR(spg_getRefreshRate(), 200000000.0 / (6311.0 * 530.0), 1e-6);
}

TEST_F(SpgTest, SerializeDeserializeRestoresSpgRefreshRate)
{
	// Configure PAL 576i (50.0 Hz)
	pvr_WriteReg(SPG_LOAD_addr, (624u << 16) | 863u);
	pvr_WriteReg(SPG_CONTROL_addr, 0x00000190u);
	pvr_WriteReg(FB_R_CTRL_addr, 0u);
	ASSERT_NEAR(spg_getRefreshRate(), 50.0, 1e-6);

	Serializer sizeSer;
	spg_Serialize(sizeSer);
	std::vector<u8> buf(sizeSer.size());
	Serializer ser(buf.data(), buf.size());
	spg_Serialize(ser);

	// Reset SPG back to power-on default (59.826628 Hz)
	pvr_regInit();
	spg_Reset();
	ASSERT_NEAR(spg_getRefreshRate(), 59.826628, 1e-5);

	// Deserializing must restore the 50.0 Hz SPG rate
	Deserializer deser(buf.data(), buf.size());
	spg_Deserialize(deser);
	EXPECT_NEAR(spg_getRefreshRate(), 50.0, 1e-6);
}

TEST(LibretroAvTimingTest, ReloadCycleLaunch1MatchesLaunch2For480pVga)
{
	libretro::AvTimingState state;
	double fps = 0.0;
	double baseFps = 0.0;

	// Launch 1: spg_Init/spg_Reset clears fpsSpg to 0.0 so retro_get_system_av_info
	// reports the clean NTSC/VGA default (59.945300 Hz = 59.95 Hz).
	state.reset();
	EXPECT_TRUE(state.applyTiming(false, 1, fps, baseFps));
	EXPECT_NEAR(fps, 59.945300, 1e-6);

	// Guest programs 480p VGA (59.945300 Hz). No AV info reinit should occur.
	state.setSpgFps(200000000.0 / (6355.0 * 525.0));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, true, false));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));

	// Close content and relaunch: Launch 2 must report the exact same 59.95 Hz.
	state.reset();
	EXPECT_TRUE(state.applyTiming(false, 1, fps, baseFps));
	EXPECT_NEAR(fps, 59.945300, 1e-6);
}

TEST(LibretroAvTimingTest, StaleRateFromPreviousGameDoesNotLeakAcrossCloseContent)
{
	libretro::AvTimingState state;
	double fps = 0.0;
	double baseFps = 0.0;

	// Launch 1: game sets 240p (59.826628 Hz) or PAL (50.0 Hz).
	state.reset();
	ASSERT_TRUE(state.applyTiming(false, 1, fps, baseFps));
	state.setSpgFps(200000000.0 / (12711.0 * 263.0));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, true, false));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));
	EXPECT_TRUE(state.shouldRefreshOnFrame(false, 1, false, false));
	EXPECT_TRUE(state.applyTiming(false, 1, fps, baseFps));
	EXPECT_NEAR(fps, 59.826628, 1e-5);

	// Close content (retro_unload_game / retro_deinit / retro_init) resets state.
	state.reset();

	// Launch 2: fresh game before guest SPG writes must start at 59.945300 Hz,
	// not leak Launch 1's 59.826628 Hz.
	EXPECT_TRUE(state.applyTiming(false, 1, fps, baseFps));
	EXPECT_NEAR(fps, 59.945300, 1e-6);
}

TEST(LibretroAvTimingTest, GuestSpgChangeDuringFirstRunPropagatesOnAllLaunches)
{
	libretro::AvTimingState state;
	double fps = 0.0;
	double baseFps = 0.0;
	const double naomiFps = 200000000.0 / (6311.0 * 530.0);

	for (int launch = 0; launch < 3; launch++)
	{
		state.reset();
		ASSERT_TRUE(state.applyTiming(false, 1, fps, baseFps));
		EXPECT_NEAR(fps, 59.945300, 1e-6);

		// Guest configures NAOMI 31 kHz during frame 1 while first_run == true.
		state.setSpgFps(naomiFps);
		EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, true, false));

		// First non-dupe frame after first_run latches pending; second confirms.
		EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));
		// Dupe frames in between must not reset or prematurely trigger stability.
		EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, true));
		EXPECT_TRUE(state.shouldRefreshOnFrame(false, 1, false, false));

		EXPECT_TRUE(state.applyTiming(false, 1, fps, baseFps));
		EXPECT_NEAR(fps, naomiFps, 1e-6);
		// Subsequent frames with the same rate do not re-trigger.
		EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));
	}
}

TEST(LibretroAvTimingTest, TransientHalfRateWriteDoesNotTriggerSpuriousReinit)
{
	libretro::AvTimingState state;
	double fps = 0.0;
	double baseFps = 0.0;

	state.reset();
	ASSERT_TRUE(state.applyTiming(false, 1, fps, baseFps));

	// Transient 29.97 Hz between SPG_LOAD and FB_R_CTRL.vclk_div write
	state.setSpgFps(200000000.0 / (12711.0 * 525.0));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));

	// Guest finishes mode setup to 59.945300 Hz on the next frame
	state.setSpgFps(200000000.0 / (6355.0 * 525.0));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));
	EXPECT_FALSE(state.shouldRefreshOnFrame(false, 1, false, false));
	EXPECT_NEAR(state.fpsCurrent, 59.945300, 1e-6);
}

TEST(LibretroAvTimingTest, SoftResetKeepsCurrentFpsAndUpdatesOnlyWhenNewModeDiffers)
{
	libretro::AvTimingState state;
	double fps = 0.0;
	double baseFps = 0.0;

	state.reset();
	ASSERT_TRUE(state.applyTiming(false, 1, fps, baseFps));

	// Soft reset clears pending/SPG FPS but keeps fpsCurrent (59.945300 Hz).
	state.resetForSoftReset();
	EXPECT_NEAR(state.fpsCurrent, 59.945300, 1e-6);

	// Rebooting into PAL 50 Hz updates cleanly.
	state.setSpgFps(50.0);
	EXPECT_FALSE(state.shouldRefreshOnFrame(true, 1, true, false));
	EXPECT_FALSE(state.shouldRefreshOnFrame(true, 1, false, false));
	EXPECT_TRUE(state.shouldRefreshOnFrame(true, 1, false, false));
	EXPECT_TRUE(state.applyTiming(true, 1, fps, baseFps));
	EXPECT_NEAR(fps, 50.0, 1e-6);

	// Soft reset from PAL 50 Hz back into PAL 50 Hz causes no reinit.
	state.resetForSoftReset();
	state.setSpgFps(50.0);
	EXPECT_FALSE(state.shouldRefreshOnFrame(true, 1, true, false));
	EXPECT_FALSE(state.shouldRefreshOnFrame(true, 1, false, false));
	EXPECT_FALSE(state.shouldRefreshOnFrame(true, 1, false, false));
}

TEST(LibretroAvTimingTest, InvalidSpgRatesAreRejectedAndZeroClears)
{
	libretro::AvTimingState state;
	state.setSpgFps(59.826628);
	EXPECT_NEAR(state.effectiveBaseFps(false), 59.826628, 1e-6);

	state.setSpgFps(-1.0);
	state.setSpgFps(100.0);
	state.setSpgFps(120.0);
	state.setSpgFps(std::numeric_limits<double>::quiet_NaN());
	state.setSpgFps(std::numeric_limits<double>::infinity());
	EXPECT_NEAR(state.effectiveBaseFps(false), 59.826628, 1e-6);

	state.setSpgFps(0.0);
	EXPECT_NEAR(state.effectiveBaseFps(false), 59.945300, 1e-6);
	EXPECT_NEAR(state.effectiveBaseFps(true), 50.0, 1e-6);
}
