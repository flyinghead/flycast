/*
    Switch 2 (libounce): the platform memory layer.

    There is no fast memory: init() fails, so the core allocates RAM itself and
    generates slow memory operations, and nothing ever faults. Without faults no
    page can be write-protected either; SH4 blocks are compiled with code checks
    instead (RuntimeBlockInfo::SetProtectedFlags).

    Code caches come from the process's JIT: the dynarecs write through the rw
    view and run the rx view (FEAT_NO_RWX_PAGES), and flush_cache publishes
    what was written. jit_set_exec is posix_vmem.cpp's.

    This file is part of Flycast, GPL-2.0-or-later (see nswitch.h).
 */
#if defined(__SWITCH2__)
#include "oslib/virtmem.h"
#include "nswitch.h"

#include <kaihen.h>

#include <cstdint>
#include <cstdlib>

namespace virtmem
{

// one for the SH4 code cache, one for the ARM7's
static Jit jits[4];

bool region_lock(void *start, size_t len)
{
	return false;
}

bool region_unlock(void *start, size_t len)
{
	return true;
}

bool region_set_exec(void *start, size_t len)
{
	return false;
}

bool init(void **vmem_base_addr, void **sh4rcb_addr, size_t ramSize)
{
	return false;
}

void destroy() {
}

void reset_mem(void *ptr, unsigned size) {
}

void ondemand_page(void *address, unsigned size) {
}

void create_mappings(const Mapping *vmem_maps, unsigned nummaps) {
}

bool prepare_jit_block(void *code_area, size_t size, void **code_area_rwx)
{
	return false;
}

void release_jit_block(void *code_area, size_t size) {
}

// code_area (a placeholder, see DECLARE_CODE_CACHE) is not used: the code runs
// where the Jit puts it
bool prepare_jit_block(void *code_area, size_t size, void **code_area_rw, ptrdiff_t *rx_offset)
{
	for (Jit& jit : jits)
	{
		if (jit.rx_addr != nullptr)
			continue;
		Result rc = jitCreate(&jit, size);
		if (R_FAILED(rc))
		{
			ERROR_LOG(DYNAREC, "jitCreate(%zx) failed: %x", size, rc);
			jit = {};
			return false;
		}
		// blocks are written and linked while others run, which the kind of
		// JIT that unmaps the code while it is written does not allow
		if (jit.type != JitType_CodeMemory && jit.rw_addr == jit.src_addr)
		{
			ERROR_LOG(DYNAREC, "No separate writable view of the code");
			jitClose(&jit);
			jit = {};
			return false;
		}
		*code_area_rw = jit.rw_addr;
		*rx_offset = (u8 *)jit.rx_addr - (u8 *)jit.rw_addr;
		INFO_LOG(DYNAREC, "JIT: rx %p, rw %p", jit.rx_addr, jit.rw_addr);
		return true;
	}
	ERROR_LOG(DYNAREC, "No JIT slot left");
	return false;
}

// code_area1 is the rw view, code_area2 the rx one
void release_jit_block(void *code_area1, void *code_area2, size_t size)
{
	for (Jit& jit : jits)
		if (jit.rx_addr == code_area2)
		{
			jitClose(&jit);
			jit = {};
			return;
		}
}

// icache_* is the range of the rx view that runs what was written to dcache_*
// (the rw view)
void flush_cache(void *icache_start, void *icache_end, void *dcache_start, void *dcache_end)
{
	const size_t size = (u8 *)dcache_end - (u8 *)dcache_start;
	for (Jit& jit : jits)
	{
		if (jit.rx_addr == nullptr)
			continue;
		const size_t offset = (u8 *)icache_start - (u8 *)jit.rx_addr;
		if (offset >= jit.size)
			continue;
		if (jit.type == JitType_CodeMemory)
			armDCacheFlush(dcache_start, size);
		else
		{
			Result rc = kaihenPublishJitAlias(&jit, offset, dcache_start, size);
			if (R_FAILED(rc))
			{
				// what would run next is not the code that was translated
				ERROR_LOG(DYNAREC, "Publishing code failed: %x", rc);
				abort();
			}
		}
		armICacheInvalidate(icache_start, size);
		return;
	}
}

} // namespace virtmem
#endif // __SWITCH2__
