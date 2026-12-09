#include "gtest/gtest.h"
#include "types.h"
#include "rend/gles/gles.h"
#include "rend/gles/quad.h"
#include "sdl/sdl.h"
#include "ui/gui.h"
#include "log/LogManager.h"

class OpenGLShaderTest : public ::testing::Test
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

TEST_F(OpenGLShaderTest, MainShader)
{
	for (int shadinst = 0; shadinst < 4; shadinst++)
		GetProgram(true, true, true, true, false, shadinst, true,
				0, true, false, true, false, 0, false, true, false);
	// fog
	GetProgram(true, true, true, true, false, 0, true,
			1, true, false, true, false, 0, false, true, false);
	GetProgram(true, true, true, true, false, 0, true,
			3, true, false, true, false, 0, false, true, false);
	// flat shading
	GetProgram(true, true, true, true, false, 0, true,
			0, false, false, true, false, 0, false, true, false);
	// bump map
	GetProgram(true, true, true, true, false, 0, true,
			0, true, true, true, false, 0, false, true, false);
	// trilinear
	GetProgram(true, true, true, true, false, 0, true,
			0, true, false, true, true, 0, false, true, false);
	// palette
	GetProgram(true, true, true, true, false, 0, true,
			0, true, false, true, false, 1, false, true, false);
	GetProgram(true, true, true, true, false, 0, true,
			0, true, false, true, false, 2, false, true, false);
	// naomi 2
	GetProgram(true, true, true, true, false, 0, true,
			0, true, false, true, false, 0, true, true, false);
	// secAccum
	GetProgram(true, true, true, true, false, 0, true,
			0, true, false, true, false, 0, false, true, true);
	// div pos z
	config::NativeDepthInterpolation = false;
	GetProgram(true, true, true, true, false, 0, true,
			0, true, false, true, false, 0, false, true, false);
	config::NativeDepthInterpolation = true;
	GetProgram(true, true, true, true, false, 0, true,
			0, true, false, true, false, 0, false, true, false);
}

TEST_F(OpenGLShaderTest, ModVolShader)
{
	config::NativeDepthInterpolation = false;
	glCreateModVolShaders();

	glcache.DeleteProgram(gl.modvol_shader.program);
	gl.modvol_shader.program = 0;
	glcache.DeleteProgram(gl.n2ModVolShader.program);
	gl.n2ModVolShader.program = 0;

	config::NativeDepthInterpolation = true;
	glCreateModVolShaders();

	glcache.DeleteProgram(gl.modvol_shader.program);
	gl.modvol_shader.program = 0;
	glcache.DeleteProgram(gl.n2ModVolShader.program);
	gl.n2ModVolShader.program = 0;
}

TEST_F(OpenGLShaderTest, QuadShader)
{
	GlQuadDrawer quad;
}
