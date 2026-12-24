#include "gtest/gtest.h"

#include <filesystem>
#include <fstream>
#include <sstream>

#include "input/mapping.h"

class InputMappingConfigFileTest : public ::testing::Test
{
protected:
    static constexpr const char* CONFIG_FILE_NAME = "InputMappingConfigFileTest";
    static constexpr const char* CONFIG_SAVE_DIR = "mappings";

    std::filesystem::path getConfigFilepath()
    {
        return std::filesystem::path(CONFIG_SAVE_DIR) / CONFIG_FILE_NAME;
    }

    void removeConfigFile()
    {
        std::filesystem::remove(getConfigFilepath());
    }

    void writeConfigFile(const std::string& contents)
    {
        std::ofstream configFile(getConfigFilepath());
        configFile << contents;
        configFile.close();
    }

    void SetUp() override
    {
        removeConfigFile();
    }

    void TearDown() override
    {
        removeConfigFile();
    }
};

TEST_F(InputMappingConfigFileTest, save)
{
    // Arrange
    InputMapping inputMapping;
    const DreamcastKey mappedKey1 = DreamcastKey::EMU_BTN_MENU;
    const InputMapping::ButtonCombo combo1{
        InputMapping::InputSet{
            InputMapping::InputDef{191, InputMapping::InputDef::InputType::AXIS_NEG},
            InputMapping::InputDef{123, InputMapping::InputDef::InputType::BUTTON},
            InputMapping::InputDef{987, InputMapping::InputDef::InputType::AXIS_POS}
        },
        true
    };
    inputMapping.set_button(mappedKey1, combo1);
    const DreamcastKey mappedKey2 = DreamcastKey::EMU_BTN_SAVESTATE;
    const InputMapping::ButtonCombo combo2{
        InputMapping::InputSet{
            InputMapping::InputDef{321, InputMapping::InputDef::InputType::BUTTON},
            InputMapping::InputDef{789, InputMapping::InputDef::InputType::AXIS_POS},
            InputMapping::InputDef{1, InputMapping::InputDef::InputType::AXIS_NEG}
        },
        false
    };
    inputMapping.set_button(mappedKey2, combo2);
    const DreamcastKey mappedKey3 = DreamcastKey::EMU_BTN_LOADSTATE;
    const InputMapping::ButtonCombo combo3{
        InputMapping::InputSet{
            InputMapping::InputDef{987, InputMapping::InputDef::InputType::AXIS_POS},
            InputMapping::InputDef{123, InputMapping::InputDef::InputType::BUTTON},
            InputMapping::InputDef{191, InputMapping::InputDef::InputType::AXIS_NEG}
        },
        true
    };
    inputMapping.set_button(mappedKey3, combo3);
    inputMapping.set_button(DreamcastKey::DC_BTN_A, 100);
    inputMapping.set_button(DreamcastKey::DC_BTN_B, 200);
    inputMapping.set_axis(DreamcastKey::DC_AXIS_LT, 1, true);
    inputMapping.set_axis(DreamcastKey::DC_AXIS_RT, 2, true);
    inputMapping.set_axis(DreamcastKey::DC_AXIS_UP, 3, true);
    inputMapping.set_axis(DreamcastKey::DC_AXIS_DOWN, 3, false);
    inputMapping.name = "save test case";
    inputMapping.dead_zone = 0.33;
    inputMapping.rumblePower = 98;
    inputMapping.saturation = 0.50;

    // Act
    inputMapping.save(CONFIG_FILE_NAME);

    // Assert
    std::ifstream configFile(getConfigFilepath());
    std::ostringstream buffer;
    buffer << configFile.rdbuf();
    ASSERT_EQ(buffer.str(), R"([analog]
bind0 = 1+:btn_trigger_left
bind1 = 2+:btn_trigger_right
bind2 = 3-:btn_analog_down
bind3 = 3+:btn_analog_up

[combo]
bind0 = 321,789+,1-:btn_quick_save:0
bind1 = 987+,123,191-:btn_jump_state:1
bind2 = 191-,123,987+:btn_menu:1

[digital]
bind0 = 100:btn_a
bind1 = 200:btn_b

[emulator]
dead_zone = 33
mapping_name = save test case
rumble_power = 98
saturation = 50
triggers = 
version = 4

)");
}

