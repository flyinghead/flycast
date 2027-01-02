#pragma once
#include "types.h"
#include "sh4_if.h"
#include "fpu_mode.h"
#include <cmath>
#include <limits>

int UpdateSystem_INTC();
bool UpdateSR();
void setDefaultRoundingMode();

struct SH4ThrownException
{
	SH4ThrownException(u32 epc, Sh4ExceptionCode expEvn) : epc(epc), expEvn(expEvn) { }

	u32 epc;
	Sh4ExceptionCode expEvn;
};

static inline void AdjustDelaySlotException(SH4ThrownException& ex)
{
	ex.epc -= 2;
	if (ex.expEvn == Sh4Ex_FpuDisabled)
		ex.expEvn = Sh4Ex_SlotFpuDisabled;
	else if (ex.expEvn == Sh4Ex_IllegalInstr)
		ex.expEvn = Sh4Ex_SlotIllegalInstr;
}

// The SH4 sets the signaling bit to 0 for qNaN (unlike all recent CPUs).
static inline f32 fixNaN(f32 f)
{
#ifdef STRICT_MODE
	u32& hex = *(u32 *)&f;
	if (std::isnan(f))
		hex = 0x7fbfffff;
#elif HOST_CPU == CPU_X86 || HOST_CPU == CPU_X64
	// ARM CPUs already return this NaN
	if (std::isnan(f) && getFpuMode() >= FpuMode::NetplayStandard)
		return std::numeric_limits<f32>::quiet_NaN();
#endif
	return f;
}

static inline f64 fixNaN64(f64 f)
{
#ifdef STRICT_MODE
	u64& hex = *(u64 *)&f;
	if (std::isnan(f))
		hex = 0x7ff7ffffffffffffll;
#elif HOST_CPU == CPU_X86 || HOST_CPU == CPU_X64
	if (std::isnan(f) && getFpuMode() >= FpuMode::NetplayStandard)
		return std::numeric_limits<f64>::quiet_NaN();
#endif
	return f;
}
