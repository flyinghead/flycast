/*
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

    Some PLFO and FEG code from Highly_Theoretical lib by Neill Corlett
    (https://gitlab.com/kode54/highly_theoretical)
 */

#include "sgc_if.h"
#include "log/BitSet.h"
#include "aica.h"
#include "aica_if.h"
#include "aica_mem.h"
#include "dsp.h"
#include "audio/audiostream.h"
#include "hw/arm7/arm7_steps.h"
#include "hw/gdrom/gdrom_if.h"
#include "cfg/option.h"
#include "serialize.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

#undef FAR

//#define CLIP_WARN
#define key_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)
#define aeg_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)
#define feg_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)
#define step_printf(...) DEBUG_LOG(AICA, __VA_ARGS__)

#ifdef CLIP_WARN
#define clip_verify(x) verify(x)
#else
#define clip_verify(x)
#endif

namespace aica::sgc
{
//Sound generation, mixin, and channel regs emulation
//x.15
static s32 volume_lut[16];
//255 -> mute
//Converts Send levels to TL-compatible values (DISDL, etc)
static const u32 SendLevel[16] =
{
	255, 14 << 3, 13 << 3, 12 << 3, 11 << 3, 10 << 3, 9 << 3, 8 << 3,
	7 << 3, 6 << 3, 5 << 3, 4 << 3, 3 << 3, 2 << 3, 1 << 3, 0 << 3
};
static s32 tl_lut[256 + 768];	//xx.15 format. >=255 is muted

#define EG_STEP_BITS (16)

static u32 egClock;	// in samples. The envelopes advance every second sample.
static u32 egStep(u32 rate);

static const char* stream_names[]=
{
	"0: 16-bit PCM (two's complement format)",
	"1: 8-bit PCM (two's complement format)",
	"2: 4-bit ADPCM (Yamaha format)",
	"3: 4-bit ADPCM long stream"
};

//x.8 format
static constexpr s32 adpcm_qs[8] =
{
	0x0e6, 0x0e6, 0x0e6, 0x0e6, 0x133, 0x199, 0x200, 0x266,
};

static const s32 qtable[32] = {
	 2048,  1536,  1024,   512,
	    0,  -256,  -512,  -768,
	-1024, -1280, -1536, -1792,
	-2048, -2176, -2304, -2432,
	-2560, -2688, -2816, -2944,
	-3072, -3136, -3200, -3264,
	-3328, -3392, -3456, -3520,
	-3584, -3648, -3712, -3776
};

// All random values come from one 17-bit shift register that makes one bit per
// voice, 64 per sample: bit n = bit n-17 ^ bit n-12. Measured on a Dreamcast.
// The same rule holds between samples, so one XOR makes the bits of all voices.
static struct
{
	u64 samples[17];	// the bits of the last 17 samples, voice 0 in the lowest bit
	u32 current;

	void init()
	{
		u32 bits = 1;
		for (u64& sample : samples)
			for (int i = 0; i < 64; i++)
			{
				sample = sample >> 1 | (u64)(bits & 1) << 63;
				bits = bits >> 1 | ((bits ^ bits >> 5) & 1) << 16;
			}
		current = 16;
	}

	void step()
	{
		current = (current + 1) % 17;
		samples[current] ^= samples[(current + 5) % 17];
	}

	// The last 8 bits up to this one, the newest on top. From -56 to 63.
	u8 get(int bit) const
	{
		if (bit >= 7)
			return samples[current] >> (bit - 7);
		return samples[current] << (7 - bit) | samples[(current + 16) % 17] >> (57 + bit);
	}
} noise;

//Remove the fractional part by chopping..
static SampleType FPs(SampleType a, int bits) {
	return a >> bits;
}

//Fixed point mul w/ rounding :)
template<typename T>
static T FPMul(T a, T b, int bits) {
	return (a * b) >> bits;
}

static void VolumePan(SampleType value, u32 vol, u32 pan, SampleType& outl, SampleType& outr)
{
	SampleType temp = FPMul(value, volume_lut[vol], 15);
	SampleType Sc = FPMul(temp, volume_lut[0xF - (pan & 0xF)], 15);
	if (pan & 0x10)
	{
		outl += temp;
		outr += Sc;
	}
	else
	{
		outl += Sc;
		outr += temp;
	}
}

class VmuBeep
{
public:
	void init()
	{
		active = false;
		att = 256;
		waveIdx.full = 0;
		waveStep = 0;
	}

	void update(int period, int on)
	{
		if (on == 0 || period == 0 || on >= period) {
			active = false;
		}
		else
		{
			// on (duty cycle) is ignored
			active = true;
			// 6 MHz clock
			int freq = 6000000 / 6 / period;
			waveStep = freq * 1024 / 2698;
		}
	}

	SampleType getSample()
	{
		if (!active && att >= 256)
			return 0;

		waveIdx.full += waveStep;
		waveIdx.ip %= std::size(wave);
		int nextIdx = (waveIdx.ip + 1) % std::size(wave);
		SampleType s = (FPMul(wave[waveIdx.ip], (int)(1024 - waveIdx.fp), 10) + FPMul(wave[nextIdx], (int)waveIdx.fp, 10)) * 2;

		s = FPMul(s, tl_lut[att], 15);
		if (active)
			att = std::max(att - 2, 0);
		else
			att = std::min(att + 2, 256);
		return s;
	}

	void serialize(Serializer& ser)
	{
		ser << active;
		ser << att;
		ser << waveIdx;
		ser << waveStep;
	}

	void deserialize(Deserializer& deser)
	{
		if (deser.version() < Deserializer::V49)
		{
			deser.skip<int>();	// beepOn
			deser.skip<int>();	// beepPeriod
			deser.skip<int>();	// beepCounter
			init();
		}
		else
		{
			deser >> active;
			deser >> att;
			deser >> waveIdx;
			deser >> waveStep;
		}
	}

private:
	bool active = false;
	int att = 256;
	fp_22_10 waveIdx {};
	int waveStep = 0;

	// 2698 Hz
	static constexpr SampleType wave[] = {   503, -3519,
		-7540, -8214, -8209, -8214, -8209, -5199, -1172,  2843,
		 6873,  8207,  8214,  8209,  8212,  5866,  1840, -2175,
		-6203, -8210, -8215, -8209, -8214, -6533, -2516,  1507,
		 5526,  8212,  8210,  8212,  8210,  7206,  3187,  -841,
		-4856, -8215, -8209, -8214, -8208, -7882, -3850,   162,
		 4187,  8213,  8208,  8213,  8209,  8211,  4525 };
};
static VmuBeep beep;

#pragma pack(push, 1)
//All regs are 16b , aligned to 32b (upper bits 0?)
struct ChannelCommonData
{
	//+00 [0]
	//SA is half at reg 0 and the rest at reg 1
	u32 SA_hi:7;
	u32 PCMS:2;
	u32 LPCTL:1;
	u32 SSCTL:1;
	u32 :3;
	u32 KYONB:1;
	u32 KYONEX:1;

	u32 :16;

	//+04 [1]
	//SA (defined above)
	u32 SA_low:16;

	u32 :16;

	//+08 [2]
	u32 LSA:16;

	u32 :16;

	//+0C [3]
	u32 LEA:16;

	u32 :16;

	//+10 [4]
	u32 AR:5;
	u32 :1;
	u32 D1R:5;
	u32 D2R:5;

