/*
	Copyright 2019 flyinghead

	This file is part of reicast.

    reicast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    reicast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with reicast.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "mmu.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_core.h"
#include "types.h"
#include "stdclass.h"
#include "wince_cache.h"
#include <algorithm>
#include "hw/sh4/sh4_mem.h"

//#define TRACE_WINCE_SYSCALLS
#include "wince.h"

extern TLB_Entry UTLB[64];

namespace mmu
{

namespace wince
{
Mapping current;
Mapping instructions[256];
u32 generation;
static Mapping lastQueue;
}

static auto& lru_entry = wince::current.entry;
static auto& lru_mask = wince::current.mask;
static auto& lru_address = wince::current.base;

struct TLB_LinkedEntry {
	TLB_Entry entry;
	TLB_LinkedEntry *next_entry;
};
#define NBUCKETS 4096
static TLB_LinkedEntry full_table[65536];
// Each append can shadow a previous mapping. A flush also clears all
// cached generations so a reused size cannot revive an old entry.
static auto& full_table_size = wince::generation;
static TLB_LinkedEntry *entry_buckets[NBUCKETS];

// Only cache pointers to the append-only table, never to mutable UTLB slots.
// An append can shadow an earlier entry (including a shared mapping).
struct PageHit
{
	u32 tag;
	u32 tableSize;
	const TLB_Entry *entry;
};
static PageHit pageHits[256];

static u16 bucket_index(u32 address, int size, u32 asid)
{
	return ((address >> 20) ^ (address >> 12) ^ (address | asid | (size << 8))) & (NBUCKETS - 1);
}

static void cache_entry(const TLB_Entry &entry)
{
	if (entry.Data.SZ0 == 0 && entry.Data.SZ1 == 0)
		return;
	if (full_table_size >= std::size(full_table))
		return;

	full_table[full_table_size].entry = entry;

	u16 bucket = bucket_index(entry.Address.VPN << 10, entry.Data.SZ1 * 2 + entry.Data.SZ0, entry.Address.ASID);
	full_table[full_table_size].next_entry = entry_buckets[bucket];
	entry_buckets[bucket] = &full_table[full_table_size];
	full_table_size++;
}

static void flush_cache()
{
	full_table_size = 0;
	wince::current = {};
	wince::lastQueue = {};
	std::fill_n(wince::instructions, std::size(wince::instructions), wince::Mapping{});
	std::fill_n(pageHits, std::size(pageHits), PageHit{});
	memset(entry_buckets, 0, sizeof(entry_buckets));
}

template<u32 size>
bool find_entry_by_page_size(u32 address, const TLB_Entry **ret_entry)
{
	u32 shift = size == 1 ? 2 :
			size == 2 ? 6 :
			size == 3 ? 10 : 0;
	u32 vpn = (address >> (10 + shift)) << shift;
	u16 bucket = bucket_index(vpn << 10, size, CCN_PTEH.ASID);
	TLB_LinkedEntry *pEntry = entry_buckets[bucket];
	while (pEntry != NULL)
	{
		if (pEntry->entry.Address.VPN == vpn && (size >> 1) == pEntry->entry.Data.SZ1 && (size & 1) == pEntry->entry.Data.SZ0)
		{
			if (pEntry->entry.Data.SH == 1 || pEntry->entry.Address.ASID == CCN_PTEH.ASID)
			{
				*ret_entry = &pEntry->entry;
				return true;
			}
		}
		pEntry = pEntry->next_entry;
	}

	return false;
}

static bool find_entry(u32 address, const TLB_Entry **ret_entry)
{
	// A 4 KiB tag is also sufficient for hits within larger mappings.
	const u32 tag = (address & ~0xfffu) | CCN_PTEH.ASID;
	PageHit& hit = pageHits[((address >> 12) ^ (address >> 20)) & 255];
	if (hit.tag == tag && hit.tableSize == full_table_size && hit.entry != nullptr)
	{
		*ret_entry = hit.entry;
		return true;
	}
	if (find_entry_by_page_size<1>(address, ret_entry)
			|| find_entry_by_page_size<2>(address, ret_entry)
			|| find_entry_by_page_size<3>(address, ret_entry))
	{
		hit = { tag, full_table_size, *ret_entry };
		return true;
	}
	return false;
}

void WinCEMMU::UTLBSync(u32 entry)
{
	TLB_Entry& tlb_entry = UTLB[entry];
	if (tlb_entry.Data.V == 0)
		return;
	u32 sz = tlb_entry.Data.SZ1 * 2 + tlb_entry.Data.SZ0;

	tlb_entry.Address.VPN &= mmu_mask[sz] >> 10;
	tlb_entry.Data.PPN &= mmu_mask[sz] >> 10;

	wince::current.tag = ~0u;
	lru_entry = &tlb_entry;
	lru_mask = mmu_mask[sz];
	lru_address = tlb_entry.Address.VPN << 10;

	cache_entry(tlb_entry);

	MMU::UTLBSync(entry);
}

void WinCEMMU::ITLBSync(u32 entry)
{
	MMU::ITLBSync(entry);
}

//Do a full lookup on the UTLB entry's
MmuError WinCEMMU::fullLookup(u32 va, const TLB_Entry** tlb_entry_ret, u32& rv)
{
	if (lru_entry != NULL)
	{
		if (/*lru_entry->Data.V == 1 && */
				lru_address == (va & lru_mask)
				&& (lru_entry->Address.ASID == CCN_PTEH.ASID
						|| lru_entry->Data.SH == 1
						/*|| (sr.MD == 1 && CCN_MMUCR.SV == 1)*/))	// SV=1 not handled
		{
			//VPN->PPN | low bits
			rv = (lru_entry->Data.PPN << 10) | (va & ~lru_mask);
			if (tlb_entry_ret != nullptr)
				*tlb_entry_ret = lru_entry;

			return MmuError::NONE;
		}
	}
	const TLB_Entry *localEntry;
	if (tlb_entry_ret == nullptr)
		tlb_entry_ret = &localEntry;

	if (find_entry(va, tlb_entry_ret))
	{
		u32 mask = mmu_mask[(*tlb_entry_ret)->Data.SZ1 * 2 + (*tlb_entry_ret)->Data.SZ0];
		rv = ((*tlb_entry_ret)->Data.PPN << 10) | (va & ~mask);
		lru_entry = *tlb_entry_ret;
		lru_mask = mask;
		lru_address = ((*tlb_entry_ret)->Address.VPN << 10);
		auto& page = wince::current;
		page.tag = ~0u;
		if (mask == 0xfffff000u && lru_address == (va & mask)
				&& !(lru_entry->Data.PPN & 3) && !(va & 0x80000000u))
		{
			page.delta = (lru_entry->Data.PPN << 10) - lru_address;
			page.tag = lru_address | CCN_PTEH.ASID;
		}

		return MmuError::NONE;
	}