TEST_F(InputMappingConfigFileTest, load)
{
    // Arrange
    const std::string fileData = R"([analog]
bind0 = 1+:btn_trigger_left
bind1 = 2+:btn_trigger_right
bind2 = 3-:btn_analog_down
bind3 = 3+:btn_analog_up

[combo]
bind0 = 321,789+,1-:btn_quick_save:0
bind1 = 987+,123,191-:btn_jump_state:1
bind2 = 191-,123,987+:btn_menu:1

[digital]
bind0 = 100:btn_a
bind1 = 200:btn_b

[emulator]
dead_zone = 33
mapping_name = save test case
rumble_power = 98
saturation = 50
version = 4)";
    writeConfigFile(fileData);

    // Act
    std::shared_ptr<InputMapping> inputMapping = InputMapping::LoadMapping(CONFIG_FILE_NAME);

    // Assert
    const DreamcastKey mappedKey1 = DreamcastKey::EMU_BTN_MENU;
    const InputMapping::ButtonCombo combo1{
        InputMapping::InputSet{
            InputMapping::InputDef{191, InputMapping::InputDef::InputType::AXIS_NEG},
            InputMapping::InputDef{123, InputMapping::InputDef::InputType::BUTTON},
            InputMapping::InputDef{987, InputMapping::InputDef::InputType::AXIS_POS}
        },
        true
    };
    EXPECT_EQ(inputMapping->get_button_combo(0, mappedKey1), combo1);
    const DreamcastKey mappedKey2 = DreamcastKey::EMU_BTN_SAVESTATE;
    const InputMapping::ButtonCombo combo2{
        InputMapping::InputSet{
            InputMapping::InputDef{321, InputMapping::InputDef::InputType::BUTTON},
            InputMapping::InputDef{789, InputMapping::InputDef::InputType::AXIS_POS},
            InputMapping::InputDef{1, InputMapping::InputDef::InputType::AXIS_NEG}
        },
        false
    };
    EXPECT_EQ(inputMapping->get_button_combo(0, mappedKey2), combo2);
    const DreamcastKey mappedKey3 = DreamcastKey::EMU_BTN_LOADSTATE;
    const InputMapping::ButtonCombo combo3{
        InputMapping::InputSet{
            InputMapping::InputDef{987, InputMapping::InputDef::InputType::AXIS_POS},
            InputMapping::InputDef{123, InputMapping::InputDef::InputType::BUTTON},
            InputMapping::InputDef{191, InputMapping::InputDef::InputType::AXIS_NEG}
        },
        true
    };
    EXPECT_EQ(inputMapping->get_button_combo(0, mappedKey3), combo3);
    EXPECT_EQ(inputMapping->get_button_code(0, DreamcastKey::DC_BTN_A), 100);
    EXPECT_EQ(inputMapping->get_button_code(0, DreamcastKey::DC_BTN_B), 200);
    EXPECT_EQ(inputMapping->get_axis_code(0, DreamcastKey::DC_AXIS_LT), (std::pair<u32,bool>(1, true)));
    EXPECT_EQ(inputMapping->get_axis_code(0, DreamcastKey::DC_AXIS_RT), (std::pair<u32,bool>(2, true)));
    EXPECT_EQ(inputMapping->get_axis_code(0, DreamcastKey::DC_AXIS_UP), (std::pair<u32,bool>(3, true)));
    EXPECT_EQ(inputMapping->get_axis_code(0, DreamcastKey::DC_AXIS_DOWN), (std::pair<u32,bool>(3, false)));
    EXPECT_EQ(inputMapping->name, "save test case");
    EXPECT_NEAR(inputMapping->dead_zone, 0.33, 1e-3);
    EXPECT_EQ(inputMapping->rumblePower, 98);
    EXPECT_NEAR(inputMapping->saturation, 0.50, 1e-3);
}

