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
#include "oslib/storage.h"
#include <nowide/utf/convert.hpp>
#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <set>
#include <unordered_map>
#include <vector>

namespace hdd
{

constexpr u32 PARTITION_START = 2048;
constexpr u32 SECTORS_PER_CLUSTER = 64;
constexpr u32 CLUSTER_SIZE = SECTORS_PER_CLUSTER * SECTOR_SIZE;
constexpr u32 FAT_COUNT = 2;
constexpr u32 FAT_ENTRIES_PER_SECTOR = SECTOR_SIZE / 4;
constexpr u32 FIRST_CLUSTER = 2;
constexpr u32 END_OF_CHAIN = 0x0fffffff;
constexpr u32 MEDIA_TYPE = 0xf8;
// 4 GB. This is also enough to always have the minimum number of clusters of a FAT32 partition
constexpr u32 FREE_CLUSTERS = 0x20000;
constexpr u32 DIR_ENTRY_SIZE = 32;
constexpr u32 MAX_DIR_ENTRIES = 65536;
constexpr u32 LFN_CHARS = 13;
constexpr u8 ATTR_VOLUME = 0x08;
constexpr u8 ATTR_DIRECTORY = 0x10;
constexpr u8 ATTR_ARCHIVE = 0x20;
constexpr u8 ATTR_LFN = 0x0f;
constexpr int MAX_DEPTH = 32;
constexpr size_t MAX_FILES = 1000000;

static void put16(u8 *p, u32 v)
{
	p[0] = (u8)v;
	p[1] = (u8)(v >> 8);
}

static void put32(u8 *p, u32 v)
{
	put16(p, v);
	put16(p + 2, v >> 16);
}

static u32 clustersFor(u64 size) {
	return (u32)((size + CLUSTER_SIZE - 1) / CLUSTER_SIZE);
}

static std::string toUpper(std::string s)
{
	for (char& c : s)
		if (c >= 'a' && c <= 'z')
			c -= 'a' - 'A';
	return s;
}

// Creates the unique 8.3 names of a directory
class ShortNames
{
public:
	// Returns the 11-character name of the directory entry
	std::string create(const std::string& name)
	{
		size_t dot = name.rfind('.');
		if (dot == 0)
			dot = std::string::npos;
		bool exact = true;
		std::string base = convert(name.substr(0, dot), 8, exact);
		std::string ext = dot == std::string::npos ? "" : convert(name.substr(dot + 1), 3, exact);
		if (base.empty())
		{
			base = "FILE";
			exact = false;
		}
		ext.resize(3, ' ');
		if (exact)
		{
			std::string shortName = base;
			shortName.resize(8, ' ');
			shortName += ext;
			if (used.insert(shortName).second)
				return shortName;
		}
		u32& index = lastIndex[base.substr(0, 6) + ext];
		while (true)
		{
			const std::string suffix = "~" + std::to_string(++index);
			std::string shortName = base.substr(0, 8 - suffix.size()) + suffix;
			shortName.resize(8, ' ');
			shortName += ext;
			if (used.insert(shortName).second)
				return shortName;
		}
	}

private:
	static std::string convert(const std::string& s, size_t maxSize, bool& exact)
	{
		std::string out;
		for (char c : toUpper(s))
		{
			if (c == ' ' || c == '.')
			{
				exact = false;
				continue;
			}
			if ((c < 'A' || c > 'Z') && (c < '0' || c > '9') && (c == '\0' || strchr("$%'-_@~`!(){}^#&", c) == nullptr))
			{
				exact = false;
				// Only replace UTF-8 sequences once
				if ((c & 0xc0) == 0x80)
					continue;
				c = '_';
			}
			out += c;
		}
		if (out.size() > maxSize)
		{
			exact = false;
			out.resize(maxSize);
		}
		return out;
	}

