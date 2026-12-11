/*
	Copyright 2025 flyinghead

	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
*/

#pragma once
#include "metal_apple.h"

#include "types.h"

#include "types.h"
#include <glm/glm.hpp>
#include <map>

struct MetalVertexShaderParams
{
	bool gouraud;
	bool naomi2;
	bool scalePos;
	/// When true, vertex shader emits flat vtx_index for OIT collect (polyNumber + vertex_id).
	bool oitCollect = false;
	/// Two-volume polys: read the second parameter set (col1/spc1/uv1). The drawer
	/// issues such a poly twice, once per set, gated by the modifier-volume stencil.
	bool area1 = false;

	u32 hash() { return (u32)gouraud | ((u32)naomi2 << 1) | ((u32)scalePos << 2) | ((u32)oitCollect << 3) | ((u32)area1 << 4); }
};

struct MetalFragmentShaderParams
{
	bool alphaTest;
	bool insideClipTest;
	bool useAlpha;
	bool texture;
	bool ignoreTexAlpha;
	int shaderInstr;
	bool offset;
	int fog;
	bool gouraud;
	bool bumpmap;
	bool clamping;
	bool trilinear;
	int palette;
	bool scalePos;
	bool dithering;
	// When true, fs_main is specialised for the OIT collect pass (linked-list append).
	bool oitMode = false;
	// OIT drawers on Apple GPUs keep the opaque depth in tile memory (colour
	// attachment 1): OP/PT variants write it, collect variants read it with
	// framebuffer fetch instead of sampling a depth copy at texture 4.
	bool oitTileDepth = false;
	// Collect only: use the [[early_fragment_tests]] entry point (fs_main_early)
	// so the stencil test rejects fragments before the a-buffer append.
	bool earlyFragmentTests = false;

	u32 hash()
	{
		return ((u32)alphaTest) | ((u32)insideClipTest << 1) | ((u32)useAlpha << 2)
			| ((u32)texture << 3) | ((u32)ignoreTexAlpha << 4) | (shaderInstr << 5)
			| ((u32)offset << 7) | ((u32)fog << 8) | ((u32)gouraud << 10)
			| ((u32)bumpmap << 11) | ((u32)clamping << 12) | ((u32)trilinear << 13)
			| ((u32)palette << 14) | ((u32)scalePos << 16) | ((u32)dithering << 17)
			| ((u32)oitMode << 18) | ((u32)oitTileDepth << 19) | ((u32)earlyFragmentTests << 20);
	}
};

struct MetalModVolShaderParams
{
	bool naomi2;
	bool scalePos;

	u32 hash() { return (u32)naomi2 | ((u32)scalePos << 1); }
};

// std140 alignment required
struct MetalVertexShaderUniforms
{
	glm::mat4 ndcMat;
};

// std140 alignment required
struct alignas(16) MetalFragmentShaderUniforms
{
	float colorClampMin[4];
	float colorClampMax[4];
	float sp_FOG_COL_RAM[4];	// Only using 3 elements but easier for std140
	float sp_FOG_COL_VERT[4];	// same comment
	float ditherDivisor[4];
	float cp_AlphaTestValue;
	float sp_FOG_DENSITY;
};
// MSL float4 members give this block 16-byte alignment, including tail padding.
// The final packed block must cover the shader's full argument size.
static_assert(sizeof(MetalFragmentShaderUniforms) == 96);

// std140 alignment required
struct MetalN2VertexShaderUniforms
{
	glm::mat4 mvMat;
	glm::mat4 normalMat;
	glm::mat4 projMat;
	int envMapping[2];
	int bumpMapping;
	int polyNumber;

	float glossCoef[2];
	int constantColor[2];
};

class MetalShaders
{
public:
	MetalShaders();

	id<MTLFunction> GetBlitVertexShader() { return blitVertexShader; }
	id<MTLFunction> GetBlitFragmentShader() { return blitFragmentShader; }

