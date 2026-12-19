#include "gtest/gtest.h"
#include "archive/rzip.h"
#include <cstring>
#include <vector>

namespace
{
class MemoryFile : public hostfs::File
{
public:
	explicit MemoryFile(std::vector<u8>& bytes) : bytes(bytes) {}

	size_t read(void *buffer, size_t width, size_t count) override
	{
		if (width == 0 || count > (bytes.size() - pos) / width)
			return 0;
		std::memcpy(buffer, bytes.data() + pos, width * count);
		pos += width * count;
		return count;
	}
	size_t write(const void *buffer, size_t width, size_t count) override
	{
		if (pos + width * count > bytes.size())
			bytes.resize(pos + width * count);
		std::memcpy(bytes.data() + pos, buffer, width * count);
		pos += width * count;
		return count;
	}
	s64 tell() override { return pos; }
	int seek(s64 at, int whence) override
	{
		if (whence == SEEK_CUR)
			at += pos;
		else if (whence == SEEK_END)
			at += bytes.size();
		if (at < 0 || (size_t)at > bytes.size())
			return -1;
		pos = (size_t)at;
		return 0;
	}
	char *gets(char *, int) override { return nullptr; }
	s64 size() override { return bytes.size(); }
	int eof() override { return pos == bytes.size(); }
	int error() override { return 0; }

private:
	std::vector<u8>& bytes;
	size_t pos = 0;
};

void checkSnapshot(size_t length, size_t split, bool partial, bool truncated, bool legacy = false)
{
	std::vector<u8> data(length);
	for (size_t i = 0; i < length; i++)
		data[i] = (u8)((i * 13 + (i >> 13) + (i >> 20)) & 255);

	std::vector<u8> bytes;
	RZipFile writer;
	ASSERT_TRUE(writer.Open(new MemoryFile(bytes), true));
	if (split != 0)
		ASSERT_EQ(writer.Write(data.data(), split), split);
	ASSERT_EQ(writer.Write(data.data() + split, length - split), length - split);
	writer.Close();
	ASSERT_GT(bytes.size(), 20u);
	if (legacy)
	{
		// 32-bit writers used a four-byte length after the 12-byte prefix.
		bytes.erase(bytes.begin() + 16, bytes.begin() + 20);
	}
	if (truncated)
		bytes.pop_back();

	RZipFile reader;
	ASSERT_TRUE(reader.Open(new MemoryFile(bytes), false));
	ASSERT_EQ(reader.Size(), length);
	std::vector<u8> decoded(length);
	const size_t offset = partial ? 19 : 0;
	if (partial)
		ASSERT_EQ(reader.Read(decoded.data(), offset), offset);
	const auto n = reader.Read(decoded.data() + offset, length - offset);
	if (truncated)
		EXPECT_LT(n, length);
	else
	{
		ASSERT_EQ(n, length - offset);
		EXPECT_EQ(decoded, data);
	}
}
}

TEST(RZipTest, WholeSnapshot)
{
	checkSnapshot(4_MB, 0, false, false);
	checkSnapshot(9_MB + 123, 0, false, false);
	checkSnapshot(6_MB + 97, 0, false, false, true);
}

TEST(RZipTest, StreamingAndShortInteriorChunks)
{
	checkSnapshot(1_MB + 3, 0, false, false);
	checkSnapshot(5_MB + 123, 0, true, false);
	checkSnapshot(5_MB + 123, 1_MB + 11, false, false);
}

TEST(RZipTest, TruncatedSnapshot)
{
	checkSnapshot(5_MB + 123, 0, false, true);
}