// This doesn't really belong here but too lazy to make a new test
TEST_F(InputMappingConfigFileTest, clear_makes_dirty)
{
    const std::string fileData = R"([analog]
bind0 = 1+:btn_trigger_left
bind1 = 2+:btn_trigger_right
bind2 = 3-:btn_analog_down
bind3 = 3+:btn_analog_up

[combo]
bind0 = 321,789+,1-:btn_quick_save:0
bind1 = 987+,123,191-:btn_jump_state:1
bind2 = 191-,123,987+:btn_menu:1

[digital]
bind0 = 100:btn_a
bind1 = 200:btn_b

[emulator]
dead_zone = 33
mapping_name = clear test case
rumble_power = 98
saturation = 50
version = 4)";

    writeConfigFile(fileData);
    std::shared_ptr<InputMapping> inputMapping = InputMapping::LoadMapping(CONFIG_FILE_NAME);
    inputMapping->clear_button(0, DreamcastKey::DC_BTN_A);
    EXPECT_TRUE(inputMapping->is_dirty());

    InputMapping::ClearMappings();
    inputMapping = InputMapping::LoadMapping(CONFIG_FILE_NAME);
    inputMapping->clear_axis(0, DreamcastKey::DC_AXIS_UP);
    EXPECT_TRUE(inputMapping->is_dirty());
}

TEST_F(InputMappingConfigFileTest, extra_buttons_roundtrip_all_ports)
{
    InputMapping::ClearMappings();
    InputMapping inputMapping;
    inputMapping.name = "extra buttons test";
    // Port 0: verify keys ending in '1', '2', '3' (btn_11..btn_13) are not misparsed as ports
    inputMapping.set_button(0, DreamcastKey::DC_BTN_9, 109);
    inputMapping.set_button(0, DreamcastKey::DC_BTN_10, 110);
    inputMapping.set_button(0, DreamcastKey::DC_BTN_11, 111);
    inputMapping.set_button(0, DreamcastKey::DC_BTN_12, 112);
    inputMapping.set_button(0, DreamcastKey::DC_BTN_13, 113);
    inputMapping.set_button(0, DreamcastKey::DC_BTN_14, 114);
    // Ports 1..3: verify multi-port suffix parsing still works for all extra buttons
    inputMapping.set_button(1, DreamcastKey::DC_BTN_9, 209);
    inputMapping.set_button(1, DreamcastKey::DC_BTN_11, 211);
    inputMapping.set_button(2, DreamcastKey::DC_BTN_12, 312);
    inputMapping.set_button(3, DreamcastKey::DC_BTN_13, 413);
    inputMapping.set_button(3, DreamcastKey::DC_BTN_14, 414);
    // Axis mapped to extra button on port 0 and port 2
    inputMapping.set_axis(0, DreamcastKey::DC_BTN_11, 5, true);
    inputMapping.set_axis(2, DreamcastKey::DC_BTN_12, 6, false);

    ASSERT_TRUE(inputMapping.save(CONFIG_FILE_NAME));

    InputMapping::ClearMappings();
    std::shared_ptr<InputMapping> loaded = InputMapping::LoadMapping(CONFIG_FILE_NAME);
    ASSERT_NE(loaded, nullptr);

    EXPECT_EQ(loaded->get_button_code(0, DreamcastKey::DC_BTN_9), 109u);
    EXPECT_EQ(loaded->get_button_code(0, DreamcastKey::DC_BTN_10), 110u);
    EXPECT_EQ(loaded->get_button_code(0, DreamcastKey::DC_BTN_11), 111u);
    EXPECT_EQ(loaded->get_button_code(0, DreamcastKey::DC_BTN_12), 112u);
    EXPECT_EQ(loaded->get_button_code(0, DreamcastKey::DC_BTN_13), 113u);
    EXPECT_EQ(loaded->get_button_code(0, DreamcastKey::DC_BTN_14), 114u);

    EXPECT_EQ(loaded->get_button_code(1, DreamcastKey::DC_BTN_9), 209u);
    EXPECT_EQ(loaded->get_button_code(1, DreamcastKey::DC_BTN_11), 211u);
    EXPECT_EQ(loaded->get_button_code(2, DreamcastKey::DC_BTN_12), 312u);
    EXPECT_EQ(loaded->get_button_code(3, DreamcastKey::DC_BTN_13), 413u);
    EXPECT_EQ(loaded->get_button_code(3, DreamcastKey::DC_BTN_14), 414u);

    EXPECT_EQ(loaded->get_axis_code(0, DreamcastKey::DC_BTN_11), (std::pair<u32, bool>(5, true)));
    EXPECT_EQ(loaded->get_axis_code(2, DreamcastKey::DC_BTN_12), (std::pair<u32, bool>(6, false)));
}
