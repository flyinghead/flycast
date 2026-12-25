#include "gtest/gtest.h"

#include "emulator.h"
#include "hw/maple/maple_cfg.h"
#include "hw/maple/maple_devs.h"
#include "hw/naomi/naomi_cart.h"
#include "hw/naomi/naomi_roms.h"
#include "input/gamepad_device.h"
#include "input/mapping.h"
#include "network/ggpo.h"

#include <array>
#include <cstring>

namespace {

const Game *findNaomiGame(const char *name)
{
	for (int i = 0; Games[i].name != nullptr; i++)
		if (strcmp(Games[i].name, name) == 0)
			return &Games[i];
	return nullptr;
}

class ExtraButtonsGamepadStub : public GamepadDevice
{
public:
	ExtraButtonsGamepadStub() : GamepadDevice(0, "ExtraButtonsGamepadStub")
	{
		set_maple_port(0);
		input_mapper = getDefaultMapping();
	}

	std::shared_ptr<InputMapping> getDefaultMapping() override
	{
		auto mapping = std::make_shared<InputMapping>();
		mapping->set_button(DC_BTN_9, 90);
		mapping->set_button(DC_BTN_10, 91);
		mapping->set_button(DC_BTN_11, 92);
		mapping->set_button(DC_BTN_12, 93);
		mapping->set_button(DC_BTN_13, 94);
		mapping->set_button(DC_BTN_14, 95);
		mapping->set_axis(DC_BTN_9, 42, true);
		return mapping;
	}
};

// Queries a JVS board via Maple MIE RawDma subcommand 0x17 (transmit) + 0x15 (receive)
// for JVS command 0x20 (read digital inputs for 2 players, 2 bytes each).
void readJvsDigitalInputs(maple_base& mie, u16& p1, u16& p2)
{
	alignas(u32) u8 txBuf[20] {};
	txBuf[0] = MDC_JVSCommand;	// Maple command (header word)
	txBuf[4 + 0] = 0x17;		// Transmit without repeat
	txBuf[4 + 5] = 0;			// channel 0
	txBuf[4 + 6] = 1;			// node 1
	txBuf[4 + 7] = 3;			// JVS payload length
	txBuf[4 + 8] = 0x20;		// Read digital inputs
	txBuf[4 + 9] = 2;			// 2 players
	txBuf[4 + 10] = 2;			// 2 bytes per player

	u32 outBuf[64] {};
	u32 outLen = mie.RawDma(reinterpret_cast<const u32 *>(txBuf), sizeof(txBuf), outBuf);
	ASSERT_GE(outLen, 4u);
	ASSERT_EQ(outBuf[0] & 0xff, MDRS_JVSReply);

	alignas(u32) u8 rxBuf[12] {};
	rxBuf[0] = MDC_JVSCommand;	// Maple command (header word)
	rxBuf[4 + 0] = 0x15;		// Receive JVS data
	rxBuf[4 + 1] = 0;			// channel 0
	memset(outBuf, 0, sizeof(outBuf));
	outLen = mie.RawDma(reinterpret_cast<const u32 *>(rxBuf), sizeof(rxBuf), outBuf);
	ASSERT_GE(outLen, 4u);
	ASSERT_EQ(outBuf[0] & 0xff, MDRS_JVSReply);

	const u8 *bytes = reinterpret_cast<const u8 *>(outBuf);
	// 4-byte Maple reply header + 19-byte MIE reply header (23 bytes total), followed by
	// [node_id, status, len, 0xE0, 0x00, jvs_len, status(1), report(1), test, p1_hi, p1_lo, p2_hi, p2_lo, ...]
	ASSERT_GE(outLen, 23u + 13u);
	const u8 *jvs = bytes + 23 + 3; // skip Maple+MIE header and [node_id, 0, len]
	ASSERT_EQ(jvs[0], 0xE0);
	ASSERT_EQ(jvs[3], 1); // JVS status OK
	ASSERT_EQ(jvs[4], 1); // 0x20 report OK
	p1 = (u16(jvs[6]) << 8) | jvs[7];
	p2 = (u16(jvs[8]) << 8) | jvs[9];
}

class NaomiExtraButtonsTest : public ::testing::Test
{
protected:
	int savedSystem = DC_PLATFORM_DREAMCAST;
	InputDescriptors *savedInputs = nullptr;
	std::string savedGameId;
	bool savedSlave = false;
	int savedDrivingSimSlave = 0;

	void SetUp() override
	{
		savedSystem = settings.platform.system;
		savedInputs = NaomiGameInputs;
		savedGameId = settings.content.gameId;
		savedSlave = settings.naomi.slave;
		savedDrivingSimSlave = settings.naomi.drivingSimSlave;

		settings.platform.system = DC_PLATFORM_NAOMI;
		settings.content.gameId.clear();
		settings.naomi.slave = false;
		settings.naomi.drivingSimSlave = 0;
		for (int i = 0; i < 4; i++)
		{
			kcode[i] = ~0u;
			mapleInputState[i] = {};
		}
	}

