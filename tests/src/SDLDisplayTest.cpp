#include "gtest/gtest.h"
#include "types.h"
#include "sdl/sdl.h"
#include <string>

TEST(SDLDisplayTest, RefreshRateFollowsMonitor)
{
	// The dummy driver doesn't need a window system. Its only monitor is 60 Hz,
	// or 0 (unknown) with older SDL versions, which is also read as 60
	const char *prevDriver = SDL_getenv("SDL_VIDEODRIVER");
	std::string savedDriver = prevDriver ? prevDriver : "";
	SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
	const int rc = SDL_InitSubSystem(SDL_INIT_VIDEO);
	SDL_setenv("SDL_VIDEODRIVER", savedDriver.c_str(), 1);
	ASSERT_EQ(0, rc) << SDL_GetError();
	SDL_Window *window = SDL_CreateWindow("test", 0, 0, 640, 480, 0);
	ASSERT_NE(nullptr, window) << SDL_GetError();

	// The window comes from a 120 Hz monitor
	const auto savedDisplay = settings.display;
	settings.display.refreshRate = 120.f;
	sdl_update_display_metrics(window, 0);
	EXPECT_EQ(60.f, settings.display.refreshRate);
	settings.display = savedDisplay;

	SDL_DestroyWindow(window);
	SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