	u32 :16;

	//+14 [5]
	u32 RR:5;
	u32 DL:5;
	u32 KRS:4;
	u32 LPSLNK:1;
	u32 :1;

	u32 :16;

	//+18[6]
	u32 FNS:10;
	u32 :1;
	u32 OCT:4;
	u32 :1;

	u32 :16;

	//+1C	RE	LFOF[4:0]	PLFOWS	PLFOS[2:0]	ALFOWS	ALFOS[2:0]
	u32 ALFOS:3;
	u32 ALFOWS:2;

	u32 PLFOS:3;
	u32 PLFOWS:2;

	u32 LFOF:5;
	u32 LFORE:1;

	u32 :16;

	//+20	--	IMXL[3:0]	ISEL[3:0]
	u32 ISEL:4;
	u32 IMXL:4;
	u32 :8;

	u32 :16;

	//+24	--	DISDL[3:0]	--	DIPAN[4:0]
	u32 DIPAN:5;
	u32 :3;
	
	u32 DISDL:4;
	u32 :4;

	u32 :16;
	

	//+28	TL[7:0]	--	Q[4:0]
	u32 Q:5;
	u32 LPOFF:1;		// not documented: 0: LPF enabled, 1: LPF disabled
	u32 VOFF:1;			// not documented: 0: attenuation enabled, 1: attenuation disabled (TL, AEG, ALFO)
	u32 :1;

	u32 TL:8;

	u32 :16;

	//+2C	--	FLV0[12:0]
	u32 FLV0:13;
	u32 :3;

	u32 :16;

	//+30	--	FLV1[12:0]
	u32 FLV1:13;
	u32 :3;
	
	u32 :16;

	//+34	--	FLV2[12:0]
	u32 FLV2:13;
	u32 :3;
	
	u32 :16;

	//+38	--	FLV3[12:0]
	u32 FLV3:13;
	u32 :3;
	
	u32 :16;

	//+3C	--	FLV4[12:0]
	u32 FLV4:13;
	u32 :3;
	
	u32 :16;
	
	//+40	--	FAR[4:0]	--	FD1R[4:0]
	u32 FD1R:5;
	u32 :3;
	u32 FAR:5;
	u32 :3;

	u32 :16;

	//+44	--	FD2R[4:0]	--	FRR[4:0]
	u32 FRR:5;
	u32 :3;
	u32 FD2R:5;
	u32 :3;

	u32 :16;
};
#pragma pack(pop)


constexpr s32 AEG_SILENCE = 0x3C0;	// the voice stops at this level

enum EGState
{
	EG_Attack = 0,
	EG_Decay1 = 1,
	EG_Decay2 = 2,
	EG_Release = 3
};

enum class LFOType
{
	Sawtooth,
	Square,
	Triangle,
	Random
};

enum PCMSType
{
	PCM16 = 0,
	PCM8 = 1,
	ADPCM = 2,
	ADPCM_STREAM = 3,
	NOISE = 4,
};

/*
	KEY_OFF->KEY_ON : Resets everything, and starts playback (EG: A)
	KEY_ON->KEY_ON  : nothing
	KEY_ON->KEY_OFF : Switches to RELEASE state (does not disable channel)

*/

static u64 adpcmChannels;	// channels whose memory use depends on sample position
static u64 noiseChannels;	// use the noise for their sound, pitch or volume
static u64 playingChannels;	// playing samples
static u64 envelopeOnlyChannels;	// playback has ended, envelope still running
static bool keyChangePending;	// apply KYONEX after mixing this sample

// Visits the channels whose bits are set, in order. Works on one
// host word at a time, which is faster on 32-bit processors.
template<typename F>
static void forEachChannel(u64 channels, F visit)
{
	using Mask = std::conditional_t<sizeof(void *) == 4, u32, u64>;
	for (int base = 0; base < 64; base += sizeof(Mask) * 8)
		for (Mask bits = (Mask)(channels >> base); bits != 0; bits &= bits - 1)
			visit(base + Common::LeastSignificantSetBit(bits));
}

struct ChannelEx
{
	static ChannelEx Chans[64];

	// Chans never moves. Visit a snapshot of the selected channels in
	// order, rebuilding the list only when the mask changes.
	struct ChannelList
	{
		u64 mask = 0;
		int count = 0;
		ChannelEx *channels[64]{};

		const ChannelList& operator()(u64 active)
		{
			if (mask != active)
			{
				mask = active;
				count = 0;
				forEachChannel(active, [this](int v) {
					channels[count++] = &Chans[v];
				});
			}
			return *this;
		}

		auto begin() const { return channels; }
		auto end() const { return channels + count; }
	};

	ChannelCommonData* ccd;

	u32 SA;
	u32 CA;
	// Fraction bits of the position and of its advance per tick. Measured on a Dreamcast.
	static constexpr u32 STEP_BITS = 14;
	u32 step;
	u32 update_rate;
	u32 modulated_rate;	// with the pitch LFO
	u32 adpcmThreshold;

	SampleType s0, s1;

	struct
	{
		u32 LSA;
		u32 LEA;

		u8 looped;
		bool passedStart;
	} loop;
	
	struct
	{
		//used in adpcm decoding
		s32 last_quant;
		// Saved quantization and previous sample used in PCMS mode 2 (yamaha ADPCM)
		s32 loopstart_quant;
		SampleType loopstart_prev_sample;
		bool in_loop;
		bool late;	// no sound in this sample

		void Reset(ChannelEx* ch)
		{
			last_quant = 127;
			loopstart_quant = 0;
			loopstart_prev_sample = 0;
			in_loop = false;
			late = false;

			ch->s0 = 0;
		}
	} adpcm;

	struct
	{
		u32 DLAtt;
		u32 DRAtt;
		u32 DSPAtt;
		SampleType* DSPOut;
	} VolMix;
	
	void (ChannelEx::*StepFEG)();
	void (ChannelEx::*StepStream)();
	void (ChannelEx::*StepStreamInitial)();
	
	struct
	{
		s32 val;
		s32 GetValue() { return val >> EG_STEP_BITS;}
		void SetValue(u32 aegb) { val = aegb << EG_STEP_BITS; }

		EGState state = EG_Attack;

		u32 AttackRate;
		u32 Decay1Rate;
		u32 Decay2Value;
		u32 Decay2Rate;
		u32 ReleaseRate;
	} AEG;
	
	struct
	{
		u32 value;
		u32 GetValue() { return value >> EG_STEP_BITS;}
		void SetValue(u32 fegb) { value = fegb << EG_STEP_BITS; }

		EGState state = EG_Attack;

		SampleType prev1;
		SampleType prev2;
		s32 fractSave;
		s32 q;
		u32 AttackRate;
		u32 Decay1Rate;
		u32 Decay2Rate;
		u32 ReleaseRate;
		bool active = false;
	} FEG;
	
	struct Lfo
	{
		u32 counter;
		u32 start_value;
		u8 state;
		u8 attenuation;	// by the tremolo, in the envelope's unit
	} lfo;

	bool enabled;	// Playing samples. The envelope can outlast playback.
	bool quiet;
	int ChannelNumber;

	static void (ChannelEx::*STREAM_STEP_LUT[5][2][2])();
	static void (ChannelEx::*STREAM_INITAL_STEP_LUT[5])();
	static void (ChannelEx::*FEG_STEP_LUT[4])();

