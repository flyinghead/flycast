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
#include "types.h"

//
// Optional ATA hard disk, connected to the G1 bus as the slave drive (the GD-ROM drive being the master).
// This is a popular modification of the console, supported by KallistiOS and DreamShell.
//
namespace hdd
{

void init();
void term();
void reset();

// A disk image or folder is configured and opened
bool isPresent();
// The disk is present and is the currently selected drive
bool isSelected();

// Device/head register. Must be called even when the other drive is being selected
void selectDrive(u8 data);
u32 readRegister(u32 addr, u32 size);
void writeRegister(u32 addr, u32 data, u32 size);

// G1 DMA started while the disk is selected
void startDma();

void serialize(Serializer& ser);
void deserialize(Deserializer& deser);

}
