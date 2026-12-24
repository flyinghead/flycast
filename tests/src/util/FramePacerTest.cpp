#include "gtest/gtest.h"
#include "util/frame_pacer.h"

#include <chrono>
#include <cmath>
#include <vector>

class FramePacerTest : public ::testing::Test
{
protected:
	using Clock = FramePacer::Clock;
	using TimePoint = FramePacer::TimePoint;
	using Duration = FramePacer::Duration;

	// Typical Dreamcast VGA/NTSC frame: 525 lines * 6355 cycles/line = 3,336,375 cycles (~59.945 Hz)
	static constexpr u64 NTSC_FRAME_CYCLES = 525ULL * 6355ULL;
	// Typical PAL 50 Hz frame: 4,000,000 cycles
	static constexpr u64 PAL_FRAME_CYCLES = 4'000'000ULL;
};

TEST_F(FramePacerTest, ShouldPaceBypassConditions)
{
	// Only active when in-game, VSync disabled, LimitFPS enabled, not fast-forwarding, not GGPO
	EXPECT_TRUE(FramePacer::shouldPace(false, false, true, false, false));

	// Bypass when GUI is open
	EXPECT_FALSE(FramePacer::shouldPace(true, false, true, false, false));
	// Bypass when VSync is enabled (zero behavioral change)
	EXPECT_FALSE(FramePacer::shouldPace(false, true, true, false, false));
	// Bypass when LimitFPS is disabled
	EXPECT_FALSE(FramePacer::shouldPace(false, false, false, false, false));
	// Bypass when fast-forward is active
	EXPECT_FALSE(FramePacer::shouldPace(false, false, true, true, false));
	// Bypass when GGPO netplay is active
	EXPECT_FALSE(FramePacer::shouldPace(false, false, true, false, true));
}

TEST_F(FramePacerTest, Steady60HzNTSCIntervalsNoCumulativeDrift)
{
	FramePacer pacer;
	const TimePoint start(std::chrono::seconds(100));

	// First frame anchors immediately with no wait
	u64 cycles = 1'000'000ULL;
	TimePoint prevTarget = pacer.nextDeadline(cycles, 1, start);
	EXPECT_EQ(prevTarget, start);
	EXPECT_TRUE(pacer.isActive());

	// Expected exact frame duration in ns for NTSC_FRAME_CYCLES
	const double expectedNs = static_cast<double>(NTSC_FRAME_CYCLES) * 1e9
			/ static_cast<double>(FramePacer::CYCLES_PER_SECOND);

	// Run 180 frames (~3 seconds, crossing multiple 1-second anchor rollovers)
	for (int i = 1; i <= 180; i++)
	{
		cycles += NTSC_FRAME_CYCLES;
		// Frame finishes rendering 1 ms after the previous frame was presented
		const TimePoint now = prevTarget + std::chrono::milliseconds(1);
		const TimePoint target = pacer.nextDeadline(cycles, 1, now);
		ASSERT_GT(target, now);

		const double intervalNs = static_cast<double>(
				std::chrono::duration_cast<Duration>(target - prevTarget).count());
		EXPECT_NEAR(intervalNs, expectedNs, 2.0) << "frame " << i;
		prevTarget = target;
	}

	// Verify zero cumulative drift over all 180 frames
	const double totalElapsedNs = static_cast<double>(
			std::chrono::duration_cast<Duration>(prevTarget - start).count());
	EXPECT_NEAR(totalElapsedNs, expectedNs * 180.0, 2.0);
}

TEST_F(FramePacerTest, Steady50HzPALIntervals)
{
	FramePacer pacer;
	const TimePoint start(std::chrono::seconds(10));
	u64 cycles = 0;

	TimePoint prevTarget = pacer.nextDeadline(cycles, 1, start);
	EXPECT_EQ(prevTarget, start);

	const double expectedNs = static_cast<double>(PAL_FRAME_CYCLES) * 1e9
			/ static_cast<double>(FramePacer::CYCLES_PER_SECOND);

	for (int i = 1; i <= 100; i++)
	{
		cycles += PAL_FRAME_CYCLES;
		const TimePoint now = prevTarget + std::chrono::milliseconds(2);
		const TimePoint target = pacer.nextDeadline(cycles, 1, now);
		const double intervalNs = static_cast<double>(
				std::chrono::duration_cast<Duration>(target - prevTarget).count());
		EXPECT_NEAR(intervalNs, expectedNs, 2.0) << "PAL frame " << i;
		prevTarget = target;
	}
}

