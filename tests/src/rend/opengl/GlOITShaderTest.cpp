#include "gtest/gtest.h"
#include "types.h"
#include "rend/gl4/gl4.h"
#include "sdl/sdl.h"
#include "ui/gui.h"
#include "log/LogManager.h"

class OpenGLOITShaderTest : public ::testing::Test
{
protected:
	static void SetUpTestSuite()
	{
		gui_init();
		sdl_window_create();
		findGLVersion();
		glcache.DisableCache();
	}
	static void TearDownTestSuite() {
		sdl_window_destroy();
		gui_term();
	}
};

TEST_F(OpenGLOITShaderTest, MainShader)
{
	for (int p = 0; p < 3; p++)
	{
		Pass pass = (Pass)p;
		for (int shadinst = 0; shadinst < 4; shadinst++)
			gl4GetProgram(true, true, true, true, false, shadinst, true,
					0, false, true, false, true, 0, false, Pass::Color, false);
		// fog
		gl4GetProgram(true, true, true, true, false, 0, true,
				1, false, true, false, true, 0, false, pass, false);
		gl4GetProgram(true, true, true, true, false, 0, true,
				3, false, true, false, true, 0, false, pass, false);
		// flat shading
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, false, false, true, 0, false, pass, false);
		// bump map
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, true, true, true, 0, false, pass, false);
		// palette
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, true, false, true, 1, false, pass, false);
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, true, false, true, 2, false, pass, false);
		// naomi 2
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, true, false, true, 0, true, pass, false);
		// secAccum
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, true, false, true, 0, false, pass, true);
		// div pos z
		config::NativeDepthInterpolation = false;
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, true, false, true, 0, false, pass, false);
		config::NativeDepthInterpolation = true;
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, false, true, false, true, 0, false, pass, false);
		// 2 volumes
		gl4GetProgram(true, true, true, true, false, 0, true,
				0, true, true, false, true, 0, false, pass, false);
	}
}

TEST_F(OpenGLOITShaderTest, ModVolShader)
{
	config::NativeDepthInterpolation = false;
	gl4CreateModVolShader();

	glcache.DeleteProgram(gl4.modvol_shader.program);
	gl4.modvol_shader.program = 0;
	glcache.DeleteProgram(gl4.n2ModVolShader.program);
	gl4.n2ModVolShader.program = 0;

	config::NativeDepthInterpolation = true;
	gl4CreateModVolShader();

	glcache.DeleteProgram(gl4.modvol_shader.program);
	gl4.modvol_shader.program = 0;
	glcache.DeleteProgram(gl4.n2ModVolShader.program);
	gl4.n2ModVolShader.program = 0;
}

