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
#pragma once
#include <atomic>
#include <cmath>

namespace libretro
{

struct AvTimingState
{
	static constexpr double DEFAULT_NTSC_FPS = 59.945300;
	static constexpr double DEFAULT_PAL_FPS = 50.0;
	static constexpr unsigned STABLE_FRAMES_REQUIRED = 2;

	std::atomic<double> fpsSpg{0.0};
	double fpsCurrent = 0.0;
	double fpsPending = 0.0;
	unsigned fpsPendingFrames = 0;
	bool isPal = false;

	static bool fpsEqual(double a, double b)
	{
		return std::fabs(a - b) < 1e-5;
	}

	void reset()
	{
		fpsSpg.store(0.0, std::memory_order_relaxed);
		fpsCurrent = 0.0;
		fpsPending = 0.0;
		fpsPendingFrames = 0;
		isPal = false;
	}

	void resetForSoftReset()
	{
		fpsSpg.store(0.0, std::memory_order_relaxed);
		fpsPending = 0.0;
		fpsPendingFrames = 0;
		isPal = false;
	}

	void setSpgFps(double fps)
	{
		if (fps >= 0.0 && fps < 100.0)
			fpsSpg.store(fps, std::memory_order_relaxed);
	}

	double effectiveBaseFps(bool pal) const
	{
		double spg = fpsSpg.load(std::memory_order_relaxed);
		return (spg > 0.0) ? spg : (pal ? DEFAULT_PAL_FPS : DEFAULT_NTSC_FPS);
	}

	// Computes output/base FPS, updates fpsCurrent, and returns true if the
	// frontend FPS changed.
	bool applyTiming(bool pal, unsigned swapInterval, double& outFps, double& outBaseFps)
	{
		if (swapInterval == 0)
			swapInterval = 1;
		outBaseFps = effectiveBaseFps(pal);
		outFps = outBaseFps / (double)swapInterval;

		if (fpsEqual(outFps, fpsCurrent))
			return false;

		fpsCurrent = outFps;
		fpsPending = 0.0;
		fpsPendingFrames = 0;
		return true;
	}

	// Called once per retro_run() on the main thread. Returns true once a new
	// SPG refresh rate has remained stable across rendered frames (or when PAL
	// mode flips without an explicit SPG rate).
	bool shouldRefreshOnFrame(bool pal, unsigned swapInterval, bool firstRun, bool isDupe)
	{
		if (firstRun)
			return false;

		bool palChanged = (isPal != pal);
		if (palChanged)
			isPal = pal;

		if (swapInterval == 0)
			swapInterval = 1;

		double spg = fpsSpg.load(std::memory_order_relaxed);
		if (spg > 0.0)
		{
			double targetFps = spg / (double)swapInterval;
			if (fpsEqual(targetFps, fpsCurrent))
			{
				fpsPending = 0.0;
				fpsPendingFrames = 0;
				return false;
			}
			if (isDupe)
				return false;

			if (fpsEqual(spg, fpsPending))
			{
				if (fpsPendingFrames < STABLE_FRAMES_REQUIRED)
					fpsPendingFrames++;
			}
			else
			{
				fpsPending = spg;
				fpsPendingFrames = 1;
			}
			return fpsPendingFrames >= STABLE_FRAMES_REQUIRED;
		}

		fpsPending = 0.0;
		fpsPendingFrames = 0;
		if (palChanged)
		{
			double targetFps = (pal ? DEFAULT_PAL_FPS : DEFAULT_NTSC_FPS) / (double)swapInterval;
			return !fpsEqual(targetFps, fpsCurrent);
		}
		return false;
	}
};

} // namespace libretro
