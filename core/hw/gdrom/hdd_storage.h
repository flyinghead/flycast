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
#include <memory>
#include <string>

namespace hdd
{

constexpr u32 SECTOR_SIZE = 512;

// Where the content of the disk comes from.
// Positions and sizes are in bytes. Transfers may start and end in the middle of a sector.
class DiskStorage
{
public:
	virtual ~DiskStorage() = default;

	virtual bool read(u64 position, void *data, u32 size) = 0;
	virtual bool write(u64 position, const void *data, u32 size) = 0;
	virtual bool flush() = 0;
	virtual u64 getSectorCount() const = 0;
	virtual bool isReadOnly() const = 0;
};

// Raw disk image
std::unique_ptr<DiskStorage> openDiskImage(const std::string& path);
// Virtual FAT32 disk with the content of a folder.
// The folder is never modified: what is written to the disk is kept in memory.
std::unique_ptr<DiskStorage> openDiskFolder(const std::string& path);

}
