#include "gtest/gtest.h"
#include "types.h"
#include "hw/gdrom/hdd_storage.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <vector>

namespace fs = std::filesystem;

class HddFolderTest : public ::testing::Test
{
protected:
	struct File
	{
		bool directory;
		u32 cluster;
		u32 size;
		std::string shortName;
	};
	using Directory = std::map<std::u16string, File>;

	void SetUp() override
	{
		root = fs::temp_directory_path() / "flycast_hdd_folder_test";
		fs::remove_all(root);
		fs::create_directories(root / "GAMES" / "A game with a long name (Europe)");
		create("README.TXT", 5);
		create("empty.bin", 0);
		create("exactly13char", 32768);
		create("GAMES/A game with a long name (Europe)/track03.bin", 200001);
		for (int i = 0; i < 20; i++)
			create("GAMES/similar name " + std::to_string(i) + ".txt", i + 1);
	}

	void TearDown() override {
		fs::remove_all(root);
	}

	static u8 pattern(size_t i) {
		return (u8)(i * 7 + (i >> 8) * 3 + (i >> 16));
	}
	void create(const std::string& name, size_t size)
	{
		std::vector<char> data(size);
		for (size_t i = 0; i < size; i++)
			data[i] = pattern(i);
		std::ofstream(root / name, std::ios::binary).write(data.data(), size);
	}

	void open()
	{
		disk = hdd::openDiskFolder(root.string());
		ASSERT_NE(nullptr, disk);
		std::vector<u8> mbr = read(0, 512);
		ASSERT_EQ(0xaa55u, get16(&mbr[510]));
		ASSERT_EQ(0x0c, mbr[446 + 4]);
		partition = get32(&mbr[446 + 8]);
		ASSERT_EQ(disk->getSectorCount(), (u64)partition + get32(&mbr[446 + 12]));
		std::vector<u8> boot = read(partition, 512);
		ASSERT_EQ(0xaa55u, get16(&boot[510]));
		ASSERT_EQ(0, memcmp(&boot[82], "FAT32   ", 8));
		clusterSectors = boot[13];
		fat = partition + get16(&boot[14]);
		data = fat + boot[16] * get32(&boot[36]);
		rootCluster = get32(&boot[44]);
	}

	static u32 get16(const u8 *p) {
		return p[0] | (p[1] << 8);
	}
	static u32 get32(const u8 *p) {
		return get16(p) | (get16(p + 2) << 16);
	}
	std::vector<u8> read(u64 sector, u32 size)
	{
		std::vector<u8> v(size);
		EXPECT_TRUE(disk->read(sector * 512, v.data(), size));
		return v;
	}
	std::vector<u8> readChain(u32 cluster)
	{
		std::vector<u8> content;
		while (cluster < 0x0ffffff8)
		{
			EXPECT_GE(cluster, 2u);
			if (cluster < 2)
				break;
			std::vector<u8> v = read(data + (u64)(cluster - 2) * clusterSectors, clusterSectors * 512);
			content.insert(content.end(), v.begin(), v.end());
			cluster = get32(&read(fat + cluster / 128, 512)[cluster % 128 * 4]);
		}
		return content;
	}
	Directory readDirectory(u32 cluster)
	{
		Directory dir;
		std::u16string longName;
		const std::vector<u8> content = readChain(cluster);
		for (size_t i = 0; i < content.size() && content[i] != 0; i += 32)
		{
			const u8 *p = &content[i];
			if (p[11] == 0x0f)
			{
				std::u16string part;
				for (int c = 0; c < 13; c++)
				{
					char16_t v = get16(p + (c < 5 ? 1 + c * 2 : c < 11 ? 4 + c * 2 : 6 + c * 2));
					if (v == 0)
						break;
					part += v;
				}
				longName = part + longName;
				continue;
			}
			std::string shortName((const char *)p, 11);
			if (longName.empty())
				longName.assign(shortName.begin(), shortName.end());
			dir[longName] = { (p[11] & 0x10) != 0, get16(p + 26) | (get16(p + 20) << 16), get32(p + 28), shortName };
			longName.clear();
		}
		return dir;
	}
	void checkFile(const File& file, size_t size)
	{
		ASSERT_FALSE(file.directory);
		ASSERT_EQ(size, file.size);
		if (size == 0) {
			ASSERT_EQ(0u, file.cluster);
			return;
		}
		const std::vector<u8> content = readChain(file.cluster);
		ASSERT_EQ((size + 32767) / 32768 * 32768, content.size());
		for (size_t i = 0; i < size; i++)
			ASSERT_EQ(pattern(i), content[i]) << "offset " << i;
		for (size_t i = size; i < content.size(); i++)
			ASSERT_EQ(0, content[i]) << "offset " << i;
	}

	fs::path root;
	std::unique_ptr<hdd::DiskStorage> disk;
	u32 partition = 0;
	u32 clusterSectors = 0;
	u32 fat = 0;
	u32 data = 0;
	u32 rootCluster = 0;
};

TEST_F(HddFolderTest, Read)
{
	open();
	Directory dir = readDirectory(rootCluster);
	ASSERT_EQ(5u, dir.size());	// with the volume label
	ASSERT_EQ(1u, dir.count(u"README  TXT"));
	checkFile(dir[u"README  TXT"], 5);
	checkFile(dir[u"empty.bin"], 0);
	checkFile(dir[u"exactly13char"], 32768);
	ASSERT_TRUE(dir[u"GAMES      "].directory);

	Directory games = readDirectory(dir[u"GAMES      "].cluster);
	ASSERT_EQ(23u, games.size());	// with . and ..
	ASSERT_EQ(0u, games[u"..         "].cluster);
	std::map<std::string, int> shortNames;
	for (const auto& [name, file] : games)
		ASSERT_EQ(1, ++shortNames[file.shortName]) << file.shortName;
	checkFile(games[u"similar name 19.txt"], 20);

	Directory game = readDirectory(games[u"A game with a long name (Europe)"].cluster);
	checkFile(game[u"track03.bin"], 200001);
}

TEST_F(HddFolderTest, WritesAreNotSaved)
{
	open();
	Directory dir = readDirectory(rootCluster);
	const u64 position = (data + (u64)(dir[u"README  TXT"].cluster - 2) * clusterSectors) * 512;
	// Not aligned to a sector
	std::vector<u8> v(1000, 0xaa);
	ASSERT_TRUE(disk->write(position + 2, v.data(), v.size()));
	v = readChain(dir[u"README  TXT"].cluster);
	ASSERT_EQ(pattern(1), v[1]);
	ASSERT_EQ(0xaa, v[2]);
	ASSERT_EQ(0xaa, v[1001]);
	ASSERT_EQ(0, v[1002]);

	open();
	checkFile(dir[u"README  TXT"], 5);
	ASSERT_EQ(5u, fs::file_size(root / "README.TXT"));
}

TEST_F(HddFolderTest, MissingFolder)
{
	ASSERT_EQ(nullptr, hdd::openDiskFolder((root / "missing").string()));
}
