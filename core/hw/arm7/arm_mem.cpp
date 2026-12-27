#include "arm_mem.h"
#include "hw/aica/aica_mem.h"
#include "oslib/oslib.h"

namespace aica::arm
{

#define REG_L (0x2D00)
#define REG_M (0x2D04)

//Set to true when aica interrupt is pending
bool aica_interr;
u32 aica_reg_L;

// e68k: the sound chip handles interrupt levels like a 68000, the sound CPU
// of the Saturn. Reading L accepts an interrupt, writing M ends it.
// The result is one line to the ARM7: FIQ.
bool e68k_out;	// the FIQ line
u32 e68k_reg_L;
u32 e68k_reg_M; //constant ?
// Levels that were read from L but not ended by a write to M yet, one bit for each
u32 e68k_inService;

// The rules below were measured on a Dreamcast.
// An interrupt must wait until those of the same or a higher level have ended.
void update_e68k()
{
	if (!e68k_out && aica_interr && (1u << aica_reg_L) > e68k_inService)
	{
		//Set the pending signal
		e68k_out = true;
		e68k_reg_L = aica_reg_L;
	}
}

void interruptChange(u32 L)
{
	aica_interr = L != 0;
	if (aica_interr)
		aica_reg_L = L;
	update_e68k();
}

// Reading L lowers the interrupt line. A higher level can raise it again at once.
static u32 e68k_AcceptInterrupt()
{
	const u32 level = e68k_reg_L;
	if (e68k_out)
	{
		e68k_out = false;
		e68k_inService |= 1 << level;
		update_e68k();
	}
	return level;
}

// Writing any value to M ends the highest level in service
static void e68k_EndInterrupt()
{
	if (e68k_inService != 0)
		e68k_inService &= ~(1u << bitscanrev(e68k_inService));
	update_e68k();
}

//Reg reads from arm side ..
template <typename T>
T readReg(u32 addr)
{
	addr &= 0x7FFF;
	if (addr == REG_L)
		return (T)e68k_AcceptInterrupt();
	else if (addr == REG_M)
		return (T)e68k_reg_M;	//shouldn't really happen
	else if (sizeof(T) == 4)
		return readRegInternal<u16>(addr);
	else
		return readRegInternal<T>(addr);
}

template <typename T>
void writeReg(u32 addr, T data)
{
	addr &= 0x7FFF;
	if (addr == REG_L)
	{
		return; // Shouldn't really happen (read only)
	}
	else if (addr == REG_M)
	{
		e68k_EndInterrupt();
	}
	else
	{
		if (sizeof(T) == 4)
			writeRegInternal(addr, (u16)data);
		else
			writeRegInternal(addr, data);
	}
}

//00000000~007FFFFF @DRAM_AREA* 
//00800000~008027FF @CHANNEL_DATA 
//00802800~00802FFF @COMMON_DATA 
//00803000~00807FFF @DSP_DATA 

template u8 readReg<u8>(u32 adr);
template u16 readReg<u16>(u32 adr);
template u32 readReg<u32>(u32 adr);

template void writeReg<>(u32 adr, u8 data);
template void writeReg<>(u32 adr, u16 data);
template void writeReg<>(u32 adr, u32 data);

} // namespace aica::arm