	template<PCMSType PCMS, bool Last>
	void StepDecodeSample(u32 CA);
	u32 readAdpcm(u32 CA) const;
	void loopAdpcmStream(u32 begin, u32 wordEnd, u32 target, SampleType& prev, s32& quant) const;

	template<PCMSType PCMS>
	void StepDecodeSampleInitial() {
		StepDecodeSample<PCMS, true>(0);
	}
	template<PCMSType PCMS, bool LPCTL, bool LPSLNK>
	void StreamStep();

	u32 TremoloWave() const;
	s32 PitchWave() const;
	void AegStep();
	template<EGState state>
	void FegStep();

	void Init(int cn, u8* ccd_raw)
	{
		ccd = (ChannelCommonData*)&ccd_raw[cn * 0x80];
		ChannelNumber = cn;
		lfo = {};
		quiet = true;
		for (u32 i = 0; i < 0x80; i += 2)
			RegWrite(i, 2);
		quiet = false;
		disable();
	}

	void disable()
	{
		stop();
		SetAegState(EG_Release);
	}

	void setActivity(bool playing, bool envelopeOnly)
	{
		const u64 bit = 1ull << ChannelNumber;
		enabled = playing;
		playingChannels = playing ? playingChannels | bit : playingChannels & ~bit;
		envelopeOnlyChannels = envelopeOnly ? envelopeOnlyChannels | bit : envelopeOnlyChannels & ~bit;
	}

	// The envelope has reached silence. It keeps its state, so the next key on needs a key off first.
	void stop()
	{
		setActivity(false, false);
		AEG.SetValue(0x3FF);
		CA = 0;
	}

	// The end of a sound that doesn't loop. Its envelope goes on.
	void endSound()
	{
		setActivity(false, true);
	}

	// Each 16-bit ADPCM word holds four samples. Read the next word as the position approaches it.
	bool readsAdpcmMemory() const
	{
		const u32 position = (((SA * 2 + CA) & 3) << STEP_BITS) + step;
		return position >= adpcmThreshold;
	}

	void enable()
	{
		setActivity(true, false);
	}

	SampleType InterpolateSample()
	{
		if (adpcm.late)
		{
			adpcm.late = false;
			return 0;
		}
		SampleType fp = step >> (STEP_BITS - 10);
		SampleType rv = FPMul(s0, 1024 - fp, 10);
		rv += FPMul(s1, fp, 10);

		return rv;
	}

	SampleType lowPassFilter(SampleType sample)
	{
		if (!FEG.active)
			return sample;
		constexpr u32 COEF_BITS = 30;
		const u32 fv = FEG.GetValue();
		const u32 exp = fv >> 9;
		const u32 mant = (fv & 0x1FF) | 0x200;
		u64 a0 = ((u64)mant << 30) >> ((15 - exp) * 2);
		a0 *= (mant - 1) / 8;
		a0 >>= (47 - COEF_BITS);
		s64 f = ((s64)mant << exp) << (COEF_BITS - 25);
		f += (s64)FEG.q * f / 4096;
		const s64 b1 = 128ll * 1024 * (1 << (COEF_BITS - 16)) - (f + a0);
		const s64 b2 = 64ll * 1024 * (1 << (COEF_BITS - 16)) - f;
		if (exp == 0)
			// avoid residual signal
			FEG.fractSave = 0;

		const s64 mac = -a0 * sample + b1 * FEG.prev1 - b2 * FEG.prev2 - FEG.fractSave;	// 20+COEF_BITS bits
		sample = mac >> COEF_BITS;
		FEG.fractSave = ((s64)sample << COEF_BITS) - mac;
		FEG.prev2 = FEG.prev1;
		sample = std::clamp(sample, -512 * 1024, 512 * 1024 - 1);
		FEG.prev1 = sample;
		return sample;
	}

	// StepAll visits only the playing channels.
	void Step(SampleType& mixl, SampleType& mixr)
	{
		SampleType oLeft, oRight, oDsp;
		SampleType sample = InterpolateSample() << 4;
		sample = lowPassFilter(sample);

		// Apply the envelope and LFO before adding the channel and pan attenuation.
		u32 ofsatt = (lfo.attenuation + AEG.GetValue()) >> 2;
		if (ofsatt != 0)
			ofsatt = ccd->VOFF ? 0 : std::min(ofsatt, 255u);
		// Attenuation can add up to 255 + 3 * 255. All entries from 255 on are zero.
		const s32 *logtable = tl_lut + ofsatt;
		oLeft = FPMul<s64>(sample, logtable[VolMix.DLAtt], 19);	// 16 bits
		oRight = FPMul<s64>(sample, logtable[VolMix.DRAtt], 19);
		oDsp = FPMul<s64>(sample, logtable[VolMix.DSPAtt], 15);	// 20 bits

		clip_verify((s16)oLeft == oLeft);
		clip_verify((s16)oRight == oRight);
		clip_verify((oDsp << 12) >> 12 == oDsp);
		clip_verify((s64)sample * oLeft >= 0);
		clip_verify((s64)sample * oRight >= 0);
		clip_verify((s64)sample * oDsp >= 0);

		*VolMix.DSPOut += oDsp;
		if (oLeft + oRight == 0 && !config::DSPEnabled)
			oLeft = oRight = oDsp >> 4;

		mixl += oLeft;
		mixr += oRight;

		// A held envelope still has to stop a voice already at the silence threshold.
		if (AEG.state != EG_Decay2 || AEG.Decay2Rate != 0 || AEG.GetValue() >= AEG_SILENCE)
			AegStep();
		if (enabled)
		{
			if (FEG.active)
				(this->*StepFEG)();
			step += modulated_rate;
			if (step >> STEP_BITS != 0)
				(this->*StepStream)();
			StepLFO();
		}
	}

	static void StepAll(SampleType& mixl, SampleType& mixr)
	{
		forEachChannel(envelopeOnlyChannels, [](int v) {
			Chans[v].CA = 0;
			Chans[v].AegStep();
		});
		static ChannelList playing;
		for (ChannelEx *channel : playing(playingChannels))
			channel->Step(mixl, mixr);
		if (playingChannels & noiseChannels)
		{
			noise.step();
			forEachChannel(playingChannels & noiseChannels, [](int v) {
				Chans[v].UpdateNoise();
			});
		}
		egClock++;
		if (keyChangePending)
		{
			keyChangePending = false;
			for (ChannelEx& channel : Chans)
			{
				if (channel.ccd->KYONB)
					channel.KEY_ON();
				else
					channel.KEY_OFF();
			}
		}
	}

	void SetAegState(EGState newstate)
	{
		AEG.state = newstate;
	}

	void SetFegState(EGState newstate)
	{
		StepFEG = FEG_STEP_LUT[newstate];
		FEG.state = newstate;
	}

