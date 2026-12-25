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
#include <cmath>
#include <mutex>

namespace libretro
{

struct AvTimingState
{
	static constexpr double DEFAULT_NTSC_FPS = 59.945300;
	static constexpr double DEFAULT_PAL_FPS = 50.0;
	static constexpr unsigned STABLE_FRAMES_REQUIRED = 2;

	mutable std::mutex observedMutex;
	double fpsObserved = 0.0;
	bool palObserved = false;

	// Main-thread confirmed timing state used by all AV updates
	double fpsAccepted = 0.0;
	bool palAccepted = false;
	double fpsCurrent = 0.0;
	double fpsPending = 0.0;
	unsigned fpsPendingFrames = 0;

	static bool fpsEqual(double a, double b)
	{
		return std::fabs(a - b) < 1e-5;
	}

	void reset()
	{
		{
			std::lock_guard<std::mutex> lock(observedMutex);
			fpsObserved = 0.0;
			palObserved = false;
		}
		fpsAccepted = 0.0;
		palAccepted = false;
		fpsCurrent = 0.0;
		fpsPending = 0.0;
		fpsPendingFrames = 0;
	}

	void resetForSoftReset()
	{
		{
			std::lock_guard<std::mutex> lock(observedMutex);
			fpsObserved = 0.0;
			palObserved = false;
		}
		fpsPending = 0.0;
		fpsPendingFrames = 0;
	}

	// Called from the emulation thread whenever SPG timing or PAL mode changes.
	void setSpgTiming(double fps, bool pal)
	{
		std::lock_guard<std::mutex> lock(observedMutex);
		palObserved = pal;
		if (fps >= 0.0 && fps < 100.0)
			fpsObserved = fps;
	}

	void loadObserved(double& outFps, bool& outPal) const
	{
		std::lock_guard<std::mutex> lock(observedMutex);
		outFps = fpsObserved;
		outPal = palObserved;
	}

	double acceptedBaseFps() const
	{
		return (fpsAccepted > 0.0) ? fpsAccepted : (palAccepted ? DEFAULT_PAL_FPS : DEFAULT_NTSC_FPS);
	}

	// Computes output/base FPS from the accepted stable timing, updates
	// fpsCurrent, and returns true if the frontend FPS changed.
	bool applyTiming(unsigned swapInterval, double& outFps, double& outBaseFps)
	{
		if (swapInterval == 0)
			swapInterval = 1;
		outBaseFps = acceptedBaseFps();
		outFps = outBaseFps / (double)swapInterval;

		if (fpsEqual(outFps, fpsCurrent))
			return false;

		fpsCurrent = outFps;
		return true;
	}

	// Called once per retro_run() on the main thread. Promotes a new observed
	// SPG refresh rate into fpsAccepted once it remains stable across rendered
	// frames (or promotes a PAL fallback flip when no explicit SPG rate exists),
	// returning true if an AV info refresh is needed.
	bool shouldRefreshOnFrame(unsigned swapInterval, bool firstRun, bool isDupe)
	{
		if (firstRun)
			return false;

		if (swapInterval == 0)
			swapInterval = 1;

		double spg = 0.0;
		bool pal = false;
		loadObserved(spg, pal);

		if (spg > 0.0)
		{
			double targetFps = spg / (double)swapInterval;
			if (fpsEqual(targetFps, fpsCurrent))
			{
				fpsAccepted = spg;
				palAccepted = pal;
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
			if (fpsPendingFrames >= STABLE_FRAMES_REQUIRED)
			{
				fpsAccepted = spg;
				palAccepted = pal;
				fpsPending = 0.0;
				fpsPendingFrames = 0;
				return true;
			}
			return false;
		}

		fpsPending = 0.0;
		fpsPendingFrames = 0;
		if (fpsAccepted == 0.0 && palAccepted != pal)
		{
			palAccepted = pal;
			double targetFps = acceptedBaseFps() / (double)swapInterval;
			return !fpsEqual(targetFps, fpsCurrent);
		}
		return false;
	}
};

} // namespace libretro
