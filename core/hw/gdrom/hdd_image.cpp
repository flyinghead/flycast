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
#include "hdd_storage.h"
#include <nowide/cstdio.hpp>

namespace hdd
{

class DiskImage : public DiskStorage
{
public:
	DiskImage(FILE *file, bool readOnly)
		: file(file), readOnly(readOnly)
	{
#ifdef _WIN32
		if (_fseeki64(file, 0, SEEK_END) == 0)
			sectorCount = _ftelli64(file) / SECTOR_SIZE;
#else
		if (fseeko(file, 0, SEEK_END) == 0)
			sectorCount = ftello(file) / SECTOR_SIZE;
#endif
	}
	~DiskImage() override {
		std::fclose(file);
	}

	bool read(u64 position, void *data, u32 size) override {
		return seek(position) && std::fread(data, 1, size, file) == size;
	}
	bool write(u64 position, const void *data, u32 size) override {
		return !readOnly && seek(position) && std::fwrite(data, 1, size, file) == size;
	}
	bool flush() override {
		return std::fflush(file) == 0;
	}
	u64 getSectorCount() const override {
		return sectorCount;
	}
	bool isReadOnly() const override {
		return readOnly;
	}

private:
	bool seek(u64 position)
	{
#ifdef _WIN32
		return _fseeki64(file, position, SEEK_SET) == 0;
#else
		return fseeko(file, position, SEEK_SET) == 0;
#endif
	}

	FILE * const file;
	const bool readOnly;
	u64 sectorCount = 0;
};

std::unique_ptr<DiskStorage> openDiskImage(const std::string& path)
{
	bool readOnly = false;
	FILE *file = nowide::fopen(path.c_str(), "rb+");
	if (file == nullptr)
	{
		readOnly = true;
		file = nowide::fopen(path.c_str(), "rb");
	}
	if (file == nullptr)
	{
		ERROR_LOG(GDROM, "HDD: can't open disk image %s", path.c_str());
		return nullptr;
	}
	auto image = std::make_unique<DiskImage>(file, readOnly);
	if (image->getSectorCount() == 0)
	{
		ERROR_LOG(GDROM, "HDD: disk image %s is empty", path.c_str());
		return nullptr;
	}
	return image;
}

}
