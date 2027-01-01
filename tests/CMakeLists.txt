option(BUILD_GMOCK "Builds the googlemock subproject" OFF)
option(INSTALL_GTEST "Enable installation of googletest. (Projects embedding googletest may want to turn this OFF.)" OFF)
if(WIN32)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE GTest::gtest_main)

# HttpTest drives libcurl directly. The core only links curl where it is the
# HTTP client (not on Apple, which uses NSURLConnection), so the test binary
# needs it explicitly there. The macOS SDK ships libcurl.
if(APPLE)
    find_package(CURL REQUIRED)
    target_link_libraries(${PROJECT_NAME} PRIVATE CURL::libcurl)
endif()
        
target_include_directories(${PROJECT_NAME} PUBLIC inc)
target_sources(${PROJECT_NAME} PRIVATE
        src/CheatManagerTest.cpp
        src/ConfigFileTest.cpp
        src/div32_test.cpp
        src/test_stubs.cpp
        src/RZipTest.cpp
        src/SDLDisplayTest.cpp
        src/serialize_test.cpp
        src/AicaArmTest.cpp
        src/AicaStateTest.cpp
        src/Sh4DynarecTest.cpp
        src/Sh4InterpreterTest.cpp
        src/SorterTest.cpp
        src/MmuTest.cpp
        src/WinCEMmuTest.cpp
        src/HttpTest.cpp
        src/IniFileTest.cpp
        src/audio/AudioCaptureTest.cpp
        src/hw/modem/v42Test.cpp
        src/hw/modem/v42bisTest.cpp
        src/hw/gdrom/GdromSubcodeTest.cpp
        src/hw/gdrom/HddFolderTest.cpp
        src/hw/gdrom/HddTest.cpp
        src/hw/pvr/SpgTest.cpp
        src/hw/sh4/modules/SciTest.cpp
        src/hw/sh4/modules/TimerTest.cpp
        src/imgread/ChdTest.cpp
        src/imgread/CueTest.cpp
        src/imgread/GdiTest.cpp
        src/imgread/IsoFsTest.cpp
        src/input/ButtonComboTest.cpp
        src/input/GamepadInputHandlingTest.cpp
        src/input/MultiBindMappingTest.cpp
        src/input/MouseTest.cpp
        src/input/InputDefTest.cpp
        src/input/InputMappingConfigFileTest.cpp
        src/input/InputSetTest.cpp
        src/input/NaomiExtraButtonsTest.cpp
        src/input/SDLControllerMappingTest.cpp
        src/oslib/I18nTest.cpp
        src/rend/FramebufferWriteTest.cpp
        src/rend/opengl/GlShaderTest.cpp
        src/rend/opengl/GlOITShaderTest.cpp
        src/rend/vulkan/VkShaderTest.cpp
        src/rend/vulkan/VkOITShaderTest.cpp
        src/util/Md5SumTest.cpp
        src/util/PeriodicThreadTest.cpp
        src/util/TsQueueTest.cpp
        src/util/WorkerThreadTest.cpp)