	std::set<std::string> used;
	std::unordered_map<std::string, u32> lastIndex;
};

class DiskFolder : public DiskStorage
{
public:
	DiskFolder(const std::string& path)
	{
		addDirectory(path, 0, 0);

		clusterCount = nextCluster - FIRST_CLUSTER + FREE_CLUSTERS;
		fatSize = (clusterCount + FIRST_CLUSTER + FAT_ENTRIES_PER_SECTOR - 1) / FAT_ENTRIES_PER_SECTOR;
		// Align the clusters
		reservedSectors = 32;
		const u32 unaligned = (reservedSectors + FAT_COUNT * fatSize) % SECTORS_PER_CLUSTER;
		if (unaligned != 0)
			reservedSectors += SECTORS_PER_CLUSTER - unaligned;
		dataStart = reservedSectors + FAT_COUNT * fatSize;
		const u64 partitionSize = dataStart + (u64)clusterCount * SECTORS_PER_CLUSTER;
		if (PARTITION_START + partitionSize > 0xffffffff)
			throw FlycastException("The folder is too big");
		partitionSectors = (u32)partitionSize;
	}

	bool read(u64 position, void *data, u32 size) override
	{
		u8 *p = (u8 *)data;
		while (size != 0)
		{
			const u64 sector = position / SECTOR_SIZE;
			const u32 offset = position % SECTOR_SIZE;
			const u32 length = std::min(size, SECTOR_SIZE - offset);
			if (offset == 0 && length == SECTOR_SIZE)
			{
				if (!readSector(sector, p))
					return false;
			}
			else
			{
				Sector buffer;
				if (!readSector(sector, buffer.data()))
					return false;
				memcpy(p, &buffer[offset], length);
			}
			p += length;
			position += length;
			size -= length;
		}
		return true;
	}

	bool write(u64 position, const void *data, u32 size) override
	{
		const u8 *p = (const u8 *)data;
		while (size != 0)
		{
			const u64 sector = position / SECTOR_SIZE;
			const u32 offset = position % SECTOR_SIZE;
			const u32 length = std::min(size, SECTOR_SIZE - offset);
			auto it = written.find(sector);
			if (it == written.end())
			{
				Sector buffer;
				if (length != SECTOR_SIZE && !readSector(sector, buffer.data()))
					return false;
				it = written.emplace(sector, buffer).first;
			}
			memcpy(&it->second[offset], p, length);
			p += length;
			position += length;
			size -= length;
		}
		return true;
	}

	bool flush() override {
		return true;
	}
	u64 getSectorCount() const override {
		return (u64)PARTITION_START + partitionSectors;
	}
	bool isReadOnly() const override {
		return false;
	}

private:
	using Sector = std::array<u8, SECTOR_SIZE>;

	// Contiguous clusters used by a file or directory
	struct Extent
	{
		u32 firstCluster;
		u32 clusterCount;
		std::string path;			// files only
		u64 size;					// files only
		std::vector<u8> content;	// directories only
	};

	struct Entry
	{
		hostfs::FileInfo info;
		std::u16string longName;	// empty if the short name is enough
		std::string shortName;

		u32 slots() const {
			return 1 + (u32)((longName.size() + LFN_CHARS - 1) / LFN_CHARS);
		}
	};

	size_t addExtent(u32 clusters)
	{
		if (clusters > 0xffffffff / SECTORS_PER_CLUSTER - nextCluster)
			throw FlycastException("The folder is too big");
		extents.push_back({ nextCluster, clusters });
		nextCluster += clusters;
		return extents.size() - 1;
	}