	id<MTLFunction> GetModVolVertexShader(const MetalModVolShaderParams& params) { return getShader(modVolVertexShaders, params); }
	id<MTLFunction> GetModVolFragmentShader(bool scalePos) {
		auto modVolFragmentShader = modVolFragmentShaders.find(scalePos);
		if (modVolFragmentShader != modVolFragmentShaders.end())
			return modVolFragmentShader->second;

		modVolFragmentShaders[scalePos] = compileShader(scalePos);
		return modVolFragmentShaders[scalePos];
	}

	id<MTLFunction> GetQuadVertexShader(bool rotate) {
		if (rotate)
		{
			if (quadRotateVertexShader == nil)
				quadRotateVertexShader = compileQuadVertexShader(true);
			return quadRotateVertexShader;
		}
		else
		{
			if (quadVertexShader == nil)
				quadVertexShader = compileQuadVertexShader(false);
			return quadVertexShader;
		}
	}

	id<MTLFunction> GetQuadFragmentShader(bool ignoreTexAlpha) {
		if (ignoreTexAlpha)
		{
			if (quadNoAlphaFragmentShader == nil)
				quadNoAlphaFragmentShader = compileQuadFragmentShader(true);
			return quadNoAlphaFragmentShader;
		}
		else
		{
			if (quadFragmentShader == nil)
				quadFragmentShader = compileQuadFragmentShader(false);
			return quadFragmentShader;
		}
	}

	id<MTLFunction> GetVertexShader(const MetalVertexShaderParams& params) { return getShader(vertexShaders, params); }
	id<MTLFunction> GetFragmentShader(const MetalFragmentShaderParams& params) { return getShader(fragmentShaders, params); }

	void term()
	{
		vertexShaders.clear();
		fragmentShaders.clear();
	}

private:
	id<MTLLibrary> blitShaderLibrary;
	id<MTLLibrary> modVolShaderLibrary;
	id<MTLLibrary> n2ModVolVertexShaderLibrary;
	id<MTLLibrary> vertexShaderLibrary;
	id<MTLLibrary> n2VertexShaderLibrary;
	id<MTLLibrary> fragmentShaderLibrary;
	id<MTLLibrary> quadShaderLibrary;
	MTLFunctionConstantValues* vertexShaderConstants;
	MTLFunctionConstantValues* fragmentShaderConstants;
	MTLFunctionConstantValues* modVolShaderConstants;
	MTLFunctionConstantValues* quadShaderConstants;

	template<typename T>
	id<MTLFunction> getShader(std::map<u32, id<MTLFunction>> &map, T params)
	{
		u32 h = params.hash();
		auto it = map.find(h);
		if (it != map.end())
			return it->second;
		id<MTLFunction> fn = compileShader(params);
		if (fn != nil)
			map[h] = fn;
		return fn;
	}
	id<MTLFunction> compileShader(const MetalVertexShaderParams& params);
	id<MTLFunction> compileShader(const MetalFragmentShaderParams& params);
	id<MTLFunction> compileShader(const MetalModVolShaderParams& params);
	id<MTLFunction> compileShader(bool scalePos);
	id<MTLFunction> compileQuadVertexShader(bool rotate);
	id<MTLFunction> compileQuadFragmentShader(bool ignoreTexAlpha);

	id<MTLFunction> blitVertexShader;
	id<MTLFunction> blitFragmentShader;

	std::map<u32, id<MTLFunction>> modVolVertexShaders;
	std::map<bool, id<MTLFunction>> modVolFragmentShaders;

	std::map<u32, id<MTLFunction>> vertexShaders;
	std::map<u32, id<MTLFunction>> fragmentShaders;

	id<MTLFunction> quadVertexShader;
	id<MTLFunction> quadRotateVertexShader;
	id<MTLFunction> quadFragmentShader;
	id<MTLFunction> quadNoAlphaFragmentShader;
};
