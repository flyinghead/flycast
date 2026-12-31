#include "gtest/gtest.h"
#include "sdl/sdl_joystick_hints.h"
#include <string>

#if SDL_VERSION_ATLEAST(2, 24, 0)
class SDLJoystickHintsTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		for (int i = 0; i < 2; ++i)
		{
			const char *value = SDL_GetHint(hints[i]);
			hadHint[i] = value != nullptr;
			previous[i] = value == nullptr ? "" : value;
			SDL_ResetHint(hints[i]);
		}
	}

	void TearDown() override
	{
		for (int i = 0; i < 2; ++i)
		{
			SDL_ResetHint(hints[i]);
			if (hadHint[i])
				SDL_SetHintWithPriority(hints[i], previous[i].c_str(), SDL_HINT_OVERRIDE);
		}
	}

	const char *hints[2] = { SDL_HINT_JOYSTICK_MFI, SDL_HINT_JOYSTICK_HIDAPI };
	std::string previous[2];
	bool hadHint[2];
};

TEST_F(SDLJoystickHintsTest, DefaultKeepsDriverSelection)
{
	sdl_set_generic_controller_input(false);
	for (const char *hint : hints)
		EXPECT_TRUE(SDL_GetHintBoolean(hint, SDL_TRUE));
}

TEST_F(SDLJoystickHintsTest, GenericInputDisablesBothSpecializedBackends)
{
	sdl_set_generic_controller_input(true);
	for (const char *hint : hints)
		EXPECT_FALSE(SDL_GetHintBoolean(hint, SDL_TRUE));
}

TEST_F(SDLJoystickHintsTest, ExplicitHintsTakePrecedence)
{
	for (const char *hint : hints)
		SDL_SetHint(hint, "1");
	sdl_set_generic_controller_input(true);
	for (const char *hint : hints)
		EXPECT_TRUE(SDL_GetHintBoolean(hint, SDL_FALSE));
}
#endif