	std::vector<Entry> listDirectory(const std::string& path, bool root, u32 usedSlots)
	{
		std::vector<hostfs::FileInfo> files;
		try {
			files = hostfs::storage().listContent(path);
		} catch (const hostfs::StorageException& e) {
			if (root)
				throw;
			WARN_LOG(GDROM, "HDD: %s ignored: %s", path.c_str(), e.what());
		}
		std::sort(files.begin(), files.end(), [](const hostfs::FileInfo& a, const hostfs::FileInfo& b) {
			return a.name < b.name;
		});
		std::vector<Entry> entries;
		std::set<std::string> names;
		ShortNames shortNames;
		for (const hostfs::FileInfo& file : files)
		{
			Entry entry;
			entry.info = file;
			try {
				const hostfs::FileInfo info = hostfs::storage().getFileInfo(file.path);
				entry.info.size = info.size;
				entry.info.updateTime = info.updateTime;
			} catch (const hostfs::StorageException& e) {
				WARN_LOG(GDROM, "HDD: %s ignored: %s", file.path.c_str(), e.what());
				continue;
			}
			const char *error = nullptr;
			const std::string& name = file.name;
			entry.longName = nowide::utf::convert_string<char16_t>(name.data(), name.data() + name.size());
			if (name.find_first_of("\\/:*?\"<>|") != std::string::npos
					|| std::any_of(name.begin(), name.end(), [](char c) { return (u8)c < ' '; })
					|| name.empty() || name.back() == '.' || name.back() == ' ' || entry.longName.size() > 255)
				error = "invalid name for a FAT disk";
			else if (!file.isDirectory && (u64)entry.info.size > 0xffffffff)
				error = "file too big for a FAT disk";
			else if (!names.insert(toUpper(name)).second)
				error = "another file has the same name with a different case";
			else if (usedSlots + entry.slots() > MAX_DIR_ENTRIES)
				error = "too many files in this folder";
			if (error != nullptr)
			{
				WARN_LOG(GDROM, "HDD: %s ignored: %s", file.path.c_str(), error);
				continue;
			}
			if (++fileCount > MAX_FILES)
				throw FlycastException("Too many files");
			entry.shortName = shortNames.create(name);
			std::string displayName = entry.shortName.substr(0, 8);
			displayName.erase(displayName.find_last_not_of(' ') + 1);
			if (entry.shortName[8] != ' ')
			{
				displayName += '.' + entry.shortName.substr(8);
				displayName.erase(displayName.find_last_not_of(' ') + 1);
			}
			if (displayName == name)
				entry.longName.clear();
			usedSlots += entry.slots();
			entries.push_back(std::move(entry));
		}
		return entries;
	}

	static void setShortEntry(u8 *p, const char *name, u8 attributes, u32 cluster, u32 size, u64 updateTime)
	{
		memcpy(p, name, 11);
		p[11] = attributes;
		u32 date = (1 << 5) | 1;	// 1980-01-01
		u32 time = 0;
		const time_t t = (time_t)updateTime;
		const tm *local = std::localtime(&t);
		if (local != nullptr && local->tm_year >= 80 && local->tm_year <= 207)
		{
			date = ((local->tm_year - 80) << 9) | ((local->tm_mon + 1) << 5) | local->tm_mday;
			time = (local->tm_hour << 11) | (local->tm_min << 5) | (std::min(local->tm_sec, 59) / 2);
		}
		put16(p + 14, time);
		put16(p + 16, date);
		put16(p + 18, date);
		put16(p + 20, cluster >> 16);
		put16(p + 22, time);
		put16(p + 24, date);
		put16(p + 26, cluster);
		put32(p + 28, size);
	}

	static void setLongEntries(u8 *p, const Entry& entry)
	{
		u8 checksum = 0;
		for (char c : entry.shortName)
			checksum = ((checksum & 1) << 7) + (checksum >> 1) + (u8)c;
		const u32 count = entry.slots() - 1;
		// Last part first
		for (u32 i = count; i > 0; i--, p += DIR_ENTRY_SIZE)
		{
			p[0] = i | (i == count ? 0x40 : 0);
			p[11] = ATTR_LFN;
			p[13] = checksum;
			for (u32 c = 0; c < LFN_CHARS; c++)
			{
				const size_t index = (i - 1) * LFN_CHARS + c;
				const u16 v = index < entry.longName.size() ? entry.longName[index]
						: index == entry.longName.size() ? 0 : 0xffff;
				put16(p + (c < 5 ? 1 + c * 2 : c < 11 ? 14 + (c - 5) * 2 : 28 + (c - 11) * 2), v);
			}
		}
	}

