#pragma once

#include "types.h"
#include <cstring>

struct YuvRegion
{
	u32 first;
	u32 count;
};

// The source is non-twiddled YUV422. Only compare snapshots of equal shape.
inline YuvRegion changedYuvRows(const u8 *prev, const u8 *src, u32 pitch, u32 height)
{
	u32 first = 0;
	u32 end = height;
	if (prev != nullptr)
	{
		while (first < end && std::memcmp(prev + first * pitch, src + first * pitch, pitch) == 0)
			++first;
		while (end > first && std::memcmp(prev + (end - 1) * pitch, src + (end - 1) * pitch, pitch) == 0)
			--end;
	}
	return {first, end - first};
}
