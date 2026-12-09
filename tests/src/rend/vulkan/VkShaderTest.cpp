#include "gtest/gtest.h"
#include "types.h"
#include "rend/vulkan/compiler.h"
#include "rend/vulkan/shaders.h"
#include "log/LogManager.h"

class VulkanShaderTest : public ::testing::Test
{
protected:
	static void SetUpTestSuite() {
		LogManager::Init();
		ShaderCompiler::Init();
	}
	static void TearDownTestSuite() {
		ShaderCompiler::Term();
	}

	void TearDown() override {
		mgr.term();
	}

	ShaderManager mgr;
};

TEST_F(VulkanShaderTest, VertexShader)
{
	VertexShaderParams params {};
	mgr.GetVertexShader(params);

	params.scalePos = true;
	mgr.GetVertexShader(params);

	params.gouraud = true;
	mgr.GetVertexShader(params);

	params.scalePos = false;
	mgr.GetVertexShader(params);

	params.naomi2 = true;
	mgr.GetVertexShader(params);
}

TEST_F(VulkanShaderTest, FragmentShader)
{
	FragmentShaderParams params {};
	params.texture = true;
	params.alphaTest = true;
	params.useAlpha = true;
	params.offset = true;
	params.clamping = true;
	params.gouraud = true;
	params.insideClipTest = true;
	params.dithering = true;
	mgr.GetFragmentShader(params);

	params.scalePos = true;
	mgr.GetFragmentShader(params);

	params.fog = 1;
	mgr.GetFragmentShader(params);
	params.fog = 3;
	mgr.GetFragmentShader(params);

	params.palette = 1;
	mgr.GetFragmentShader(params);
	params.palette = 2;
	mgr.GetFragmentShader(params);

	params.secAccum = true;
	mgr.GetFragmentShader(params);

	params.secAccum = false;
	params.bumpmap = true;
	mgr.GetFragmentShader(params);

	params.bumpmap = false;
	for (params.shaderInstr = 1; params.shaderInstr < 4; params.shaderInstr++)
		mgr.GetFragmentShader(params);
}

TEST_F(VulkanShaderTest, ModVolVertexShader)
{
	ModVolShaderParams params{};
	mgr.GetModVolVertexShader(params);

	params.scalePos = true;
	mgr.GetModVolVertexShader(params);

	params.scalePos = false;
	params.naomi2 = true;
	mgr.GetModVolVertexShader(params);
}

TEST_F(VulkanShaderTest, ModVolFragmentShader)
{
	mgr.GetModVolShader(false);
	mgr.GetModVolShader(true);
}

TEST_F(VulkanShaderTest, QuadVertexShader)
{
	mgr.GetQuadVertexShader(false);
	mgr.GetQuadVertexShader(true);
}

TEST_F(VulkanShaderTest, QuadFragmentShader)
{
	mgr.GetQuadFragmentShader(false);
	mgr.GetQuadFragmentShader(true);
}