	// Returns the first cluster of the directory
	u32 addDirectory(const std::string& path, u32 parentCluster, int depth)
	{
		const bool root = depth == 0;
		const u32 specialEntries = root ? 1 : 2;
		std::vector<Entry> entries;
		if (depth < MAX_DEPTH)
			entries = listDirectory(path, root, specialEntries);
		else
			WARN_LOG(GDROM, "HDD: content of %s ignored: too many nested folders", path.c_str());
		u32 slots = specialEntries;
		for (const Entry& entry : entries)
			slots += entry.slots();

		const u32 clusters = clustersFor((u64)slots * DIR_ENTRY_SIZE);
		const size_t extent = addExtent(clusters);
		const u32 firstCluster = extents[extent].firstCluster;
		std::vector<u8> content(clusters * CLUSTER_SIZE);
		u8 *p = content.data();
		if (root)
		{
			setShortEntry(p, "FLYCAST    ", ATTR_VOLUME, 0, 0, 0);
			p += DIR_ENTRY_SIZE;
		}
		else
		{
			setShortEntry(p, ".          ", ATTR_DIRECTORY, firstCluster, 0, 0);
			p += DIR_ENTRY_SIZE;
			// 0 if the parent is the root directory
			setShortEntry(p, "..         ", ATTR_DIRECTORY, parentCluster, 0, 0);
			p += DIR_ENTRY_SIZE;
		}
		for (const Entry& entry : entries)
		{
			u32 cluster = 0;
			if (entry.info.isDirectory)
			{
				cluster = addDirectory(entry.info.path, root ? 0 : firstCluster, depth + 1);
			}
			else if (entry.info.size != 0)
			{
				Extent& file = extents[addExtent(clustersFor(entry.info.size))];
				file.path = entry.info.path;
				file.size = entry.info.size;
				cluster = file.firstCluster;
			}
			setLongEntries(p, entry);
			p += (entry.slots() - 1) * DIR_ENTRY_SIZE;
			setShortEntry(p, entry.shortName.c_str(), entry.info.isDirectory ? ATTR_DIRECTORY : ATTR_ARCHIVE,
					cluster, entry.info.isDirectory ? 0 : (u32)entry.info.size, entry.info.updateTime);
			p += DIR_ENTRY_SIZE;
		}
		extents[extent].content = std::move(content);

		return firstCluster;
	}

	const Extent *findExtent(u32 cluster) const
	{
		auto it = std::upper_bound(extents.begin(), extents.end(), cluster, [](u32 cluster, const Extent& extent) {
			return cluster < extent.firstCluster;
		});
		if (it == extents.begin())
			return nullptr;
		--it;
		return cluster - it->firstCluster < it->clusterCount ? &*it : nullptr;
	}

	void getPartitionTable(u8 *p) const
	{
		u8 *partition = p + 446;
		// CHS addresses aren't used
		put32(partition, 0xfffffe00);
		partition[4] = 0x0c;	// FAT32 LBA
		partition[5] = 0xfe;
		partition[6] = partition[7] = 0xff;
		put32(partition + 8, PARTITION_START);
		put32(partition + 12, partitionSectors);
		put16(p + 510, 0xaa55);
	}

	void getBootSector(u8 *p) const
	{
		memcpy(p, "\xeb\x58\x90" "FLYCAST ", 11);
		put16(p + 11, SECTOR_SIZE);
		p[13] = SECTORS_PER_CLUSTER;
		put16(p + 14, reservedSectors);
		p[16] = FAT_COUNT;
		p[21] = MEDIA_TYPE;
		put16(p + 24, 63);		// sectors per track
		put16(p + 26, 255);		// heads
		put32(p + 28, PARTITION_START);
		put32(p + 32, partitionSectors);
		put32(p + 36, fatSize);
		put32(p + 44, FIRST_CLUSTER);	// root directory
		put16(p + 48, 1);		// FS info sector
		put16(p + 50, 6);		// backup boot sector
		p[64] = 0x80;			// drive number
		p[66] = 0x29;
		put32(p + 67, 0xf1ca57);	// serial number
		memcpy(p + 71, "FLYCAST    FAT32   ", 19);
		put16(p + 510, 0xaa55);
	}

	void getInfoSector(u8 *p) const
	{
		put32(p, 0x41615252);
		put32(p + 484, 0x61417272);
		put32(p + 488, FREE_CLUSTERS);
		put32(p + 492, nextCluster);
		put16(p + 510, 0xaa55);
	}

