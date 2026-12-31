/*
 * This file is part of Flycast.
 *
 * Flycast is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * Flycast is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Flycast. If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once

#include <SDL.h>

// Apply before SDL_INIT_JOYSTICK. Defaults let explicit environment hints win.
inline void sdl_set_generic_controller_input(bool enabled)
{
	if (enabled)
	{
		SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_MFI, "0", SDL_HINT_DEFAULT);
		SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_HIDAPI, "0", SDL_HINT_DEFAULT);
	}
}
