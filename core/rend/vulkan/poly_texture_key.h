#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>

struct PolyTextureKey {
	uint64_t s0, v0, s1, v1;
	bool operator==(const PolyTextureKey &o) const { return s0 == o.s0 && v0 == o.v0 && s1 == o.s1 && v1 == o.v1; }
};
struct PolyTextureKeyHash {
	size_t operator()(const PolyTextureKey &k) const
	{
		uint64_t h = k.s0 * 0x9E3779B97F4A7C15ull;
		h ^= k.v0 + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
		h ^= k.s1 + 0x8CB92BA72F3D8DD7ull + (h << 6) + (h >> 2);
		h ^= k.v1 + 0xD6E8FEB86659FD93ull + (h << 6) + (h >> 2);
		return (size_t)h;
	}
};
inline bool reuseDrawState()
{
	static const bool enabled = [] {
			const char *v = std::getenv("FLYCAST_VK_REUSE");
			return v && v[0] == '1' && v[1] == 0;
		}();
	return enabled;
}