	void getFatSector(u32 sector, u8 *p) const
	{
		u32 cluster = sector * FAT_ENTRIES_PER_SECTOR;
		const Extent *extent = nullptr;
		for (u32 i = 0; i < FAT_ENTRIES_PER_SECTOR; i++, cluster++)
		{
			if (cluster < FIRST_CLUSTER)
			{
				put32(p + i * 4, cluster == 0 ? 0x0fffff00 | MEDIA_TYPE : END_OF_CHAIN);
				continue;
			}
			if (cluster >= nextCluster)
				break;
			if (extent == nullptr || cluster - extent->firstCluster >= extent->clusterCount)
				extent = findExtent(cluster);
			const bool last = cluster == extent->firstCluster + extent->clusterCount - 1;
			put32(p + i * 4, last ? END_OF_CHAIN : cluster + 1);
		}
	}

	bool readFile(const Extent& extent, u64 offset, u8 *p)
	{
		if (offset >= extent.size)
			return true;
		if (openedExtent != &extent)
		{
			openedExtent = nullptr;
			file.reset(hostfs::storage().openFile(extent.path, "rb"));
			if (file == nullptr)
			{
				ERROR_LOG(GDROM, "HDD: can't open %s", extent.path.c_str());
				return false;
			}
			openedExtent = &extent;
			filePosition = 0;
		}
		if (filePosition != offset && file->seek(offset, SEEK_SET) != 0)
		{
			openedExtent = nullptr;
			return false;
		}
		const size_t length = (size_t)std::min<u64>(SECTOR_SIZE, extent.size - offset);
		if (file->read(p, 1, length) != length)
		{
			ERROR_LOG(GDROM, "HDD: can't read %s. Has it been modified?", extent.path.c_str());
			openedExtent = nullptr;
			return false;
		}
		filePosition = offset + length;
		return true;
	}

	bool readSector(u64 sector, u8 *p)
	{
		if (!written.empty())
		{
			auto it = written.find(sector);
			if (it != written.end())
			{
				memcpy(p, it->second.data(), SECTOR_SIZE);
				return true;
			}
		}
		memset(p, 0, SECTOR_SIZE);
		if (sector < PARTITION_START)
		{
			if (sector == 0)
				getPartitionTable(p);
			return true;
		}
		const u32 index = (u32)(sector - PARTITION_START);
		if (index < reservedSectors)
		{
			switch (index)
			{
			case 0:
			case 6:
				getBootSector(p);
				break;
			case 1:
			case 7:
				getInfoSector(p);
				break;
			case 2:
			case 8:
				put16(p + 510, 0xaa55);
				break;
			}
			return true;
		}
		if (index < dataStart)
		{
			getFatSector((index - reservedSectors) % fatSize, p);
			return true;
		}
		const Extent *extent = findExtent((index - dataStart) / SECTORS_PER_CLUSTER + FIRST_CLUSTER);
		if (extent == nullptr)
			// Free space
			return true;
		const u64 offset = (u64)(index - dataStart) * SECTOR_SIZE - (u64)(extent->firstCluster - FIRST_CLUSTER) * CLUSTER_SIZE;
		if (extent->content.empty())
			return readFile(*extent, offset, p);
		memcpy(p, &extent->content[(size_t)offset], SECTOR_SIZE);
		return true;
	}

	std::vector<Extent> extents;	// sorted by cluster
	u32 nextCluster = FIRST_CLUSTER;
	size_t fileCount = 0;
	u32 clusterCount;
	u32 fatSize;
	u32 reservedSectors;
	u32 dataStart;
	u32 partitionSectors;
	std::unordered_map<u64, Sector> written;
	// Last file read
	std::unique_ptr<hostfs::File> file;
	const Extent *openedExtent = nullptr;
	u64 filePosition = 0;
};

std::unique_ptr<DiskStorage> openDiskFolder(const std::string& path)
{
	try {
		return std::make_unique<DiskFolder>(path);
	} catch (const FlycastException& e) {
		ERROR_LOG(GDROM, "HDD: can't use folder %s: %s", path.c_str(), e.what());
		return nullptr;
	}
}

}
