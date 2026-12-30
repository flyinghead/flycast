#pragma once
#include "common.h"
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

// One worker for the mounted image. Keep the queue lock out of track I/O.
// A direct-mapped cache bounds both storage and eviction work.
class DiscReadAhead
{
	struct Sector
	{
		u32 fad = ~0u;
		u8 bytes[2448]{};
		u8 subcode[96]{};
		SectorFormat format{};
		SubcodeFormat sub = SUBFMT_NONE;
	};
	static constexpr u32 capacity = 2048;
	static constexpr u32 window = 256;
	Disc& image;
	std::unique_ptr<Sector[]> cache{new Sector[capacity]};
	std::mutex mutex;
	std::condition_variable cv;
	u32 next = 0, end = 0;
	bool stopping = false;
	std::thread worker;

	void run()
	{
		std::unique_lock<std::mutex> lock(mutex);
		while (!stopping)
		{
			cv.wait(lock, [this] { return stopping || next < end; });
			if (stopping)
				break;
			Sector item;
			item.fad = next++;
			if (cache[item.fad % capacity].fad == item.fad)
				continue;
			lock.unlock();
			bool ok = false;
			try {
				ok = image.readSector(item.fad, item.bytes, &item.format, item.subcode, &item.sub);
			} catch (...) {
				// Retry synchronously only if the guest asks for this sector.
			}
			lock.lock();
			if (ok)
				cache[item.fad % capacity] = item;
			else if (next == item.fad + 1)
				end = next;
		}
	}

public:
	explicit DiscReadAhead(Disc& disc) : image(disc), worker(&DiscReadAhead::run, this) {}
	~DiscReadAhead()
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		cv.notify_one();
		worker.join();
	}

	void request(u32 fad)
	{
		if (fad >= image.LeadOut.StartFAD)
			return;
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (fad > next || fad < end - std::min(end, window))
				next = fad;
			end = fad + std::min(window, image.LeadOut.StartFAD - fad);
		}
		cv.notify_one();
	}

	bool get(u32 fad, u8 *dst, SectorFormat& format, u8 *subcode, SubcodeFormat& sub)
	{
		if (fad == ~0u)
			return false;
		std::lock_guard<std::mutex> lock(mutex);
		const Sector& entry = cache[fad % capacity];
		if (entry.fad != fad)
			return false;
		std::memcpy(dst, entry.bytes, sizeof(entry.bytes));
		format = entry.format;
		sub = entry.sub;
		if (sub == SUBFMT_96)
			std::memcpy(subcode, entry.subcode, sizeof(entry.subcode));
		return true;
	}
};
