#include "gtest/gtest.h"
#include "types.h"
#include "rend/vulkan/compiler.h"
#include "rend/vulkan/oit/oit_shaders.h"
#include "log/LogManager.h"

class VulkanOITShaderTest : public ::testing::Test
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

	OITShaderManager mgr;
};

TEST_F(VulkanOITShaderTest, VertexShader)
{
	OITShaderManager::VertexShaderParams params {};
	mgr.GetVertexShader(params);

	params.scalePos = true;
	mgr.GetVertexShader(params);

	params.gouraud = true;
	mgr.GetVertexShader(params);

	params.scalePos = false;
	mgr.GetVertexShader(params);

	params.naomi2 = true;
	mgr.GetVertexShader(params);
	params.texture = true;
	mgr.GetVertexShader(params);
	params.twoVolume = true;
	mgr.GetVertexShader(params);
}

TEST_F(VulkanOITShaderTest, FragmentShader)
{
	for (int pass = 0; pass < 3; pass++)
	{
		OITShaderManager::FragmentShaderParams params {};
		params.pass = (Pass)pass;
		params.texture = true;
		params.alphaTest = true;
		params.useAlpha = true;
		params.offset = true;
		params.clamping = true;
		params.gouraud = true;
		params.insideClipTest = true;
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

		params.twoVolume = true;
		mgr.GetFragmentShader(params);

		params.twoVolume = false;
		params.bumpmap = true;
		mgr.GetFragmentShader(params);

		params.useBDA = true;
		mgr.GetFragmentShader(params);

		params.bumpmap = false;
		for (params.shaderInstr = 1; params.shaderInstr < 4; params.shaderInstr++)
			mgr.GetFragmentShader(params);
	}
}

TEST_F(VulkanOITShaderTest, ModVolVertexShader)
{
	OITShaderManager::ModVolShaderParams params{};
	mgr.GetModVolVertexShader(params);

	params.scalePos = true;
	mgr.GetModVolVertexShader(params);

	params.scalePos = false;
	params.naomi2 = true;
	mgr.GetModVolVertexShader(params);
}

TEST_F(VulkanOITShaderTest, ModVolFragmentShader)
{
	mgr.GetModVolShader(false);
	mgr.GetModVolShader(true);
}

TEST_F(VulkanOITShaderTest, TrModVolFragmentShader)
{
	OITShaderManager::TrModVolShaderParams params{};
	mgr.GetTrModVolShader(params);
	params.useBDA = true;
	mgr.GetTrModVolShader(params);
	params.mode = ModVolMode::Or;
	mgr.GetTrModVolShader(params);
	params.scalePos = true;
	mgr.GetTrModVolShader(params);
	params.mode = ModVolMode::Inclusion;
	mgr.GetTrModVolShader(params);
	params.mode = ModVolMode::Exclusion;
	mgr.GetTrModVolShader(params);
	params.mode = ModVolMode::Final;
	mgr.GetTrModVolShader(params);
}

TEST_F(VulkanOITShaderTest, ClearFinalShader)
{
	mgr.GetClearShader();
	mgr.GetFinalVertexShader();

	OITShaderManager::FinalShaderParams params{};
	params.dithering = true;
	mgr.GetFinalShader(params);
	params.useBDA = true;
	mgr.GetFinalShader(params);
}

TEST_F(VulkanOITShaderTest, FastDepth)
{
	mgr.setFastDepth(true);
	mgr.GetVertexShader({});
	for (Pass pass : { Pass::Depth, Pass::Color, Pass::OIT })
	{
		OITShaderManager::FragmentShaderParams params{};
		params.pass = pass;
		params.texture = true;
		params.alphaTest = true;
		mgr.GetFragmentShader(params);
	}
	mgr.GetModVolVertexShader({});
	mgr.GetModVolShader(false);
	OITShaderManager::TrModVolShaderParams volume{};
	volume.mode = ModVolMode::Or;
	mgr.GetTrModVolShader(volume);
}
