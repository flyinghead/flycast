/*
	Created on: Mar 15, 2020

	Copyright 2020 flyinghead

	This file is part of flycast.

    flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once
#include "types.h"

class NaomiM3Comm
{
public:
	~NaomiM3Comm() {
		closeNetwork();
	}
	u32 ReadMem(u32 address, u32 size);
	void WriteMem(u32 address, u32 data, u32 size);
	bool DmaStart(u32 addr, u32 data);

	void closeNetwork();
	void vblank();

private:
	void connectNetwork();
	bool receiveNetwork();
	void sendNetwork();
	void connectedState();
	void waitForCabinets();
	void shareFirstData();
	bool waitForData();

	u16 comm_ctrl = 0xC000;
	u16 comm_offset = 0;
	u16 comm_status1 = 0;
	u16 comm_status2 = 0;
	u8 m68k_ram[128_KB];
	u8 comm_ram[128_KB];
	u16 packet_number = 0;

	int slot_count = 0;
	int slot_id = 0;

	enum class LinkState
	{
		Off,
		WaitingForCabinets,	// the game doesn't see a link yet
		SharingFirstData,
		Up
	};
	LinkState linkState = LinkState::Off;
	int waitingFrames = 0;
	bool dataStopped = false;	// nothing came from the previous cabinet for a long time
};
