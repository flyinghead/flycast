#include "aica_thread.h"
#include "hw/arm7/arm7.h"
#include "sgc_if.h"
#include "hw/gdrom/gdrom_if.h"
#include <cstring>
#include <algorithm>
#include "cfg/option.h"
#include "oslib/oslib.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <system_error>

namespace aica::thread
{

static constexpr u64 MAX_LAG = 64;			// samples (~1.45 ms) before the SH4 computes the backlog itself
static constexpr u32 BATCH = 32;			// samples per mutex hold on the AICA thread
static std::atomic<bool> g_active { false };
static std::atomic<bool> g_stop { false };
static std::thread g_thread;
static std::mutex g_mutex;					// owns all AICA state while held
static std::atomic<u64> g_target { 0 };		// samples the SH4 has reached (written by SH4 only)
static std::atomic<u64> g_done { 0 };		// samples computed (written under g_mutex)
static thread_local bool t_onAica = false;
static thread_local int t_depth = 0;		// Sync nesting on this thread

// Single producer (SH4), single consumer (worker or synchronous catch-up).
// Fetch at guest sample time, before publishing that target. Fetching one
// sector earlier would advance GD-ROM state before the guest asked for it.
static s16 nextSector[2352 / 2];
static std::atomic<bool> sectorReady { false };
static u32 remaining;

bool takeSector(s16 *dst)
{
	if (!sectorReady.load(std::memory_order_acquire))
		return false;
	std::memcpy(dst, nextSector, sizeof(nextSector));
	sectorReady.store(false, std::memory_order_release);
	return true;
}

bool requested()
{
#if defined(LIBRETRO) || defined(__EMSCRIPTEN__)
	return false;
#else
	static const bool enabled = [] {
		const char *value = std::getenv("FLYCAST_AICA_WORKER");
		return value != nullptr && value[0] == '1' && value[1] == 0;
	}();
	return enabled;
#endif
}

bool active() { return g_active.load(std::memory_order_acquire); }
bool onAicaThread() { return t_onAica; }

// under g_mutex
static void computeUpTo(u64 target, u32 limit)
{
	u64 done = g_done.load(std::memory_order_relaxed);
	u32 n = 0;
	while (done < target && n < limit)
	{
		if (t_onAica && sgc::samplesLeft() == 0 && !sectorReady.load(std::memory_order_acquire))
			break;
		arm::run(1);	// one sample: ARM7 slice + timeStep (timers, mixer/DSP, interrupts)
		done++;
		n++;
	}
	g_done.store(done, std::memory_order_release);
}

static constexpr u64 wakeSamples = 24;

static void threadFunc()
{
	ThreadName _("Flycast-aica");
	t_onAica = true;
	int idleUs = 100;
	while (!g_stop.load(std::memory_order_acquire))
	{
		const u64 done = g_done.load(std::memory_order_acquire);
		const u64 pending = g_target.load(std::memory_order_acquire) - done;
		if (pending < wakeSamples)
		{
			// A sample takes about 22.7 us. Back off further when paused.
			const int wait = std::max(100, int(wakeSamples - pending) * 22);
			idleUs = pending == 0 ? std::min(2000, std::max(wait, idleUs * 2)) : wait;
			std::this_thread::sleep_for(std::chrono::microseconds(idleUs));
			continue;
		}
		idleUs = 100;
		std::lock_guard<std::mutex> lock(g_mutex);
		computeUpTo(g_target.load(std::memory_order_acquire), BATCH);
	}
}

Sync::Sync()
{
	if (!active() || t_onAica || t_depth > 0)
	{
		t_depth++;
		return;
	}
	g_mutex.lock();
	locked = true;
	t_depth++;
	computeUpTo(g_target.load(std::memory_order_acquire), ~0u);
}

Sync::~Sync()
{
	t_depth--;
	if (locked)
		g_mutex.unlock();
}

void sh4Tick()
{
	const u64 target = g_target.load(std::memory_order_relaxed) + 1;
	if (remaining == 0)
	{
		if (sectorReady.load(std::memory_order_acquire))
		{
			Sync drain;
		}
		libCore_CDDA_Sector(nextSector);
		sectorReady.store(true, std::memory_order_release);
		remaining = sizeof(nextSector) / sizeof(nextSector[0]) / 2;
	}
	--remaining;
	g_target.store(target, std::memory_order_release);
	const u64 lag = target - g_done.load(std::memory_order_acquire);
	if (lag > MAX_LAG)
	{
		Sync catchUp;
	}
}

void resync()
{
	// Called with the worker stopped or under Sync after loading the mixer.
	sectorReady.store(false, std::memory_order_release);
	remaining = sgc::samplesLeft();
}

void start()
{
	stop();
	if (!requested() || !settings.platform.isConsole() || config::GGPOEnable)
		return;
	g_stop.store(false);
	g_target.store(0);
	g_done.store(0);
	resync();
	try
	{
		g_thread = std::thread(threadFunc);
		g_active.store(true, std::memory_order_release);
	}
	catch (const std::system_error& error)
	{
		WARN_LOG(AICA, "Cannot start audio worker: %s", error.what());
	}
}

void stop()
{
	if (g_thread.joinable())
	{
		g_stop.store(true, std::memory_order_release);
		g_thread.join();
		Sync drain;
	}
	g_active.store(false, std::memory_order_release);
}

} // namespace aica::thread
