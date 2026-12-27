#pragma once
#include "types.h"
#include "serialize.h"

namespace aica::dsp
{

struct DSPState
{
	// buffered DSP state
	s32 TEMP[128];	// 24 bits
	s32 MEMS[32];	// 24 bits
	s32 MIXS[16];	// 20 bits
	
	// RBL/RBP (decoded, from aica common regs)
	u32 RBP;
	u32 RBL;

	u32 MDEC_CT;

	// volatile dsp regs
	int SHIFTED;	// 24 bit
	int B;			// 26 bit
	int MEMVAL[4];	// delayed reads from sound RAM
	int FRC_REG;	// 13 bit
	int Y_REG;		// 24 bit
	u32 ADRS_REG;	// 13 bit

	bool stopped;	// DSP program is a no-op
	bool dirty;		// DSP program has changed
	bool memoryMaskDirty;	// Rebuild the RAM access masks even when DSP mixing is off.

	void serialize(Serializer& ser)
	{
		ser << TEMP;
		ser << MEMS;
		ser << MIXS;
		ser << RBP;
		ser << RBL;
		ser << MDEC_CT;
		// Only odd steps read sound RAM. The next sample can still use
		// either result before another read replaces it.
		ser << MEMVAL[1];
		ser << MEMVAL[3];
	}

	void deserialize(Deserializer& deser)
	{
		deser >> TEMP;
		deser >> MEMS;
		deser >> MIXS;
		const u32 oldRBP = RBP;
		const u32 oldRBL = RBL;
		deser >> RBP;
		deser >> RBL;
		deser >> MDEC_CT;
		MEMVAL[0] = MEMVAL[2] = 0;
		if (deser.version() >= Deserializer::V64)
		{
			deser >> MEMVAL[1];
			deser >> MEMVAL[3];
		}
		else
			MEMVAL[1] = MEMVAL[3] = 0;
		// The recompiler embeds the ring buffer address and length.
		if (!deser.rollback() || RBP != oldRBP || RBL != oldRBL)
			dirty = true;
		memoryMaskDirty = true;
	}
};

extern DSPState state;

void init();
void term();
void step();
void writeProg(u32 addr);
// The steps that use the sound memory: bit n is step 2n, or 2n + 1
u64 memoryUse(bool oddSteps);

void recInit();
void recTerm();
void runStep();
void recompile();

struct Instruction
{
	u8 TRA;
	bool TWT;
	u8 TWA;

	bool XSEL;
	u8 YSEL;
	u8 IRA;
	bool IWT;
	u8 IWA;

	bool EWT;
	u8 EWA;
	bool ADRL;
	bool FRCL;
	u8 SHIFT;
	bool YRL;
	bool NEGB;
	bool ZERO;
	bool BSEL;

	bool NOFL;  //MRQ set
	bool TABLE; //MRQ set
	bool MWT;   //MRQ set
	bool MRD;   //MRQ set
	u8 MASA;    //MRQ set
	bool ADREB; //MRQ set
	bool NXADR; //MRQ set
};

void DecodeInst(const u32 *IPtr, Instruction *i);
u16 DYNACALL PACK(s32 val);
s32 DYNACALL UNPACK(u16 val);

} // namespace aica::dsp
