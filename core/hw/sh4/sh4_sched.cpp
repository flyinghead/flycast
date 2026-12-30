#include "types.h"
#include "sh4_if.h"
#include "sh4_sched.h"
#include "serialize.h"
#include "hw/aica/aica_if.h"

#include <algorithm>
#include <vector>

//sh4 scheduler

/*

	register handler
	request callback at time

	single fire events only

	sh4_sched_register(id)
	sh4_sched_request(id, in_cycles)

	sh4_sched_now()

*/
struct sched_list
{
	sh4_sched_callback* cb;
	void *arg;
	int tag;
	int start;
	int end;
};

static u64 sh4_sched_ffb;
static std::vector<sched_list> sch_list;
static int sh4_sched_next_id = -1;

static u32 sh4_sched_now();

static u32 sh4_sched_remaining(const sched_list& sched, u32 reference)
{
	if (sched.end != -1)
		return sched.end - reference;
	else
		return -1;
}

void sh4_sched_ffts()
{
	u32 diff = -1;
	int slot = -1;

	u32 now = sh4_sched_now();
	for (const sched_list& sched : sch_list)
	{
		u32 remaining = sh4_sched_remaining(sched, now);
		if (remaining < diff)
		{
			slot = &sched - &sch_list[0];
			diff = remaining;
		}
	}

	sh4_sched_ffb -= Sh4cntx.sh4_sched_next;

	sh4_sched_next_id = slot;
	if (slot != -1)
		Sh4cntx.sh4_sched_next = diff;
	else
		Sh4cntx.sh4_sched_next = SH4_MAIN_CLOCK;

	sh4_sched_ffb += Sh4cntx.sh4_sched_next;
}

int sh4_sched_register(int tag, sh4_sched_callback* ssc, void *arg)
{
	sched_list t{ ssc, arg, tag, -1, -1};
	for (sched_list& sched : sch_list)
		if (sched.cb == nullptr)
		{
			sched = t;
			return &sched - &sch_list[0];
		}

	sch_list.push_back(t);

	return sch_list.size() - 1;
}

void sh4_sched_unregister(int id)
{
	if (id == -1)
		return;
	verify(id < (int)sch_list.size());
	if (id == (int)sch_list.size() - 1)
		sch_list.resize(sch_list.size() - 1);
	else
	{
		sch_list[id].cb = nullptr;
		sch_list[id].end = -1;
	}
	sh4_sched_ffts();
}

/*
	Return current cycle count, in 32 bits (wraps after 21 dreamcast seconds)
*/
static u32 sh4_sched_now()
{
	return sh4_sched_ffb - Sh4cntx.sh4_sched_next;
}

/*
	Return current cycle count, in 64 bits (effectively never wraps)
*/
u64 sh4_sched_now64()
{
	return sh4_sched_ffb - Sh4cntx.sh4_sched_next;
}

void sh4_sched_request(int id, int cycles)
{
	verify(cycles == -1 || (cycles >= 0 && cycles <= SH4_MAIN_CLOCK));

	sched_list& sched = sch_list[id];
	sched.start = sh4_sched_now();

	if (cycles == -1)
	{
		sched.end = -1;
	}
	else
	{
		sched.end = sched.start + cycles;
		if (sched.end == -1)
			sched.end++;
	}

	// Changing a later event cannot change the minimum deadline. Validate the
	// cached minimum first: callbacks may have consumed it during dispatch.
	if (sh4_sched_next_id >= 0 && sh4_sched_next_id != id && Sh4cntx.sh4_sched_next >= 0
			&& size_t(sh4_sched_next_id) < sch_list.size())
	{
		const sched_list& next = sch_list[sh4_sched_next_id];
		const u32 remaining = u32(sched.end) - u32(sched.start);
		if (next.end != -1 && u32(next.end) - u32(sched.start) == u32(Sh4cntx.sh4_sched_next)
				&& (sched.end == -1 || remaining > u32(Sh4cntx.sh4_sched_next)
						|| (remaining == u32(Sh4cntx.sh4_sched_next) && id > sh4_sched_next_id)))
			return;
	}

	sh4_sched_ffts();
}

bool sh4_sched_is_scheduled(int id)
{
	return sch_list[id].end != -1;
}

/* Returns how much time has passed for this callback */
static int sh4_sched_elapsed(sched_list& sched)
{
	if (sched.end != -1)
	{
		int rv = sh4_sched_now() - sched.start;
		sched.start = sh4_sched_now();
		return rv;
	}
	else
		return -1;
}

static void handle_cb(sched_list& sched)
{
	int remain = sched.end - sched.start;
	int elapsd = sh4_sched_elapsed(sched);
	int jitter = elapsd - remain;

	sched.end = -1;
	int re_sch = sched.cb(sched.tag, remain, jitter, sched.arg);

	if (re_sch > 0)
		sh4_sched_request(&sched - &sch_list[0], std::max(0, re_sch - jitter));
}

void sh4_sched_tick(int cycles)
{
	if (Sh4cntx.sh4_sched_next >= 0)
		return;

	u32 fztime = sh4_sched_now() - cycles;
	if (sh4_sched_next_id != -1)
	{
		for (sched_list& sched : sch_list)
		{
			int remaining = sh4_sched_remaining(sched, fztime);
			if (remaining >= 0 && remaining <= cycles)
				handle_cb(sched);
		}
	}
	sh4_sched_ffts();
}

void sh4_sched_init()
{
	sh4_sched_ffb = 0;
	sh4_sched_next_id = -1;
	sch_list.clear();
}

void sh4_sched_term()
{
	sch_list.clear();
}

void sh4_sched_serialize(Serializer& ser, int id)
{
	ser << sch_list[id].tag;
	ser << sch_list[id].start;
	ser << sch_list[id].end;
}

void sh4_sched_deserialize(Deserializer& deser, int id)
{
	deser >> sch_list[id].tag;
	deser >> sch_list[id].start;
	deser >> sch_list[id].end;
}

// hw/gdrom/gdromv3.cpp
extern int gdrom_schid;
// hw/maple/maple_if.cpp
extern int maple_schid;
// hw/pvr/spg.cpp
extern int render_end_schid;
extern int vblank_schid;
// hw/sh4/modules/tmu.cpp
extern int tmu_sched[3];

void sh4_sched_serialize(Serializer& ser) {
	ser << sh4_sched_ffb;
}

void sh4_sched_deserialize(Deserializer& deser)
{
	deser >> sh4_sched_ffb;

	if (deser.version() < Deserializer::V62)
	{
		sh4_sched_deserialize(deser, aica::aica_schid);
		sh4_sched_deserialize(deser, aica::rtc_schid);
		sh4_sched_deserialize(deser, gdrom_schid);
		sh4_sched_deserialize(deser, maple_schid);
		sh4_sched_deserialize(deser, aica::dma_sched_id);
	}
	if (deser.version() < Deserializer::V58) {
		for (int id : tmu_sched)
			sh4_sched_deserialize(deser, id);
	}
	if (deser.version() < Deserializer::V62)
	{
		sh4_sched_deserialize(deser, render_end_schid);
		sh4_sched_deserialize(deser, vblank_schid);
	}
}