TEST_F(FramePacerTest, VariableAnd30FpsFrameIntervals)
{
	FramePacer pacer;
	const TimePoint start(std::chrono::seconds(50));
	u64 cycles = 0;
	TimePoint prevTarget = pacer.nextDeadline(cycles, 1, start);

	// Mix 60 fps (1x) and 30 fps (2x) frames
	const u64 pattern[] = {
		NTSC_FRAME_CYCLES * 2,
		NTSC_FRAME_CYCLES * 2,
		NTSC_FRAME_CYCLES,
		NTSC_FRAME_CYCLES * 2,
		NTSC_FRAME_CYCLES,
	};

	for (u64 delta : pattern)
	{
		cycles += delta;
		const TimePoint now = prevTarget + std::chrono::milliseconds(1);
		const TimePoint target = pacer.nextDeadline(cycles, 1, now);
		const double expectedNs = static_cast<double>(delta) * 1e9
				/ static_cast<double>(FramePacer::CYCLES_PER_SECOND);
		const double actualNs = static_cast<double>(
				std::chrono::duration_cast<Duration>(target - prevTarget).count());
		EXPECT_NEAR(actualNs, expectedNs, 2.0);
		prevTarget = target;
	}
}

TEST_F(FramePacerTest, SmallWakeOvershootDoesNotSagLongTermRate)
{
	FramePacer pacer;
	const TimePoint start(std::chrono::seconds(20));
	u64 cycles = 0;

	TimePoint t0 = pacer.nextDeadline(cycles, 1, start);
	EXPECT_EQ(t0, start);

	// Frame 1 wakes 500 us late (within MAX_LATE_TOLERANCE = 2 ms)
	cycles += NTSC_FRAME_CYCLES;
	const Duration oneFrame(static_cast<int64_t>(
			(NTSC_FRAME_CYCLES * 1'000'000'000ULL) / FramePacer::CYCLES_PER_SECOND));
	const TimePoint lateNow = start + oneFrame + std::chrono::microseconds(500);
	const TimePoint t1 = pacer.nextDeadline(cycles, 1, lateNow);
	EXPECT_EQ(t1, lateNow);

	// Frame 2 arrives early: must realign to exact 2 * oneFrame from start, NOT lateNow + oneFrame
	cycles += NTSC_FRAME_CYCLES;
	const TimePoint t2 = pacer.nextDeadline(cycles, 1, lateNow + std::chrono::milliseconds(1));
	const double expectedFromStart = static_cast<double>(NTSC_FRAME_CYCLES * 2) * 1e9
			/ static_cast<double>(FramePacer::CYCLES_PER_SECOND);
	const double actualFromStart = static_cast<double>(
			std::chrono::duration_cast<Duration>(t2 - start).count());
	EXPECT_NEAR(actualFromStart, expectedFromStart, 2.0);
}

TEST_F(FramePacerTest, LargeStallAndSuspendResumeRebaseWithoutCatchupBurst)
{
	FramePacer pacer;
	const TimePoint start(std::chrono::seconds(30));
	u64 cycles = 0;

	pacer.nextDeadline(cycles, 1, start);

	// Simulate a 500 ms suspend/resume or shader stall on frame 1
	cycles += NTSC_FRAME_CYCLES;
	const TimePoint afterStall = start + std::chrono::milliseconds(500);
	const TimePoint t1 = pacer.nextDeadline(cycles, 1, afterStall);
	EXPECT_EQ(t1, afterStall);

	// Next frame must be paced a full ~16.68 ms after afterStall (no fast-forward burst!)
	cycles += NTSC_FRAME_CYCLES;
	const TimePoint t2 = pacer.nextDeadline(cycles, 1, afterStall + std::chrono::milliseconds(1));
	const double expectedNs = static_cast<double>(NTSC_FRAME_CYCLES) * 1e9
			/ static_cast<double>(FramePacer::CYCLES_PER_SECOND);
	const double actualNs = static_cast<double>(
			std::chrono::duration_cast<Duration>(t2 - afterStall).count());
	EXPECT_NEAR(actualNs, expectedNs, 2.0);

	// Also simulate a 15 ms audio-backpressure stall (> MAX_LATE_TOLERANCE)
	cycles += NTSC_FRAME_CYCLES;
	const TimePoint audioLate = t2 + std::chrono::milliseconds(32);
	const TimePoint t3 = pacer.nextDeadline(cycles, 1, audioLate);
	EXPECT_EQ(t3, audioLate);

	cycles += NTSC_FRAME_CYCLES;
	const TimePoint t4 = pacer.nextDeadline(cycles, 1, audioLate + std::chrono::milliseconds(1));
	const double actualNsAfterAudio = static_cast<double>(
			std::chrono::duration_cast<Duration>(t4 - audioLate).count());
	EXPECT_NEAR(actualNsAfterAudio, expectedNs, 2.0);
}

TEST_F(FramePacerTest, SavestateAndResetRebaseCleanly)
{
	FramePacer pacer;
	const TimePoint start(std::chrono::seconds(40));
	u64 cycles = 50'000'000ULL;
	pacer.nextDeadline(cycles, 1, start);

	// Identical cycle count (e.g. non-threaded blank-screen timeout with no new Present): no wait
	const TimePoint sameTime = start + std::chrono::milliseconds(5);
	EXPECT_EQ(pacer.nextDeadline(cycles, 1, sameTime), sameTime);

	// Backward cycle jump (savestate load to earlier timestamp): rebase immediately
	cycles = 10'000'000ULL;
	const TimePoint tBack = start + std::chrono::milliseconds(20);
	EXPECT_EQ(pacer.nextDeadline(cycles, 1, tBack), tBack);

	// Large forward jump (> MAX_FRAME_CYCLES = 250 ms): rebase immediately
	cycles += FramePacer::MAX_FRAME_CYCLES + 1;
	const TimePoint tForward = tBack + std::chrono::milliseconds(5);
	EXPECT_EQ(pacer.nextDeadline(cycles, 1, tForward), tForward);

	// Epoch bump (e.g. rend_deserialize / rend_init even with small forward delta): rebase immediately
	cycles += NTSC_FRAME_CYCLES;
	const TimePoint tEpoch = tForward + std::chrono::milliseconds(2);
	EXPECT_EQ(pacer.nextDeadline(cycles, 2, tEpoch), tEpoch);

	// Explicit reset clears active state
	pacer.reset();
	EXPECT_FALSE(pacer.isActive());
}

TEST_F(FramePacerTest, MultiHourSessionNoIntegerOverflow)
{
	FramePacer pacer;
	TimePoint wall(std::chrono::seconds(1000));
	u64 cycles = 0;

	wall = pacer.nextDeadline(cycles, 1, wall);

	// Advance 10 simulated hours in 100 ms steps (> 7.2e12 cycles, well past uint64 ns*cycles overflow)
	constexpr u64 STEP_CYCLES = FramePacer::CYCLES_PER_SECOND / 10; // exact 100 ms
	constexpr int TOTAL_STEPS = 10 * 3600 * 10; // 10 hours
	for (int i = 0; i < TOTAL_STEPS; i++)
	{
		cycles += STEP_CYCLES;
		const TimePoint target = pacer.nextDeadline(cycles, 1, wall + std::chrono::milliseconds(1));
		const auto stepMs = std::chrono::duration_cast<std::chrono::milliseconds>(target - wall).count();
		ASSERT_EQ(stepMs, 100) << "step " << i;
		wall = target;
	}
}

TEST_F(FramePacerTest, RealClockWaitPrecision)
{
	FramePacer pacer;
	u64 cycles = 0;
	pacer.pace(cycles, 1);

	TimePoint prev = Clock::now();
	double maxErrorMs = 0.0;
	constexpr int NUM_FRAMES = 6;
	const double expectedMs = static_cast<double>(NTSC_FRAME_CYCLES) * 1000.0
			/ static_cast<double>(FramePacer::CYCLES_PER_SECOND);

	for (int i = 0; i < NUM_FRAMES; i++)
	{
		cycles += NTSC_FRAME_CYCLES;
		pacer.pace(cycles, 1);
		const TimePoint now = Clock::now();
		const double elapsedMs = std::chrono::duration<double, std::milli>(now - prev).count();
		maxErrorMs = std::max(maxErrorMs, std::abs(elapsedMs - expectedMs));
		prev = now;
	}

	// Must never wake early by more than a tiny fraction, and should stay tight
	// even on busy CI runners (well below Windows' 15.625 ms coarse tick).
	EXPECT_LT(maxErrorMs, 5.0);
}
