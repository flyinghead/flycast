/*
	Copyright 2020 flyinghead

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
#include "rzip.h"
#include "util/worker_thread.h"
#include <array>
#include <zlib.h>

#include <cstring>
#include <new>

const u8 RZipHeader[8] = { '#', 'R', 'Z', 'I', 'P', 'v', 1, '#' };
constexpr u32 MaxChunkSize = 64_MB;

bool RZipFile::Open(hostfs::File *file, bool write)
{
	verify(this->file == nullptr);
	verify(file != nullptr);
	startOffset = file->tell();
	if (!write)
	{
		u8 header[sizeof(RZipHeader)];
		if (file->read(header, sizeof(header), 1) != 1
			|| memcmp(header, RZipHeader, sizeof(header))
			|| file->read(&maxChunkSize, sizeof(maxChunkSize), 1) != 1
			|| file->read(&size, sizeof(size), 1) != 1)
		{
			file->seek(startOffset, SEEK_SET);
			return false;
		}
		// savestates created on 32-bit platforms used to have a 32-bit size
		if (size >> 32 != 0)
		{
			size &= 0xffffffff;
			file->seek(-4, SEEK_CUR);
		}
		if (maxChunkSize == 0 || maxChunkSize > MaxChunkSize)
		{
			file->seek(startOffset, SEEK_SET);
			return false;
		}
		try {
			chunk = new u8[maxChunkSize];
		} catch (const std::bad_alloc&) {
			file->seek(startOffset, SEEK_SET);
			return false;
		}
		chunkIndex = 0;
		chunkSize = 0;
	}
	else
	{
		maxChunkSize = 1_MB;
		if (file->write(RZipHeader, sizeof(RZipHeader), 1) != 1
			|| file->write(&maxChunkSize, sizeof(maxChunkSize), 1) != 1
			|| file->write(&size, sizeof(size), 1) != 1)
		{
			file->seek(startOffset, SEEK_SET);
			return false;
		}
	}
	this->write = write;
	this->file = file;
	return true;
}

bool RZipFile::Open(const std::string& path, bool write)
{
	hostfs::File *f = hostfs::storage().openFile(path.c_str(), write ? "wb" : "rb");
	if (f == nullptr)
		return false;
	if (!Open(f, write)) {
		Close();
		return false;
	}
	return true;
}

void RZipFile::Close()
{
	if (file != nullptr)
	{
		if (write)
		{
			file->seek(startOffset + sizeof(RZipHeader) + sizeof(maxChunkSize), SEEK_SET);
			file->write(&size, sizeof(size), 1);
		}
		delete file;
		file = nullptr;
		if (chunk != nullptr)
		{
			delete [] chunk;
			chunk = nullptr;
		}
	}
}

// Regular savestates consist of independent 1 MiB zlib streams. Read on
// the calling thread and inflate directly into disjoint output ranges.
static bool unpackSnapshot(hostfs::File *file, u8 *dst, size_t length)
{
	constexpr u32 block = 1_MB;
	struct Lane
	{
		std::unique_ptr<u8[]> bytes{new u8[compressBound(1_MB)]};
		std::future<bool> result;
		WorkerThread worker{"State inflate"}; // joins before bytes are freed

		bool finish() { return !result.valid() || result.get(); }
	};
	std::array<Lane, 3> lanes;
	lanes[0].worker.start();
	lanes[1].worker.start();

	unsigned next = 0;
	while (length != 0)
	{
		auto& lane = lanes[next++ % lanes.size()];
		if (!lane.finish())
			return false;
		u32 packed;
		if (file->read(&packed, sizeof(packed), 1) != 1 || packed == 0
				|| packed > compressBound(block) || file->read(lane.bytes.get(), packed, 1) != 1)
			return false;
		const u32 count = (u32)std::min<size_t>(length, block);
		auto inflatePart = [src = lane.bytes.get(), packed, dst, count] {
			uLongf n = count;
			return uncompress(dst, &n, src, packed) == Z_OK && n == count;
		};
		if (&lane == &lanes.back())
		{
			if (!inflatePart())
				return false;
		}
		else
			lane.result = lane.worker.runFuture(inflatePart);
		length -= count;
		dst += count;
	}
	return lanes[0].finish() && lanes[1].finish();
}

size_t RZipFile::Read(void *data, size_t length)
{
	verify(file != nullptr);
	verify(!write);

	u8 *p = (u8 *)data;
	if (maxChunkSize == 1_MB && length >= 4_MB && length == size && chunkSize == 0)
	{
		const s64 start = file->tell();
		if (start >= 0 && file->seek(start, SEEK_SET) == 0)
		{
			try {
				if (unpackSnapshot(file, p, length))
					return length;
			} catch (const std::system_error&) {
				// Worker threads unavailable.
			} catch (const std::bad_alloc&) {
				// Retry with only the original one-block buffer.
			}
			// A valid stream may also contain short interior chunks.
			if (file->seek(start, SEEK_SET) != 0 || file->tell() != start)
				return 0;
		}
	}
	size_t rv = 0;
	while (rv < length)
	{
		if (chunkIndex == chunkSize)
		{
			chunkSize = 0;
			chunkIndex = 0;
			u32 zippedSize;
			if (file->read(&zippedSize, sizeof(zippedSize), 1) != 1)
				break;
			if (zippedSize == 0)
				continue;
			const u64 maxZippedSize = (u64)maxChunkSize
					+ maxChunkSize / 1000 + 12;
			if (zippedSize > maxZippedSize)
				break;
			u8 *zipped;
			try {
				zipped = new u8[zippedSize];
			} catch (const std::bad_alloc&) {
				break;
			}
			if (file->read(zipped, zippedSize, 1) != 1)
			{
				delete [] zipped;
				break;
			}
			uLongf tl = maxChunkSize;
			if (uncompress(chunk, &tl, zipped, zippedSize) != Z_OK)
			{
				delete [] zipped;
				break;
			}
			delete [] zipped;
			chunkSize = (u32)tl;
		}
		u32 l = std::min(chunkSize - chunkIndex, (u32)(length - rv));
		memcpy(p, chunk + chunkIndex, l);
		p += l;
		chunkIndex += l;
		rv += l;
	}

	return rv;
}

size_t RZipFile::Write(const void *data, size_t length)
{
	verify(file != nullptr);
	verify(write);

	size += length;
	const u8 *p = (const u8 *)data;
	// compression output buffer must be 0.1% larger + 12 bytes
	uLongf maxZippedSize = maxChunkSize + maxChunkSize / 1000 + 12;
	u8 *zipped = new u8[maxZippedSize];
	size_t rv = 0;
	while (rv < length)
	{
		uLongf zippedSize = maxZippedSize;
		uLongf uncompressedSize = std::min(maxChunkSize, (u32)(length - rv));
		u32 rc = compress(zipped, &zippedSize, p, uncompressedSize);
		if (rc != Z_OK)
		{
			WARN_LOG(SAVESTATE, "Compression error: %d", rc);
			break;
		}
		u32 sz = (u32)zippedSize;
		if (file->write(&sz, sizeof(sz), 1) != 1
			|| file->write(zipped, zippedSize, 1) != 1)
		{
			rv = 0;
			break;
		}
		p += uncompressedSize;
		rv += uncompressedSize;
	}
	delete [] zipped;
	
	return rv;
}