	void KEY_ON()
	{
		if (AEG.state != EG_Release)
			return;

		enable();

		// reset AEG
		SetAegState(EG_Attack);
		AEG.SetValue(0x280);	// start value taken from HT

		// Only a new key on resets the filter. A state can load in mid-attack.
		SetFegState(EG_Attack);
		FEG.SetValue(ccd->FLV0);
		FEG.prev1 = 0;
		FEG.prev2 = 0;
		FEG.fractSave = 0;

		// reset sampling state
		CA = 0;
		step = 0;

		loop.looped = false;
		loop.passedStart = false;
		adpcm.Reset(this);

		(this->*StepStreamInitial)();
		UpdateNoise();
		key_printf("[%d] KEY_ON %s @ %g Hz, loop %d - AEG AR %d DC1R %d DC2V %d DC2R %d RR %d - KRS %d OCT %d FNS %d - SA %x LSA %x LEA %x",
				ChannelNumber, stream_names[ccd->PCMS], (44100.0 * update_rate) / (1 << STEP_BITS), ccd->LPCTL,
				ccd->AR, ccd->D1R, ccd->DL << 5, ccd->D2R, ccd->RR,
				ccd->KRS, ccd->OCT, ccd->FNS,
				SA, ccd->LSA, ccd->LEA);
	}

	void KEY_OFF()
	{
		if (AEG.state == EG_Release)
			return;
		key_printf("[%d] KEY_OFF -> Release", ChannelNumber);
		SetAegState(EG_Release);
		SetFegState(EG_Release);
	}

	//PCMS,SSCTL,LPCTL,LPSLNK
	void UpdateStreamStep()
	{
		PCMSType fmt = (PCMSType)ccd->PCMS;
		if (fmt >= ADPCM)
			adpcmChannels |= 1ull << ChannelNumber;
		else
			adpcmChannels &= ~(1ull << ChannelNumber);
		if (ccd->SSCTL)
			fmt = NOISE;

		StepStream = STREAM_STEP_LUT[fmt][ccd->LPCTL][ccd->LPSLNK];
		StepStreamInitial = STREAM_INITAL_STEP_LUT[fmt];
		UpdateNoiseUse();
	}
	//SA,PCMS
	void UpdateSA()
	{
		SA = (ccd->SA_hi << 16) | ccd->SA_low;
		if (ccd->PCMS == PCM16)
			SA &= ~1; //0: 16 bit
	}
	//LSA,LEA
	void UpdateLoop()
	{
		loop.LSA = ccd->LSA;
		loop.LEA = ccd->LEA;
	}

	u32 EG_EffRate(u32 rate)
	{
		if (rate == 0)
			return 0;	// never moves
		u32 effrate = rate * 2;
		// Below 0, the pitch leaves the rate alone.
		const int scale = (int)ccd->KRS + (int)(ccd->OCT ^ 8) - 8;
		if (ccd->KRS < 0xF && scale >= 0)
			effrate += std::min(scale, 15) * 2 + ((ccd->FNS >> 9) & 1);
		return std::min(effrate, 0x3fu);
	}

	//D2R,D1R,AR,DL,RR,KRS, [OCT,FNS] for now
	void UpdateAEG()
	{
		AEG.AttackRate = EG_EffRate(ccd->AR);
		AEG.Decay1Rate = EG_EffRate(ccd->D1R);
		AEG.Decay2Value = ccd->DL<<5;
		AEG.Decay2Rate = EG_EffRate(ccd->D2R);
		AEG.ReleaseRate = EG_EffRate(ccd->RR);
	}
	//OCT,FNS
	void UpdatePitch()
	{
		update_rate = PlaybackRate(1024 | ccd->FNS);
		// The ADPCM memory check uses the base pitch, before modulation.
		// At three or more samples per tick it always needs the memory slot.
		adpcmThreshold = (3 << STEP_BITS) - std::min(3u << STEP_BITS, update_rate);
		UpdateModulatedRate();
	}

	u32 PlaybackRate(u32 pitch) const {
		return (pitch << (ccd->OCT ^ 8)) >> (18 - STEP_BITS);
	}

	//LFORE,LFOF,PLFOWS,PLFOS,ALFOWS,ALFOS
	void UpdateLFO()
	{
		int N = ccd->LFOF;
		int S = N >> 2;
		int M = (~N) & 3;
		int G = 128 >> S;
		int L = (G - 1) << 2;
		int O = L + G * (M + 1);
		lfo.start_value = O;
		// A new speed takes effect after the next change of the wave.
		if (lfo.counter == 0)
			lfo.counter = lfo.start_value;
		if (ccd->LFORE)
			lfo.state = 0;

		UpdateNoiseUse();
		UpdateModulatedRate();
		UpdateTremolo();
		if (ccd->ALFOS != 0)
			aeg_printf("[%d] ALFO LFOF %d wave %d scale %d", ChannelNumber, ccd->LFOF, ccd->ALFOWS, ccd->ALFOS);
		if (ccd->PLFOS != 0)
			feg_printf("[%d] PLFO LFOF %d wave %d scale %d", ChannelNumber, ccd->LFOF, ccd->PLFOWS, ccd->PLFOS);
	}

	// The LFO adds a whole number to the pitch. Measured on a Dreamcast.
	void UpdateModulatedRate()
	{
		modulated_rate = update_rate;
		if (ccd->PLFOS != 0)
		{
			const s32 pitch = 1024 | ccd->FNS;
			modulated_rate = PlaybackRate(pitch + (((pitch >> 4) * (PitchWave() >> (7 - ccd->PLFOS))) >> 6));
		}
	}

	void UpdateTremolo() {
		lfo.attenuation = ccd->ALFOS == 0 ? 0 : TremoloWave() >> (7 - ccd->ALFOS);
	}

	// Noise changes in every sample, at any pitch and LFO speed.
	void UpdateNoise()
	{
		if (ccd->SSCTL)
			s0 = s1 = (s8)noise.get(ChannelNumber - 2) * 256;
		UpdateModulatedRate();
		UpdateTremolo();
	}

	void UpdateNoiseUse()
	{
		const bool usesNoise = ccd->SSCTL
				|| (ccd->PLFOS != 0 && (LFOType)ccd->PLFOWS == LFOType::Random)
				|| (ccd->ALFOS != 0 && (LFOType)ccd->ALFOWS == LFOType::Random);
		const u64 bit = 1ull << ChannelNumber;
		noiseChannels = usesNoise ? noiseChannels | bit : noiseChannels & ~bit;
	}

	// Rarely needed. On its own it keeps the loop over the voices fast.
	NOINLINE void NextLfoState()
	{
		lfo.counter = lfo.start_value;
		lfo.state = ccd->LFORE ? 0 : lfo.state + 1;	// the reset bit holds the wave
		UpdateModulatedRate();
		UpdateTremolo();
	}

	void StepLFO()
	{
		if (--lfo.counter == 0)
			NextLfoState();
	}

	//ISEL
	void UpdateDSPMIX()
	{
		VolMix.DSPOut = &dsp::state.MIXS[ccd->ISEL];
	}
	//TL,DISDL,DIPAN,IMXL
	void UpdateAtts()
	{
		u32 total_level = ccd->VOFF ? 0 : ccd->TL;
		u32 attFull = total_level + SendLevel[ccd->DISDL];
		u32 attPan = attFull + SendLevel[(~ccd->DIPAN) & 0xF];

		//0x1* -> R decreases
		if (ccd->DIPAN & 0x10)
		{
			VolMix.DLAtt = attFull;
			VolMix.DRAtt = attPan;
		}
		else //0x0* -> L decreases
		{
			VolMix.DLAtt = attPan;
			VolMix.DRAtt = attFull;
		}

		VolMix.DSPAtt = total_level + SendLevel[ccd->IMXL];
	}

