#pragma once
#include "types.h"
#include "stdclass.h"
#include "hw/pvr/ta_ctx.h"
#include <cctype>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

namespace pipeline_history {

struct Rec { u32 listType, sort, pass, gpuPalette, dithering, tsp, tcw, pcw, isp, tileclip, tsp1, tcw1; };

inline bool on()
{
	static const bool enabled = [] {
			const char *v = std::getenv("FLYCAST_VK_HISTORY");
			return v && v[0] == '1' && v[1] == 0;
		}();
	return enabled && settings.platform.isConsole();
}

inline std::string fileFor(int kind)
{
	const std::string &id = settings.content.gameId;
	if (id.empty())
		return "";
	std::string safe;
	for (char c : id)
		safe += (std::isalnum((unsigned char)c) || c == '-' || c == '_') ? c : '_';
	return get_writable_data_path("vk-polygons-v1-" + safe + (kind ? "-oit" : "-tri") + ".txt");
}

inline std::string line(const Rec &r)
{
	char b[160];
	std::snprintf(b, sizeof(b), "%x %x %x %x %x %08x %08x %08x %08x %08x %08x %08x", r.listType, r.sort, r.pass,
			r.gpuPalette, r.dithering, r.tsp, r.tcw, r.pcw, r.isp, r.tileclip, r.tsp1, r.tcw1);
	return b;
}

inline Rec fromPoly(u32 listType, u32 sort, u32 pass, u32 gpuPalette, u32 dithering, const PolyParam &pp)
{
	return Rec { listType, sort, pass, gpuPalette, dithering, pp.tsp.full, pp.tcw.full, pp.pcw.full, pp.isp.full,
				 pp.tileclip, pp.tsp1.full, pp.tcw1.full };
}

// Store polygon words only. Never deserialize pointers, host handles or shader binaries.
class History
{
	static constexpr size_t limit = 512;
	std::string path;
	std::set<std::string> seen;
	size_t lines = 0;
	bool writable = true;

	static bool valid(const Rec& r, bool oit)
	{
		if (r.gpuPalette > 2 || r.sort > 1 || r.dithering > 1 || r.pass > 2)
			return false;
		if (r.listType != ListType_Opaque && r.listType != ListType_Punch_Through && r.listType != ListType_Translucent)
			return false;
		if (!oit)
			return r.pass == 0;
		return !r.dithering && (r.pass != 2 || r.listType == ListType_Translucent);
	}

public:
	template<typename Create>
	void warm(bool oit, Create create)
	{
		std::string next = fileFor(oit);
		if (next == path)
			return;
		path = next;
		seen.clear();
		lines = 0;
		writable = true;
		if (path.empty())
			return;
		FILE *file = std::fopen(path.c_str(), "r");
		if (!file)
			return;
		char buf[160];
		while (lines < limit && std::fgets(buf, sizeof(buf), file))
		{
			++lines;
			Rec r{};
			std::istringstream input(buf);
			if (!(input >> std::hex >> r.listType >> r.sort >> r.pass >> r.gpuPalette >> r.dithering
					>> r.tsp >> r.tcw >> r.pcw >> r.isp >> r.tileclip >> r.tsp1 >> r.tcw1)
					|| !valid(r, oit) || !std::strchr(buf, '\n') || line(r) != std::string(buf, std::strcspn(buf, "\r\n")))
				continue;
			if (!seen.insert(line(r)).second)
				continue;
			PolyParam pp;
			pp.init();
			pp.tsp.full = r.tsp;
			pp.tcw.full = r.tcw;
			pp.pcw.full = r.pcw;
			pp.isp.full = r.isp;
			pp.tileclip = r.tileclip;
			pp.tsp1.full = r.tsp1;
			pp.tcw1.full = r.tcw1;
			pp.projMatrix = -1;
			create(r, pp);
		}
		std::fclose(file);
	}

	void record(bool oit, const Rec& r)
	{
		if (!writable || path.empty() || lines >= limit || !valid(r, oit))
			return;
		std::string key = line(r);
		if (!seen.insert(key).second)
			return;
		FILE *file = std::fopen(path.c_str(), "a");
		if (!file)
		{
			writable = false;
			return;
		}
		++lines;
		bool ok = std::fprintf(file, "%s\n", key.c_str()) > 0;
		writable = std::fclose(file) == 0 && ok;
	}
};
} // namespace pipeline_history
