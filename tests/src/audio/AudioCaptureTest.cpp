#include "gtest/gtest.h"
#include "audio/audiostream.h"
#include <cstdio>
#include <vector>
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

class AudioCaptureTest : public ::testing::Test
{
protected:
	void TearDown() override
	{
		StopAudioCapture(error);
		std::remove(path.c_str());
	}

	static void writeSamples(int count)
	{
		for (int i = 0; i < count; i++)
			WriteSample((s16)i, (s16)-i);
	}

	std::vector<u8> readFile()
	{
		std::vector<u8> data;
		FILE *f = std::fopen(path.c_str(), "rb");
		if (f != nullptr)
		{
			u8 buf[4096];
			size_t len;
			while ((len = std::fread(buf, 1, sizeof(buf), f)) > 0)
				data.insert(data.end(), buf, buf + len);
			std::fclose(f);
		}
		return data;
	}

	static u32 readLe32(const std::vector<u8>& data, size_t offset) {
		return data[offset] | (data[offset + 1] << 8) | (data[offset + 2] << 16) | ((u32)data[offset + 3] << 24);
	}

	// Checks the header sizes and the first count samples
	void checkWav(const std::vector<u8>& data, u32 count)
	{
		ASSERT_GE(data.size(), 44u + count * 4);
		ASSERT_EQ(36 + count * 4, readLe32(data, 4));
		ASSERT_EQ(count * 4, readLe32(data, 40));
		for (u32 i = 0; i < count; i++)
		{
			ASSERT_EQ((u16)-(int)i, (u16)(readLe32(data, 44 + i * 4) & 0xffff)) << "left sample " << i;
			ASSERT_EQ((u16)i, (u16)(readLe32(data, 44 + i * 4) >> 16)) << "right sample " << i;
		}
	}

	const std::string path = ::testing::TempDir() + "flycast_audio_capture.wav";
	std::string error;
};

TEST_F(AudioCaptureTest, capture)
{
	writeSamples(100);	// not captured
	ASSERT_TRUE(StartAudioCapture(path, error)) << error;
	// Not a multiple of the block size
	writeSamples(SAMPLE_COUNT * 3 + 10);
	ASSERT_TRUE(StopAudioCapture(error)) << error;
	writeSamples(100);	// not captured

	std::vector<u8> data = readFile();
	ASSERT_EQ(44u + (SAMPLE_COUNT * 3 + 10) * 4, data.size());
	checkWav(data, SAMPLE_COUNT * 3 + 10);
}

TEST_F(AudioCaptureTest, stopWithoutCapture)
{
	ASSERT_TRUE(StopAudioCapture(error));
	ASSERT_TRUE(error.empty());
}

TEST_F(AudioCaptureTest, cantOpen)
{
	ASSERT_FALSE(StartAudioCapture(::testing::TempDir() + "no_such_dir/capture.wav", error));
	ASSERT_FALSE(error.empty());
	ASSERT_TRUE(StopAudioCapture(error));
}

#ifndef _WIN32
// Limits the size of the files this process can write, so that writes past it fail
class FileSizeLimit
{
public:
	FileSizeLimit(rlim_t size)
	{
		oldHandler = std::signal(SIGXFSZ, SIG_IGN);
		getrlimit(RLIMIT_FSIZE, &oldLimit);
		rlimit limit = oldLimit;
		limit.rlim_cur = size;
		setrlimit(RLIMIT_FSIZE, &limit);
	}
	~FileSizeLimit()
	{
		setrlimit(RLIMIT_FSIZE, &oldLimit);
		std::signal(SIGXFSZ, oldHandler);
	}

private:
	rlimit oldLimit;
	void (*oldHandler)(int);
};

TEST_F(AudioCaptureTest, writeError)
{
	bool started;
	bool stopped;
	{
		// Room for the header, one block, and one sample and a half
		FileSizeLimit _(44 + SAMPLE_COUNT * 4 + 6);
		started = StartAudioCapture(path, error);
		writeSamples(SAMPLE_COUNT * 4);
		stopped = StopAudioCapture(error);
	}
	ASSERT_TRUE(started);
	// The error is reported, and what was written before it is a valid file
	ASSERT_FALSE(stopped);
	ASSERT_FALSE(error.empty());
	checkWav(readFile(), SAMPLE_COUNT + 1);

	// It's only reported once and doesn't affect the next capture
	ASSERT_TRUE(StopAudioCapture(error));
	ASSERT_TRUE(StartAudioCapture(path, error)) << error;
	writeSamples(10);
	ASSERT_TRUE(StopAudioCapture(error)) << error;
	checkWav(readFile(), 10);
}

TEST_F(AudioCaptureTest, headerError)
{
	FileSizeLimit _(10);
	ASSERT_FALSE(StartAudioCapture(path, error));
	ASSERT_FALSE(error.empty());
	ASSERT_TRUE(readFile().empty());
}
#endif