#ifdef USE_WINCE_HACK
	if (settings.content.windowsCE)
	{
		// WinCE hack to avoid calling the page fault handler
		TLB_Entry& entry = UTLB[CCN_MMUCR.URC];
		if (wince_resolve_address(va, entry))
		{
			CCN_PTEL.reg_data = entry.Data.reg_data;
			CCN_PTEA.reg_data = entry.Assistance.reg_data;
			CCN_PTEH.reg_data = entry.Address.reg_data;

			wince::current.tag = ~0u;
			lru_entry = *tlb_entry_ret = &entry;

			u32 sz = entry.Data.SZ1 * 2 + entry.Data.SZ0;
			lru_mask = mmu_mask[sz];
			lru_address = va & mmu_mask[sz];
			entry.Data.PPN &= mmu_mask[sz] >> 10;

			rv = (entry.Data.PPN << 10) | (va & ~mmu_mask[sz]);

			cache_entry(entry);

			p_sh4rcb->cntx.cycle_counter -= 164;

			return MmuError::NONE;
		}
	}
#endif

	return MmuError::TLB_MISS;
}

template<u32 translation_type>
MmuError WinCEMMU::fullSQ(u32 va, u32& rv)
{
	// The mutable LRU always wins. Cache one SQ translation across
	// intervening instruction lookups, including subpages of large pages.
	auto& queued = wince::lastQueue;
	const u32 tag = (va & ~4095u) | CCN_PTEH.ASID;
	const bool candidate = (va >> 26) == 0x38 && !(lru_entry && lru_address == (va & lru_mask));
	if (candidate && queued.tag == tag && queued.generation == full_table_size)
	{
		wince::current = queued;
		wince::current.tag = ~0u;
		rv = ((lru_entry->Data.PPN << 10) | (va & ~lru_mask)) & ~31u;
		return MmuError::NONE;
	}
	const u32 before = full_table_size;
	MmuError lookup = fullLookup(va, nullptr, rv);

	if (lookup != MmuError::NONE)
		return lookup;

	// Only retain immutable table hits. The optional WinCE syscall shortcut
	// can instead return a mutable slot, including when the table is full.
	const auto ptr = reinterpret_cast<uintptr_t>(lru_entry);
	if (candidate && before == full_table_size && lru_mask <= 0xfffff000u
			&& ptr >= reinterpret_cast<uintptr_t>(full_table)
			&& ptr < reinterpret_cast<uintptr_t>(full_table + full_table_size))
	{
		queued = wince::current;
		queued.tag = tag;
		queued.generation = full_table_size;
	}
	rv &= ~31u;

	return MmuError::NONE;
}
template MmuError WinCEMMU::fullSQ<MMU_TT_DREAD>(u32 va, u32& rv);
template MmuError WinCEMMU::fullSQ<MMU_TT_DWRITE>(u32 va, u32& rv);

template<u32 translation_type>
MmuError WinCEMMU::translateData(u32 va, u32& rv)
{
	if (fast_reg_lut[va >> 29] != 0)
	{
		rv = va;
		return MmuError::NONE;
	}

	if ((va & 0xFC000000) == 0x7C000000)
	{
		// On-chip RAM area isn't translated
		rv = va;
		return MmuError::NONE;
	}

	MmuError lookup = fullLookup(va, nullptr, rv);
	if (lookup == MmuError::NONE && (rv & 0x1C000000) == 0x1C000000)
		// map 1C000000-1FFFFFFF to P4 memory-mapped registers
		rv |= 0xF0000000;
#ifdef TRACE_WINCE_SYSCALLS
	if (unresolved_unicode_string != 0 && lookup == MmuError::NONE)
	{
		if (va == unresolved_unicode_string)
		{
			unresolved_unicode_string = 0;
			printf("RESOLVED %s\n", get_unicode_string(va).c_str());
		}
	}
#endif

	return lookup;
}
template MmuError WinCEMMU::translateData<MMU_TT_DREAD>(u32 va, u32& rv);
template MmuError WinCEMMU::translateData<MMU_TT_DWRITE>(u32 va, u32& rv);

MmuError WinCEMMU::translateInstruction(u32 va, u32& rv)
{
	if (fast_reg_lut[va >> 29] != 0)
	{
		rv = va;
		return MmuError::NONE;
	}

	const MmuError result = fullLookup(va, nullptr, rv);
	if (result == MmuError::NONE)
		wince::rememberInstruction(va);
	return result;
}

void WinCEMMU::flushTable()
{
	lru_entry = nullptr;
	flush_cache();
	MMU::flushTable();
}

}