	//Q,FLV0,FLV1,FLV2,FLV3,FLV4,FAR,FD1R,FD2R,FRR, LPOFF
	void UpdateFEG()
	{
		FEG.active = ccd->LPOFF == 0
				&& (ccd->FLV0 < 0x1ff8 || ccd->FLV1 < 0x1ff8
						|| ccd->FLV2 < 0x1ff8 || ccd->FLV3 < 0x1ff8
						|| ccd->FLV4 < 0x1ff8 || ccd->Q != 4);
		if (!FEG.active)
			return;
		if (!quiet)
			feg_printf("FEG active channel %d Q %d FLV: %04d %04d %04d %04d %04d AR %02d FD1R %02d FD2R %02d FRR %02d",
					ChannelNumber, ccd->Q,
					ccd->FLV0, ccd->FLV1, ccd->FLV2, ccd->FLV3, ccd->FLV4,
					ccd->FAR, ccd->FD1R, ccd->FD2R, ccd->FRR);
		FEG.q = qtable[ccd->Q];
		FEG.AttackRate = EG_EffRate(ccd->FAR);
		FEG.Decay1Rate = EG_EffRate(ccd->FD1R);
		FEG.Decay2Rate = EG_EffRate(ccd->FD2R);
		FEG.ReleaseRate = EG_EffRate(ccd->FRR);
	}
	
	void RegWrite(u32 offset, int size)
	{
		switch (offset)
		{
		case 0x00: // PCMS, SA
		case 0x01: // KYONEX, KYONB, SSCTL, LPCTL, PCMS
			UpdateStreamStep();
			if (offset == 0 || size == 2)
				UpdateSA();
			if ((offset == 1 || size == 2) && ccd->KYONEX)
			{
				ccd->KYONEX=0;
				keyChangePending = true;	// handled once per sample
			}
			break;

		case 0x04: // SA
		case 0x05: // SA
			UpdateSA();
			break;

		case 0x08://LSA
		case 0x09://LSA
		case 0x0C://LEA
		case 0x0D://LEA
			UpdateLoop();
			break;

		case 0x10://D1R,AR
		case 0x11://D2R,D1R
			UpdateAEG();
			break;

		case 0x14://RR,DL
		case 0x15://DL,KRS,LPSLINK
			UpdateStreamStep();
			UpdateAEG();
			if (offset == 0x15 || size == 2)
				UpdateFEG();	// KRS also scales the filter rates
			break;

		case 0x18://FNS
		case 0x19://FNS,OCT
			UpdatePitch();
			UpdateAEG();
			UpdateFEG();
			break;

		case 0x1C://ALFOS,ALFOWS,PLFOS
		case 0x1D://PLFOWS,LFOF,LFORE
			UpdateLFO();
			break;

		case 0x20://ISEL,IMXL
		//case 0x21://nothing here !
			UpdateDSPMIX();
			UpdateAtts();
			break;

		case 0x24://DIPAN
		case 0x25://DISDL
			UpdateAtts();
			break;

		case 0x28://Q, LPOFF, VOFF
		case 0x29://TL
			if (size == 2 || offset == 0x28)
				UpdateFEG();
			UpdateAtts();
			break;

		case 0x2C: //FLV0
		case 0x2D: //FLV0
		case 0x30: //FLV1
		case 0x31: //FLV1
		case 0x34: //FLV2
		case 0x35: //FLV2
		case 0x38: //FLV3
		case 0x39: //FLV3
		case 0x3C: //FLV4
		case 0x3D: //FLV4
		case 0x40: //FD1R
		case 0x41: //FAR
		case 0x44: //FRR
		case 0x45: //FD2R
			UpdateFEG();
			break;

		}
	} 