	void TearDown() override
	{
		settings.platform.system = savedSystem;
		NaomiGameInputs = savedInputs;
		settings.content.gameId = savedGameId;
		settings.naomi.slave = savedSlave;
		settings.naomi.drivingSimSlave = savedDrivingSimSlave;
		for (int i = 0; i < 4; i++)
		{
			kcode[i] = ~0u;
			mapleInputState[i] = {};
		}
	}
};

} // namespace

TEST_F(NaomiExtraButtonsTest, GamepadExtraButtonsUpdateKcode)
{
	ExtraButtonsGamepadStub gamepad;

	const DreamcastKey keys[] = { DC_BTN_9, DC_BTN_10, DC_BTN_11, DC_BTN_12, DC_BTN_13, DC_BTN_14 };
	for (u32 i = 0; i < std::size(keys); i++)
	{
		gamepad.gamepad_btn_input(90 + i, true);
		EXPECT_EQ(kcode[0], ~static_cast<u32>(keys[i]));
		gamepad.gamepad_btn_input(90 + i, false);
		EXPECT_EQ(kcode[0], ~0u);
	}

	// Analog axis mapped to extra digital button
	gamepad.gamepad_axis_input(42, 30000);
	EXPECT_EQ(kcode[0], ~static_cast<u32>(DC_BTN_9));
	gamepad.clearButtonMapping(0, DC_BTN_9);
	EXPECT_EQ(kcode[0], ~0u);
}

TEST_F(NaomiExtraButtonsTest, VonotQmButtonNameAndJvsOutput)
{
	const Game *vonot = findNaomiGame("vonot");
	ASSERT_NE(vonot, nullptr);
	ASSERT_NE(vonot->inputs, nullptr);
	NaomiGameInputs = vonot->inputs;

	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_A), "L TRIGGER");
	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_B), "L TURBO");
	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_C), "R TRIGGER");
	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_9), "QM");
	EXPECT_EQ(GetCurrentGameButtonName(DC_BTN_INSERT_CARD), nullptr);

	auto dev = MIE::Create();
	auto *mie = dynamic_cast<maple_base *>(dev.get());
	ASSERT_NE(mie, nullptr);

	u16 p1 = 0, p2 = 0;

	// Nothing pressed
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, 0u);

	// Pressing Button 9 (QM) asserts JVS P1 Button 3 (NAOMI_BTN2_KEY) without affecting P2
	mapleInputState[0].kcode = ~static_cast<u32>(DC_BTN_9);
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, static_cast<u16>(NAOMI_BTN2_KEY));
	EXPECT_EQ(p2, 0u);

	// Pressing Button 3 (R TRIGGER) asserts JVS P2 Button 1 (NAOMI_BTN0_KEY) without affecting P1
	mapleInputState[0].kcode = ~static_cast<u32>(DC_BTN_C);
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, static_cast<u16>(NAOMI_BTN0_KEY));

	// Pressing Insert Card must NOT trigger QM or any JVS button
	mapleInputState[0].kcode = ~static_cast<u32>(DC_BTN_INSERT_CARD);
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, 0u);
}

#ifdef NAOMI_MULTIBOARD
TEST_F(NaomiExtraButtonsTest, DrvsimExtraButtonsAndAlwaysOn)
{
	const Game *drvsim = findNaomiGame("sgdrvsim");
	ASSERT_NE(drvsim, nullptr);
	ASSERT_NE(drvsim->inputs, nullptr);
	NaomiGameInputs = drvsim->inputs;

	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_9), "Shift 1");
	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_10), "Washer");
	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_11), "Hazard");
	EXPECT_STREQ(GetCurrentGameButtonName(DC_BTN_12), "Wiper Lo");
	// Always-on unmappable buttons must not show up on user-mappable controls
	EXPECT_EQ(GetCurrentGameButtonName(DC_BTN_RELOAD), nullptr);
	EXPECT_EQ(GetCurrentGameButtonName(DC_BTN_INSERT_CARD), nullptr);

	auto dev = MIE::Create();
	auto *mie = dynamic_cast<maple_base *>(dev.get());
	ASSERT_NE(mie, nullptr);

	const u16 alwaysOnP2 = static_cast<u16>(NAOMI_BTN2_KEY | NAOMI_DOWN_KEY);
	u16 p1 = 0, p2 = 0;

	// Baseline: BELT and IG-ON always asserted on P2
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, alwaysOnP2);

	// Button 9 -> Shift 1 (P2 BTN1)
	mapleInputState[0].kcode = ~static_cast<u32>(DC_BTN_9);
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, static_cast<u16>(alwaysOnP2 | NAOMI_BTN1_KEY));

	// Button 10 -> Washer (P2 UP)
	mapleInputState[0].kcode = ~static_cast<u32>(DC_BTN_10);
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, static_cast<u16>(alwaysOnP2 | NAOMI_UP_KEY));

	// Button 11 -> Hazard (P2 RIGHT)
	mapleInputState[0].kcode = ~static_cast<u32>(DC_BTN_11);
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, static_cast<u16>(alwaysOnP2 | NAOMI_RIGHT_KEY));

	// Button 12 -> Wiper Lo (P2 START)
	mapleInputState[0].kcode = ~static_cast<u32>(DC_BTN_12);
	readJvsDigitalInputs(*mie, p1, p2);
	EXPECT_EQ(p1, 0u);
	EXPECT_EQ(p2, static_cast<u16>(alwaysOnP2 | NAOMI_START_KEY));
}
#endif

