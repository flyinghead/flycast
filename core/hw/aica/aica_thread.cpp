#include "aica_thread.h"
#include "hw/arm7/arm7.h"
#include "sgc_if.h"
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

static std::atomic<bool> needSector { false };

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
		// The GD-ROM state belongs to the SH4. Leave the sector boundary
		// and subsequent samples for the next catch-up on that thread.
		if (t_onAica && sgc::needsSector())
		{
			needSector.store(true, std::memory_order_release);
			break;
		}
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
	while (!g_stop.load(std::memory_order_acquire))
	{
		const u64 done = g_done.load(std::memory_order_acquire);
		const u64 target = g_target.load(std::memory_order_acquire);
		if (target - done < wakeSamples || needSector.load(std::memory_order_acquire))
		{
			std::this_thread::sleep_for(std::chrono::microseconds(250));
			continue;
		}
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
	needSector.store(false, std::memory_order_release);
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
	g_target.store(target, std::memory_order_release);
	const u64 lag = target - g_done.load(std::memory_order_acquire);
	if (lag > MAX_LAG || needSector.load(std::memory_order_acquire))
	{
		Sync catchUp;
	}
}

void resync()
{
	needSector.store(false, std::memory_order_release);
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