	static void initAll() {
		for (std::size_t i = 0; i < std::size(Chans); i++)
			Chans[i].Init(i, aica_reg);
	}
};

void (ChannelEx::*ChannelEx::STREAM_STEP_LUT[5][2][2])();
void (ChannelEx::*ChannelEx::STREAM_INITAL_STEP_LUT[5])();
void (ChannelEx::*ChannelEx::FEG_STEP_LUT[4])();

static SampleType DecodeADPCM(u32 sample, s32 prev, s32 quant)
{
	s32 sign = 1 - 2 * (sample / 8);

	const s32 data = sample & 7;

	/*(1 - 2 * L4) * (L3 + L2/2 +L1/4 + 1/8) * quantized width (Dn) + decode value (Xn - 1) */
	SampleType rv = (quant * (data * 2 + 1)) >> 3;
	if (rv > 0x7FFF)
		rv = 0x7FFF;
	rv = sign * rv + prev;

	return std::clamp(rv, -32768, 32767);
}

static s32 nextQuant(u32 sample, s32 quant) {
	return std::clamp((quant * adpcm_qs[sample & 7]) >> 8, 127, 24576);
}

template<typename T>
static T readAicaRam(u32 addr) {
	return *(const T *)&aica_ram[addr & ARAM_MASK & ~(sizeof(T) - 1)];
}

u32 ChannelEx::readAdpcm(u32 CA) const {
	return (readAicaRam<u8>(SA + (CA >> 1)) >> ((CA & 1) * 4)) & 0xF;
}

// The console decodes an ADPCM stream in whole words of 4 samples. When it loops,
// the rest of the last word and the start of the target's word are decoded, not played.
void ChannelEx::loopAdpcmStream(u32 begin, u32 wordEnd, u32 target, SampleType& prev, s32& quant) const
{
	const auto decode = [&](u32 begin, u32 end) {
		for (; begin < end; begin++)
		{
			const u32 sample = readAdpcm(begin);
			prev = DecodeADPCM(sample, prev, quant);
			quant = nextQuant(sample, quant);
		}
	};
	decode(begin, wordEnd);
	decode(target & ~3, target);
}

template<PCMSType PCMS, bool Last>
void ChannelEx::StepDecodeSample(u32 CA)
{
	// Only ADPCM needs all intermediate samples to be decoded. UpdateNoise makes the noise.
	if constexpr (PCMS == NOISE || (!Last && (PCMS == PCM16 || PCMS == PCM8)))
		return;

	u32 next_addr = CA + 1;
	const bool jumps = next_addr >= loop.LEA && loop.LEA > loop.LSA;
	if (jumps)
		next_addr = loop.LSA;

	SampleType s0, s1;
	switch(PCMS)
	{
	case PCM16:
		s0 = readAicaRam<s16>(SA + CA * 2);
		s1 = readAicaRam<s16>(SA + next_addr * 2);
		break;

	case PCM8:
		s0 = readAicaRam<s8>(SA + CA) << 8;
		s1 = readAicaRam<s8>(SA + next_addr) << 8;
		break;

	case ADPCM:
	case ADPCM_STREAM:
		{
			s32 q = adpcm.last_quant;
			if (CA == loop.LSA)
			{
				if (!adpcm.in_loop)
				{
					adpcm.in_loop = true;
					adpcm.loopstart_quant = q;
					adpcm.loopstart_prev_sample = this->s0;
				}
				else if (PCMS == ADPCM)
				{
					q = adpcm.loopstart_quant;
					this->s0 = adpcm.loopstart_prev_sample;
				}
			}
			const u32 sample = readAdpcm(CA);
			s0 = DecodeADPCM(sample, this->s0, q);
			// Only the current sample advances the quantizer. The next one is for interpolation.
			q = nextQuant(sample, q);
			adpcm.last_quant = q;
			if constexpr (Last)
			{
				SampleType prev = s0;
				if (PCMS == ADPCM_STREAM && jumps)
					loopAdpcmStream(CA + 1, (CA | 3) + 1, loop.LSA, prev, q);
				if (PCMS == ADPCM && next_addr == loop.LSA && adpcm.in_loop)
				{
					q = adpcm.loopstart_quant;
					prev = adpcm.loopstart_prev_sample;
				}
				s1 = DecodeADPCM(readAdpcm(next_addr), prev, q);
			}
			else {
				s1 = 0;
			}
		}
		break;
	}
	
	this->s0 = s0;
	this->s1 = s1;
}

template<PCMSType PCMS, bool LPCTL, bool LPSLNK>
void ChannelEx::StreamStep()
{
	u32 count = step >> STEP_BITS;
	step &= (1 << STEP_BITS) - 1;

	bool jumped = false;
	u32 decodeEnd = 0x10000;
	const u32 wordEnd = (CA | 3) + 1;
	if ((PCMS == ADPCM || PCMS == ADPCM_STREAM) && count > 1)
	{
		const bool reachesEnd = CA + count >= loop.LEA;
		// The console reads one word per sample. From the end of a word, 4 samples
		// need two words: it plays silence and skips them. Faster sounds aren't exact.
		adpcm.late = count == 4 && CA + 1 == wordEnd && !reachesEnd;
		if (adpcm.late)
			decodeEnd = 0;
		// Before a stream loops, only the current word is decoded
		else if (PCMS == ADPCM_STREAM && LPCTL && reachesEnd && loop.LEA > loop.LSA)
			decodeEnd = wordEnd;
	}
	// a sound that has ended moves no further
	while (count > 0 && enabled)
	{
		count--;

		u32 CA = (this->CA + 1) & 0xffff;

		if constexpr (LPSLNK)
		{
			if (AEG.state == EG_Attack && CA >= loop.LSA)
			{
				step_printf("[%d]LPSLNK : Switching to EG_Decay1 %X", ChannelNumber, AEG.GetValue());
				SetAegState(EG_Decay1);
			}
		}

		if (CA > loop.LSA)
			loop.passedStart = true;
		if (CA >= loop.LEA && loop.passedStart && !jumped)
		{
			// Once per sample. If LSA > LEA the voice runs on through the memory.
			loop.looped = true;
			if constexpr (LPCTL)
			{
				const u32 end = CA;
				CA = (CA + loop.LSA - loop.LEA) & 0xffff;
				if constexpr (PCMS == ADPCM_STREAM)
				{
					CA = (CA + count) & 0xffff;
					count = 0;
					loopAdpcmStream(end, wordEnd, CA, s0, adpcm.last_quant);
				}
				jumped = true;
			}
			else
				endSound();	// this position can be read for one sample
		}

		this->CA = CA;

		//keep adpcm up to date
		if (CA >= decodeEnd && !jumped)
			continue;
		if (count == 0)
			StepDecodeSample<PCMS, true>(CA);
		else
			StepDecodeSample<PCMS, false>(CA);
	}
}

// The tremolo's wave, from 0 to 254. The lowest bit is always 0.
inline u32 ChannelEx::TremoloWave() const
{
	const u8 state = lfo.state;
	switch ((LFOType)ccd->ALFOWS)
	{
	case LFOType::Sawtooth:
		return state & ~1;
	case LFOType::Square:
		return state & 0x80 ? 254 : 0;
	case LFOType::Triangle:
		return (u8)((state & 0x80 ? ~state : state) << 1);
	default:
		return noise.get(ChannelNumber) & ~1;
	}
}

// The pitch LFO's wave, from -128 to 126. The lowest bit is always 0.
inline s32 ChannelEx::PitchWave() const
{
	const u8 state = lfo.state;
	switch ((LFOType)ccd->PLFOWS)
	{
	case LFOType::Sawtooth:
		return (s8)state & ~1;
	case LFOType::Square:
		return state & 0x80 ? -128 : 126;
	case LFOType::Triangle:
		return (s8)((state + 64) & 0x80 ? ~state << 1 : state << 1);
	default:
		return (s8)(noise.get(ChannelNumber - 6) ^ 0x80) & ~1;
	}
}

void ChannelEx::AegStep()
{
	switch (AEG.state)
	{
	case EG_Attack:
		if (AEG.GetValue() == 0)
		{
			if (!ccd->LPSLNK)
			{
				aeg_printf("[%d]AEG_step : Switching to EG_Decay1", ChannelNumber);
				SetAegState(EG_Decay1);
			}
		}
		else if (AEG.AttackRate == 63)
			AEG.SetValue(0);
		else
		{
			const s32 level = AEG.GetValue();
			AEG.SetValue(std::max(0, level + ((~level * (s32)egStep(AEG.AttackRate)) >> 4)));
		}
		break;
	case EG_Decay1:
		if ((u32)AEG.GetValue() >= AEG.Decay2Value)
		{
			aeg_printf("[%d]AEG_step : Switching to EG_Decay2", ChannelNumber);
			SetAegState(EG_Decay2);
			break;
		}
		AEG.val += egStep(AEG.Decay1Rate) << EG_STEP_BITS;
		if (AEG.GetValue() >= AEG_SILENCE)
			stop();
		break;
	case EG_Decay2:
		AEG.val += egStep(AEG.Decay2Rate) << EG_STEP_BITS;
		if (AEG.GetValue() >= AEG_SILENCE)
			stop();
		break;
	case EG_Release: //only on key_off
		AEG.val += egStep(AEG.ReleaseRate) << EG_STEP_BITS;
		if (AEG.GetValue() >= AEG_SILENCE)
		{
			aeg_printf("[%d]AEG_step : EG_Release End @ %x", ChannelNumber, AEG.GetValue());
			stop();
		}
		break;
	}
}
template<EGState state>
void ChannelEx::FegStep()
{
	u32 delta;
	u32 target;
	switch(state)
	{
	case EG_Attack:
		delta = FEG.AttackRate;
		target = ccd->FLV1;
		break;
	case EG_Decay1:
		delta = FEG.Decay1Rate;
		target = ccd->FLV2;
		break;
	case EG_Decay2:
		delta = FEG.Decay2Rate;
		target = ccd->FLV3;
		break;
	case EG_Release:
		delta = FEG.ReleaseRate;
		target = ccd->FLV4;
		break;
	}
	delta = egStep(delta) << EG_STEP_BITS;
	target <<= EG_STEP_BITS;
	if (FEG.value < target)
	{
		u32 maxd = target - FEG.value;
		if (delta > maxd)
			delta = maxd;
		FEG.value += delta;
	}
	else if (FEG.value > target)
	{
		u32 maxd = FEG.value - target;
		if (delta > maxd)
			delta = maxd;
		FEG.value -= delta;
	}
	else if (FEG.state < EG_Decay2)
	{
		feg_printf("[%d]FEG_step : Switching to next state: %d Freq %d", ChannelNumber, (int)FEG.state + 1, target >> EG_STEP_BITS);
		SetFegState((EGState)((int)FEG.state + 1));
	}
}

// What an envelope adds in this sample at this rate (0-63). Measured on a Dreamcast.
static u32 egStep(u32 rate)
{
	// The slow rates skip some steps, the fast ones double some
	static constexpr u8 STEPS[4] = { 0xaa, 0xba, 0xee, 0xfe };
	static constexpr u8 DOUBLES[4] = { 0, 0x88, 0xaa, 0xee };
	if ((egClock & 1) != 0 || rate < 2)
		return 0;
	const u32 clock = egClock >> 1;
	if (rate < 48)
	{
		const u32 shift = 11 - (rate >> 2);
		if ((clock & ((1 << shift) - 1)) != 0)
			return 0;
		return (STEPS[rate & 3] >> ((clock >> shift) & 7)) & 1;
	}
	if (rate >= 60)
		return 8;
	return 1 << ((rate >> 2) - 12 + ((DOUBLES[rate & 3] >> (clock & 7)) & 1));
}

static void staticinitialise()
{
	ChannelEx::STREAM_STEP_LUT[PCM16][0][0] = &ChannelEx::StreamStep<PCM16, false, false>;
	ChannelEx::STREAM_STEP_LUT[PCM8][0][0] = &ChannelEx::StreamStep<PCM8, false, false>;
	ChannelEx::STREAM_STEP_LUT[ADPCM][0][0] = &ChannelEx::StreamStep<ADPCM, false, false>;
	ChannelEx::STREAM_STEP_LUT[ADPCM_STREAM][0][0] = &ChannelEx::StreamStep<ADPCM_STREAM, false, false>;
	ChannelEx::STREAM_STEP_LUT[NOISE][0][0] = &ChannelEx::StreamStep<NOISE, false, false>;

	ChannelEx::STREAM_STEP_LUT[PCM16][0][1] = &ChannelEx::StreamStep<PCM16, false, true>;
	ChannelEx::STREAM_STEP_LUT[PCM8][0][1] = &ChannelEx::StreamStep<PCM8, false, true>;
	ChannelEx::STREAM_STEP_LUT[ADPCM][0][1] = &ChannelEx::StreamStep<ADPCM, false, true>;
	ChannelEx::STREAM_STEP_LUT[ADPCM_STREAM][0][1] = &ChannelEx::StreamStep<ADPCM_STREAM, false, true>;
	ChannelEx::STREAM_STEP_LUT[NOISE][0][1] = &ChannelEx::StreamStep<NOISE, false, true>;

	ChannelEx::STREAM_STEP_LUT[PCM16][1][0] = &ChannelEx::StreamStep<PCM16, true, false>;
	ChannelEx::STREAM_STEP_LUT[PCM8][1][0] = &ChannelEx::StreamStep<PCM8, true, false>;
	ChannelEx::STREAM_STEP_LUT[ADPCM][1][0] = &ChannelEx::StreamStep<ADPCM, true, false>;
	ChannelEx::STREAM_STEP_LUT[ADPCM_STREAM][1][0] = &ChannelEx::StreamStep<ADPCM_STREAM, true, false>;
	ChannelEx::STREAM_STEP_LUT[NOISE][1][0] = &ChannelEx::StreamStep<NOISE, true, false>;

	ChannelEx::STREAM_STEP_LUT[PCM16][1][1] = &ChannelEx::StreamStep<PCM16, true, true>;
	ChannelEx::STREAM_STEP_LUT[PCM8][1][1] = &ChannelEx::StreamStep<PCM8, true, true>;
	ChannelEx::STREAM_STEP_LUT[ADPCM][1][1] = &ChannelEx::StreamStep<ADPCM, true, true>;
	ChannelEx::STREAM_STEP_LUT[ADPCM_STREAM][1][1] = &ChannelEx::StreamStep<ADPCM_STREAM, true, true>;
	ChannelEx::STREAM_STEP_LUT[NOISE][1][1] = &ChannelEx::StreamStep<NOISE, true, true>;

	ChannelEx::STREAM_INITAL_STEP_LUT[PCM16] = &ChannelEx::StepDecodeSampleInitial<PCM16>;
	ChannelEx::STREAM_INITAL_STEP_LUT[PCM8] = &ChannelEx::StepDecodeSampleInitial<PCM8>;
	ChannelEx::STREAM_INITAL_STEP_LUT[ADPCM] = &ChannelEx::StepDecodeSampleInitial<ADPCM>;
	ChannelEx::STREAM_INITAL_STEP_LUT[ADPCM_STREAM] = &ChannelEx::StepDecodeSampleInitial<ADPCM_STREAM>;
	ChannelEx::STREAM_INITAL_STEP_LUT[NOISE] = &ChannelEx::StepDecodeSampleInitial<NOISE>;

	ChannelEx::FEG_STEP_LUT[EG_Attack] = &ChannelEx::FegStep<EG_Attack>;
	ChannelEx::FEG_STEP_LUT[EG_Decay1] = &ChannelEx::FegStep<EG_Decay1>;
	ChannelEx::FEG_STEP_LUT[EG_Decay2] = &ChannelEx::FegStep<EG_Decay2>;
	ChannelEx::FEG_STEP_LUT[EG_Release] = &ChannelEx::FegStep<EG_Release>;

	for (std::size_t i = 1; i < std::size(volume_lut); i++)
		volume_lut[i] = (s32)((1 << 15) / pow(2.0, (15 - i) / 2.0));

	for (int i = 0; i < 256; i++)
		tl_lut[i] = (s32)((1 << 15) / pow(2.0, i / 16.0));
	//tl entries 256 to 1023 are 0
}
static OnLoad staticInit(staticinitialise);

ChannelEx ChannelEx::Chans[64];

#define Chans ChannelEx::Chans

void init()
{
	egClock = 0;
	keyChangePending = false;
	noise.init();
	ChannelEx::initAll();
	beep.init();
	dsp::init();
}

void term()
{
	dsp::term();
}

void WriteChannelReg(u32 channel, u32 reg, int size)
{
	Chans[channel].RegWrite(reg, size);
}

void ReadCommonReg(u32 reg,bool byte)
{
	switch(reg)
	{
	case 0x2808:
	case 0x2809:
		if (!midiSendBuffer.empty())
		{
			if (!byte || reg == 0x2808)
			{
				CommonData->MIBUF = midiSendBuffer.front();
				midiSendBuffer.pop_front();
			}
			CommonData->MIEMP = 0;
			CommonData->MIFUL = 1;
		}
		else
		{
			CommonData->MIEMP = 1;
			CommonData->MIFUL = 0;
		}
		CommonData->MIOVF = 0;
		CommonData->MOEMP = midiOutput.queued == 0;
		CommonData->MOFUL = midiOutput.queued == MidiOutput::SIZE;
		break;
	case 0x2810: // EG, SGC, LP
	case 0x2811:
		{
			ChannelEx& channel = Chans[CommonData->MSLC];
			
			CommonData->LP = channel.loop.looped;
			if (CommonData->AFSEL == 1)
			{
				CommonData->EG = channel.FEG.GetValue();
				CommonData->SGC = channel.FEG.state;
			}
			else
			{
				const s32 aeg = channel.AEG.GetValue();
				CommonData->EG = aeg >= AEG_SILENCE ? 0x1FFF : aeg;	// AEG is only 10 bits, FEG is 13 bits
				CommonData->SGC = channel.AEG.state;
			}

			if (!byte || reg == 0x2811)
				channel.loop.looped = 0;
		}
		break;
	case 0x2814: //CA
	case 0x2815: //CA
		CommonData->CA = Chans[CommonData->MSLC].CA;
		break;
	}
}

void vmuBeep(int on, int period)
{
	beep.update(on, period);
}

constexpr int CDDA_SIZE = 2352 / 2;
static s16 cdda_sector[CDDA_SIZE];
static u32 cdda_index = CDDA_SIZE;

void AICA_Sample()
{
	SampleType mixl,mixr;
	mixl = 0;
	mixr = 0;
	memset(dsp::state.MIXS, 0, sizeof(dsp::state.MIXS));

	ChannelEx::StepAll(mixl,mixr);
	
	//OK , generated all Channels  , now DSP/ect + final mix ;p
	//CDDA EXTS input
	
	if (cdda_index >= CDDA_SIZE)
	{
		cdda_index = 0;
		libCore_CDDA_Sector(cdda_sector);
	}
	s32 EXTS0L = cdda_sector[cdda_index];
	s32 EXTS0R = cdda_sector[cdda_index+1];
	cdda_index += 2;

	//Final MIX ..
	//Add CDDA / DSP effect(s)

	//CDDA
	VolumePan(EXTS0L, dsp_out_vol[16].EFSDL, dsp_out_vol[16].EFPAN, mixl, mixr);
	VolumePan(EXTS0R, dsp_out_vol[17].EFSDL, dsp_out_vol[17].EFPAN, mixl, mixr);

	DSPData->EXTS[0] = EXTS0L;
	DSPData->EXTS[1] = EXTS0R;

	if (config::DSPEnabled)
	{
		dsp::step();

		for (int i = 0; i < 16; i++)
			VolumePan(*(s16*)&DSPData->EFREG[i], dsp_out_vol[i].EFSDL, dsp_out_vol[i].EFPAN, mixl, mixr);
	}

#ifdef LIBRETRO
	if (settings.aica.muteAudio)
#else
	if (settings.input.fastForwardMode || settings.aica.muteAudio)
#endif
		return;

	if (config::VmuSound)
	{
		SampleType b = beep.getSample();
		mixl += b;
		mixr += b;
	}

	// Mono
	if (CommonData->Mono)
		mixl = mixr = FPs(mixl + mixr, 1);
	
	//MVOL !
	//we want to make sure mix* is *At least* 23 bits wide here, so 64 bit mul !
	u32 mvol = CommonData->MVOL;
	s32 val = volume_lut[mvol];
	mixl = (s32)FPMul<s64>(mixl, val, 15);
	mixr = (s32)FPMul<s64>(mixr, val, 15);

	if (CommonData->DAC18B)
	{
		//If 18 bit output , make it 16b :p
		mixl = FPs(mixl, 2);
		mixr = FPs(mixr, 2);
	}

	//Sample is ready ! clip/saturate and store :}

#ifdef CLIP_WARN
	if ((s16)mixl != mixl || (s16)mixr != mixr)
		printf("Clipped mixl %d mixr %d\n", mixl, mixr);
#endif

	mixl = std::clamp(mixl, -32768, 32767);
	mixr = std::clamp(mixr, -32768, 32767);

	WriteSample(mixr, mixl);
}

void serialize(Serializer& ser)
{
	ser << noise.samples;
	ser << noise.current;
	for (const ChannelEx& channel : Chans)
	{
		ser << channel.SA;
		ser << channel.CA;
		ser << channel.step;
		ser << channel.s0;
		ser << channel.s1;
		ser << channel.loop.looped;
		ser << channel.loop.passedStart;
		ser << channel.adpcm.last_quant;
		ser << channel.adpcm.loopstart_quant;
		ser << channel.adpcm.loopstart_prev_sample;
		ser << channel.adpcm.in_loop;
		ser << channel.adpcm.late;

		ser << channel.AEG.val;
		ser << channel.AEG.state;
		ser << channel.FEG.value;
		ser << channel.FEG.state;
		ser << channel.FEG.prev1;
		ser << channel.FEG.prev2;
		ser << channel.FEG.fractSave;

		ser << channel.lfo.counter;
		ser << channel.lfo.state;
		ser << channel.enabled;
	}
	beep.serialize(ser);
	ser << cdda_sector;
	ser << cdda_index;
	ser << keyChangePending;
	ser << egClock;
	ser << (u32)midiSendBuffer.size();
	for (u8 b : midiSendBuffer)
		ser << b;
}

void deserialize(Deserializer& deser)
{
	if (deser.version() >= Deserializer::V64)
	{
		deser >> noise.samples;
		deser >> noise.current;
	}
	else
		noise.init();
	for (ChannelEx& channel : Chans)
	{
		channel.quiet = true;
		deser >> channel.SA;
		deser >> channel.CA;
		deser >> channel.step;
		if (deser.version() < Deserializer::V64)
			channel.step <<= ChannelEx::STEP_BITS - 10;	// it had 10 fraction bits
		channel.UpdatePitch();
		deser >> channel.s0;
		deser >> channel.s1;
		deser >> channel.loop.looped;
		if (deser.version() >= Deserializer::V64)
			deser >> channel.loop.passedStart;
		else
			channel.loop.passedStart = channel.CA > channel.ccd->LSA;
		channel.UpdateLoop();
		deser >> channel.adpcm.last_quant;
		deser >> channel.adpcm.loopstart_quant;
		deser >> channel.adpcm.loopstart_prev_sample;
		deser >> channel.adpcm.in_loop;
		if (deser.version() >= Deserializer::V64)
			deser >> channel.adpcm.late;
		else
		{
			channel.adpcm.late = false;
			deser.skip<u32>();	// its own noise
		}
		channel.UpdateAtts();
		channel.UpdateDSPMIX();

		deser >> channel.AEG.val;
		deser >> channel.AEG.state;
		channel.SetAegState(channel.AEG.state);
		channel.UpdateAEG();
		deser >> channel.FEG.value;
		deser >> channel.FEG.state;
		deser >> channel.FEG.prev1;
		deser >> channel.FEG.prev2;
		if (deser.version() >= Deserializer::V56) {
			deser >> channel.FEG.fractSave;
		}
		else
		{
			channel.FEG.fractSave = 0;
			channel.FEG.prev1 = 0;
			channel.FEG.prev2 = 0;
		}
		channel.SetFegState(channel.FEG.state);
		channel.UpdateFEG();
		channel.UpdateStreamStep();

		deser >> channel.lfo.counter;
		deser >> channel.lfo.state;
		channel.UpdateLFO();
		bool playing;
		deser >> playing;
		// A key off can start the release after a non-looping sound has ended.
		channel.setActivity(playing, !playing && channel.AEG.GetValue() < AEG_SILENCE);
		channel.quiet = false;
	}
	beep.deserialize(deser);
	deser >> cdda_sector;
	deser >> cdda_index;
	if (deser.version() >= Deserializer::V64)
	{
		deser >> keyChangePending;
		deser >> egClock;
	}
	else
	{
		keyChangePending = false;
		egClock = 0;
	}
	midiSendBuffer.clear();
	u32 size;
	deser >> size;
	for (u32 i = 0; i < size; i++)
	{
		u8 b;
		deser >> b;
		midiSendBuffer.push_back(b);
	}
}

u64 memoryUse()
{
	static ChannelEx::ChannelList adpcm;
	u64 use = playingChannels & ~adpcmChannels;
	for (const ChannelEx *channel : adpcm(playingChannels & adpcmChannels))
		use |= (u64)channel->readsAdpcmMemory() << channel->ChannelNumber;
	return use;
}

} // namespace aica::sgc