#ifdef USE_GGPO
TEST(GgpoInputsTest, ExtraButtonsAndTriggersRoundTrip)
{
	MapleInputState in;
	const u32 pressed = DC_BTN_A | DC_BTN_START | DC_BTN_INSERT_CARD
		| DC_BTN_9 | DC_BTN_11 | DC_BTN_14;
	in.kcode = ~pressed;
	in.halfAxes[PJTI_L] = 0x8000;
	in.halfAxes[PJTI_R] = 0xffff;
	in.fullAxes[PJAI_X1] = 0x4200;
	in.fullAxes[PJAI_Y1] = -0x3100;

	std::array<u8, 10> wire{};
	ggpo::packInputs(in, wire.data(), wire.size(), 2, false, false, false);

	MapleInputState out;
	ggpo::unpackInputs(wire.data(), 6, out, 2, false, false, false);

	EXPECT_EQ(out.kcode, ~pressed);
	EXPECT_EQ(out.halfAxes[PJTI_L], 0xffff);
	EXPECT_EQ(out.halfAxes[PJTI_R], 0xffff);
	EXPECT_EQ(out.fullAxes[PJAI_X1], 0x4200);
	EXPECT_EQ(out.fullAxes[PJAI_Y1], -0x3100);

	// Extra buttons without triggers must not assert triggers, and 4-byte non-analog packets work
	MapleInputState extraOnly;
	extraOnly.kcode = ~static_cast<u32>(DC_BTN_9 | DC_BTN_10 | DC_BTN_12 | DC_BTN_13);
	wire.fill(0);
	ggpo::packInputs(extraOnly, wire.data(), wire.size(), 0, false, false, false);

	MapleInputState outExtra;
	ggpo::unpackInputs(wire.data(), 4, outExtra, 0, false, false, false);
	EXPECT_EQ(outExtra.kcode, extraOnly.kcode);
	EXPECT_EQ(outExtra.halfAxes[PJTI_L], 0u);
	EXPECT_EQ(outExtra.halfAxes[PJTI_R], 0u);
}

TEST(GgpoInputsTest, KeyboardModifiersAndMouseButtonsRoundTrip)
{
	// Keyboard mode: shift modifiers and keycodes survive without leaking into extra kcode bits
	{
		MapleInputState in;
		in.kcode = ~static_cast<u32>(DC_BTN_A | DC_BTN_B);
		in.halfAxes[PJTI_L] = 0x4000;
		in.keyboard.shift = 0xA5;
		const u8 keys[6] = { 0x04, 0x05, 0x1E, 0x28, 0x00, 0x00 };
		memcpy(in.keyboard.key, keys, sizeof(keys));

		std::array<u8, 10> wire{};
		ggpo::packInputs(in, wire.data(), wire.size(), 0, false, true, false);

		MapleInputState out;
		ggpo::unpackInputs(wire.data(), wire.size(), out, 0, false, true, false);
		EXPECT_EQ(out.kcode, ~static_cast<u32>(DC_BTN_A | DC_BTN_B));
		EXPECT_EQ(out.halfAxes[PJTI_L], 0xffff);
		EXPECT_EQ(out.halfAxes[PJTI_R], 0u);
		EXPECT_EQ(out.keyboard.shift, 0xA5);
		EXPECT_EQ(memcmp(out.keyboard.key, keys, sizeof(keys)), 0);
	}

	// Mouse mode: active-low mouseButtons (bits 0..3) and deltas survive without leaking into extra kcode bits
	{
		MapleInputState in;
		in.kcode = ~static_cast<u32>(DC_BTN_START);
		in.halfAxes[PJTI_R] = 0x4000;
		in.mouseButtons = static_cast<u8>(~0x05);
		in.relPos.x = -12;
		in.relPos.y = 34;
		in.relPos.wheel = -2;

		std::array<u8, 10> wire{};
		ggpo::packInputs(in, wire.data(), wire.size(), 0, false, false, true);

		MapleInputState out;
		ggpo::unpackInputs(wire.data(), wire.size(), out, 0, false, false, true);
		EXPECT_EQ(out.kcode, ~static_cast<u32>(DC_BTN_START));
		EXPECT_EQ(out.halfAxes[PJTI_L], 0u);
		EXPECT_EQ(out.halfAxes[PJTI_R], 0xffff);
		EXPECT_EQ(out.mouseButtons, static_cast<u8>(~0x05));
		EXPECT_EQ(out.relPos.x, -12);
		EXPECT_EQ(out.relPos.y, 34);
		EXPECT_EQ(out.relPos.wheel, -2);
	}
}
#endif
