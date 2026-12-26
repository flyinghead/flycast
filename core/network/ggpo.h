/*
	Copyright 2021 flyinghead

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
#include "build.h"
#include <cstddef>
#include <future>
#include <string>

struct MapleInputState;

namespace ggpo
{

std::future<bool> startNetwork();
void startSession(int localPort, int localPlayerNum);
void stopSession();
void getInput(MapleInputState inputState[4]);
bool nextFrame();
bool active();
void displayStats();
void endOfFrame();
void sendChatMessage(int playerNum, const std::string& msg);
void receiveChatMessages(void (*callback)(int playerNum, const std::string& msg));
#ifdef USE_GGPO
void packInputs(const MapleInputState& state, void *buffer, size_t size,
		int numAnalogAxes, bool hasAbsPointerPos, bool isKeyboardGame, bool isMouseGame);
void unpackInputs(const void *buffer, size_t size, MapleInputState& state,
		int numAnalogAxes, bool hasAbsPointerPos, bool isKeyboardGame, bool isMouseGame);
#endif

static inline bool rollbacking() {
	extern bool inRollback;

	return inRollback;
}

}
