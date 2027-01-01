// OpenGL backend.
//
// This is the only file in EterBase that issues OpenGL calls.
// The code below is the renderer with the D3D9 façade removed: state
// application, vertex-array setup and draw order match the D3D9 path so Linux
// output stays unchanged.

#if defined(OPENMT2_RENDERER_GL)

#include "GLRenderBackend.h"

#include <Neoeter/Platform/DirectXMathCompat.h>
#include <Neoeter/Platform/GLCompat.h>
#include <Neoeter/Platform/Base/ShaderSource.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef GL_COMPRESSED_RGB_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGB_S3TC_DXT1_EXT 0x83F0
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER 0x812D
#endif
#ifndef GL_TEXTURE_BORDER_COLOR
#define GL_TEXTURE_BORDER_COLOR 0x1004
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_CONSTANT
#define GL_CONSTANT 0x8576
#endif
#ifndef GL_PRIMARY_COLOR
#define GL_PRIMARY_COLOR 0x8577
#endif
#ifndef GL_PREVIOUS
#define GL_PREVIOUS 0x8578
#endif
#ifndef GL_COMBINE
#define GL_COMBINE 0x8570
#define GL_COMBINE_RGB 0x8571
#define GL_COMBINE_ALPHA 0x8572
#define GL_SRC0_RGB 0x8580
#define GL_SRC1_RGB 0x8581
#define GL_SRC2_RGB 0x8582
#define GL_SRC0_ALPHA 0x8588
#define GL_SRC1_ALPHA 0x8589
#define GL_SRC2_ALPHA 0x858A
#define GL_OPERAND0_RGB 0x8590
#define GL_OPERAND1_RGB 0x8591
#define GL_OPERAND2_RGB 0x8592
#define GL_OPERAND0_ALPHA 0x8598
#define GL_OPERAND1_ALPHA 0x8599
#define GL_OPERAND2_ALPHA 0x859A
#define GL_RGB_SCALE 0x8573
#define GL_ALPHA_SCALE 0x0D1C
#define GL_ADD_SIGNED 0x8574
#define GL_INTERPOLATE 0x8575
#define GL_SUBTRACT 0x84E7
#endif
#ifndef GL_NORMAL_MAP
#define GL_NORMAL_MAP 0x8511
#endif
#ifndef GL_REFLECTION_MAP
#define GL_REFLECTION_MAP 0x8512
#endif
#ifndef GL_SPHERE_MAP
#define GL_SPHERE_MAP 0x2402
#endif

namespace eterbase
{
	namespace gl
	{
		namespace
		{

			// Number of stages the GL fixed-function emulation applies. Stages 2-7 are
			// carried in the snapshot for a future program-synthesising backend.
			constexpr uint32_t kAppliedStages = 2;

			// D3DTOP operations expressible exactly by one GL_COMBINE stage
			// operation. Everything else uses the fragment-shader combine path
			// below (exact D3D formula table; GL fixed-function remains the
			// reference for the shared ops and for the alpha table).
			bool IsFixedColorOpExact(DWORD op)
			{
				switch (op)
				{
					case D3DTOP_DISABLE:
					case D3DTOP_SELECTARG1:
					case D3DTOP_SELECTARG2:
					case D3DTOP_MODULATE:
					case D3DTOP_MODULATE2X:
					case D3DTOP_MODULATE4X:
					case D3DTOP_ADD:
					case D3DTOP_ADDSIGNED:
					case D3DTOP_ADDSIGNED2X:
					case D3DTOP_SUBTRACT:
					case D3DTOP_BLENDDIFFUSEALPHA:
					case D3DTOP_BLENDTEXTUREALPHA:
					case D3DTOP_BLENDFACTORALPHA:
					case D3DTOP_BLENDCURRENTALPHA:
						return true;
					default:
						return false;
				}
			}

			// GLSL 1.20 fragment combiner for the D3DTOP table GL_COMBINE cannot
			// express in one unit (ADDSMOOTH, BLENDTEXTUREALPHAPM, MODULATE* alpha/
			// colour variants, MULTIPLYADD, LERP and unknown ops). The two stages
			// go through it together whenever any active stage needs it, so the
			// table also covers the ops GL_COMBINE could express: it mirrors
			// ArgSource/ColorOperand/SetStageColorCombine and SetStageAlphaCombine
			// for those. Projective texture coordinates are divided by Q
			// (texture2DProj, like GL's own s/q) and fog is evaluated here because
			// the fixed-function fog stage is bypassed while a fragment shader is
			// active; the fog uniforms carry the state ApplyState applied to
			// GL_FOG. MODULATEALPHA_ADDCOLOR/MODULATECOLOR_ADDALPHA and friends
			// follow the D3D9 formula table shared with the D3D reference
			// (documented approximation where D3D9 differs in operand order).
			inline GLenum ToGLBlend(DWORD d3dBlend)
			{
				switch (d3dBlend)
				{
					case D3DBLEND_ZERO:
						return GL_ZERO;
					case D3DBLEND_ONE:
						return GL_ONE;
					case D3DBLEND_SRCCOLOR:
						return GL_SRC_COLOR;
					case D3DBLEND_INVSRCCOLOR:
						return GL_ONE_MINUS_SRC_COLOR;
					case D3DBLEND_SRCALPHA:
						return GL_SRC_ALPHA;
					case D3DBLEND_INVSRCALPHA:
						return GL_ONE_MINUS_SRC_ALPHA;
					case D3DBLEND_DESTALPHA:
						return GL_DST_ALPHA;
					case D3DBLEND_INVDESTALPHA:
						return GL_ONE_MINUS_DST_ALPHA;
					case D3DBLEND_DESTCOLOR:
						return GL_DST_COLOR;
					case D3DBLEND_INVDESTCOLOR:
						return GL_ONE_MINUS_DST_COLOR;
					default:
						return GL_ONE;
				}
			}

			inline GLenum ToGLCmpFunc(DWORD d3dCmp)
			{
				switch (d3dCmp)
				{
					case D3DCMP_NEVER:
						return GL_NEVER;
					case D3DCMP_LESS:
						return GL_LESS;
					case D3DCMP_EQUAL:
						return GL_EQUAL;
					case D3DCMP_LESSEQUAL:
						return GL_LEQUAL;
					case D3DCMP_GREATER:
						return GL_GREATER;
					case D3DCMP_NOTEQUAL:
						return GL_NOTEQUAL;
					case D3DCMP_GREATEREQUAL:
						return GL_GEQUAL;
					case D3DCMP_ALWAYS:
						return GL_ALWAYS;
					default:
						return GL_LEQUAL;
				}
			}

			inline GLenum ToGLPrimitive(D3DPRIMITIVETYPE pt)
			{
				switch (pt)
				{
					case D3DPT_POINTLIST:
						return GL_POINTS;
					case D3DPT_LINELIST:
						return GL_LINES;
					case D3DPT_LINESTRIP:
						return GL_LINE_STRIP;
					case D3DPT_TRIANGLELIST:
						return GL_TRIANGLES;
					case D3DPT_TRIANGLESTRIP:
						return GL_TRIANGLE_STRIP;
					case D3DPT_TRIANGLEFAN:
						return GL_TRIANGLE_FAN;
					default:
						return GL_TRIANGLES;
				}
			}

			inline GLenum ToGLStageSource(DWORD arg)
			{
				switch (arg & D3DTA_SELECTMASK)
				{
					case D3DTA_TEXTURE:
						return GL_TEXTURE;
					case D3DTA_DIFFUSE:
						return GL_PRIMARY_COLOR;
					case D3DTA_CURRENT:
						return GL_PREVIOUS;
					case D3DTA_TFACTOR:
						return GL_CONSTANT;
					case D3DTA_SPECULAR:
						// Documented alias: the client never selects
						// D3DTA_SPECULAR in a texture stage; pinned by the
						// fvf_specular CTest scene.
						return GL_PRIMARY_COLOR;
					case D3DTA_TEMP:
						return GL_PREVIOUS;
					case D3DTA_CONSTANT:
						return GL_CONSTANT;
					default:
						return GL_TEXTURE;
				}
			}

			inline GLenum ToGLColorOperand(DWORD arg)
			{
				if (arg & D3DTA_ALPHAREPLICATE) return GL_SRC_ALPHA;
				if (arg & D3DTA_COMPLEMENT) return GL_ONE_MINUS_SRC_COLOR;
				return GL_SRC_COLOR;
			}

			inline GLenum ToGLAlphaOperand(DWORD arg)
			{
				if (arg & D3DTA_COMPLEMENT) return GL_ONE_MINUS_SRC_ALPHA;
				return GL_SRC_ALPHA;
			}

			GLfloat ClampColor(float value)
			{
				// NaN must never reach glLightfv/glMaterialfv: a NaN component
				// in a light colour poisons the fixed-function vertex colour
				// (0 * NaN) and the G channel of the 3C actor saturated.
				if (!(value > 0.0f)) return 0.0f;
				if (value > 1.0f) return 1.0f;
				return value;
			}

			void ApplyRenderLight(uint32_t index, const RenderLight& light)
			{
				const GLenum id = GL_LIGHT0 + index;
				if (!light.enabled || light.type == 0)
				{
					glDisable(id);
					return;
				}

				glEnable(id);

				const GLfloat ambient[4] = {ClampColor(light.ambient[0]), ClampColor(light.ambient[1]),
											ClampColor(light.ambient[2]), ClampColor(light.ambient[3])};
				const GLfloat diffuse[4] = {ClampColor(light.diffuse[0]), ClampColor(light.diffuse[1]),
											ClampColor(light.diffuse[2]), ClampColor(light.diffuse[3])};
				const GLfloat specular[4] = {ClampColor(light.specular[0]), ClampColor(light.specular[1]),
											 ClampColor(light.specular[2]), ClampColor(light.specular[3])};
				glLightfv(id, GL_AMBIENT, ambient);
				glLightfv(id, GL_DIFFUSE, diffuse);
				glLightfv(id, GL_SPECULAR, specular);

				if (light.type == D3DLIGHT_DIRECTIONAL)
				{
					const GLfloat position[4] = {-light.direction[0], -light.direction[1], -light.direction[2], 0.0f};
					glLightfv(id, GL_POSITION, position);
					glLightf(id, GL_SPOT_CUTOFF, 180.0f);
					glLightf(id, GL_SPOT_EXPONENT, 0.0f);
					glLightf(id, GL_CONSTANT_ATTENUATION, 1.0f);
					glLightf(id, GL_LINEAR_ATTENUATION, 0.0f);
					glLightf(id, GL_QUADRATIC_ATTENUATION, 0.0f);
					return;
				}

				GLfloat constantAttenuation = light.attenuation[0];
				GLfloat linearAttenuation = light.attenuation[1];
				const GLfloat quadraticAttenuation = light.attenuation[2];
				if (constantAttenuation == 0.0f && linearAttenuation == 0.0f && quadraticAttenuation == 0.0f)
					constantAttenuation = 1.0f;

				const GLfloat position[4] = {light.position[0], light.position[1], light.position[2], 1.0f};
				glLightfv(id, GL_POSITION, position);
				glLightf(id, GL_CONSTANT_ATTENUATION, constantAttenuation);
				glLightf(id, GL_LINEAR_ATTENUATION, linearAttenuation);
				glLightf(id, GL_QUADRATIC_ATTENUATION, quadraticAttenuation);

				if (light.type == D3DLIGHT_SPOT)
				{
					const GLfloat direction[3] = {light.direction[0], light.direction[1], light.direction[2]};
					GLfloat cutoff = light.phi * 57.2957795f * 0.5f;
					if (cutoff < 0.5f) cutoff = 0.5f;
					if (cutoff > 90.0f) cutoff = 90.0f;
					glLightfv(id, GL_SPOT_DIRECTION, direction);
					glLightf(id, GL_SPOT_EXPONENT, light.falloff);
					glLightf(id, GL_SPOT_CUTOFF, cutoff);
				}
				else
				{
					glLightf(id, GL_SPOT_CUTOFF, 180.0f);
					glLightf(id, GL_SPOT_EXPONENT, 0.0f);
				}
			}

			void ApplyRenderMaterial(const RenderState& state)
			{
				const RenderMaterial& material = state.material;
				const GLfloat ambient[4] = {ClampColor(material.ambient[0]), ClampColor(material.ambient[1]),
											ClampColor(material.ambient[2]), ClampColor(material.ambient[3])};
				const GLfloat diffuse[4] = {ClampColor(material.diffuse[0]), ClampColor(material.diffuse[1]),
											ClampColor(material.diffuse[2]), ClampColor(material.diffuse[3])};
				const GLfloat emissive[4] = {ClampColor(material.emissive[0]), ClampColor(material.emissive[1]),
											 ClampColor(material.emissive[2]), ClampColor(material.emissive[3])};

				GLfloat specular[4] = {0.0f, 0.0f, 0.0f, 0.0f};
				if (state.specularEnable)
				{
					specular[0] = ClampColor(material.specular[0]);
					specular[1] = ClampColor(material.specular[1]);
					specular[2] = ClampColor(material.specular[2]);
					specular[3] = ClampColor(material.specular[3]);
				}

				GLfloat shininess = material.power;
				if (shininess < 0.0f) shininess = 0.0f;
				if (shininess > 128.0f) shininess = 128.0f;

				glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ambient);
				glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, diffuse);
				glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, specular);
				glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, emissive);
				glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, shininess);
			}

			bool ShouldUseLighting(const RenderState& state)
			{
				return state.lighting &&
					   (state.fvf & D3DFVF_NORMAL) &&
					   !Platform_IsLightingDisabled();
			}

			struct TLightCache
			{
					bool valid;
					bool enabled;
					uint32_t ambient;
					bool specular;
					float view[16];
					RenderMaterial material;
					RenderLight lights[kRenderMaxLights];
			};

			TLightCache gs_lightCache = {};

			// Range fog: D3D9 RANGEFOGENABLE (vertex fog) uses the eye-space
			// radial distance as the fog coordinate, which GL's fixed-function
			// pipeline only gets through GL_FOG_COORD + a per-vertex fog array.
			std::vector<float> gs_fogCoords;

			bool RangeFogActive(const RenderState& state)
			{
				return state.fogEnable && state.rangeFogEnable &&
					   state.fogTableMode == D3DFOG_NONE &&
					   (state.fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW;
			}

			// Fills gs_fogCoords with length(view * world * position) for every
			// vertex the draw can reference and binds it as the fog coordinate
			// array. No-op when range fog is not active.
			void SetupRangeFogVertexArray(const DrawCall& call, const RenderState& state)
			{
				if (!RangeFogActive(state)) return;
				const uint8_t* vb = static_cast<const uint8_t*>(call.vertexData);
				if (!vb || !call.stride) return;
				size_t count = 0;
				if (call.indexData)
				{
					uint32_t maxIndex = 0;
					if (call.index32)
					{
						const uint32_t* indices = static_cast<const uint32_t*>(call.indexData);
						for (uint32_t i = 0; i < call.indexCount; ++i)
							maxIndex = std::max(maxIndex, indices[i]);
					}
					else
					{
						const uint16_t* indices = static_cast<const uint16_t*>(call.indexData);
						for (uint32_t i = 0; i < call.indexCount; ++i)
							maxIndex = std::max(maxIndex, (uint32_t)indices[i]);
					}
					count = (size_t)maxIndex + 1;
				}
				else
				{
					count = (size_t)call.startVertex + call.vertexCount;
				}
				if (count == 0) return;
				// Eye-space modelview = view * world (column-major, like GL).
				float mv[16];
				for (int c = 0; c < 4; ++c)
					for (int r = 0; r < 4; ++r)
					{
						float sum = 0.0f;
						for (int k = 0; k < 4; ++k)
							sum += state.view[k * 4 + r] * state.world[c * 4 + k];
						mv[c * 4 + r] = sum;
					}
				gs_fogCoords.resize(count);
				for (size_t i = 0; i < count; ++i)
				{
					const float* p = reinterpret_cast<const float*>(vb + i * call.stride);
					const float x = p[0], y = p[1], z = p[2];
					const float ex = mv[0] * x + mv[4] * y + mv[8] * z + mv[12];
					const float ey = mv[1] * x + mv[5] * y + mv[9] * z + mv[13];
					const float ez = mv[2] * x + mv[6] * y + mv[10] * z + mv[14];
					gs_fogCoords[i] = std::sqrt(ex * ex + ey * ey + ez * ez);
				}
				glEnableClientState(0x8457 /* GL_FOG_COORD_ARRAY */);
				glFogCoordPointer(GL_FLOAT, 0, gs_fogCoords.data());
			}

			bool IsCachedLightState(const RenderState& state)
			{
				return gs_lightCache.valid &&
					   gs_lightCache.ambient == state.ambient &&
					   gs_lightCache.specular == state.specularEnable &&
					   std::memcmp(gs_lightCache.view, state.view, sizeof(state.view)) == 0 &&
					   std::memcmp(&gs_lightCache.material, &state.material, sizeof(state.material)) == 0 &&
					   std::memcmp(gs_lightCache.lights, state.lights, sizeof(state.lights)) == 0;
			}

			void ApplyFixedFunctionLighting(const RenderState& state)
			{
				if (!ShouldUseLighting(state))
				{
					if (gs_lightCache.enabled)
					{
						glDisable(GL_LIGHTING);
						gs_lightCache.enabled = false;
					}
					return;
				}

				glEnable(GL_LIGHTING);
				gs_lightCache.enabled = true;

				if (IsCachedLightState(state))
					return;

				glDisable(GL_COLOR_MATERIAL);
				glShadeModel(GL_SMOOTH);
				glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_FALSE);
				glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);

				const GLfloat globalAmbient[4] = {
					((state.ambient >> 16) & 0xFF) / 255.0f,
					((state.ambient >> 8) & 0xFF) / 255.0f,
					(state.ambient & 0xFF) / 255.0f,
					((state.ambient >> 24) & 0xFF) / 255.0f};
				glLightModelfv(GL_LIGHT_MODEL_AMBIENT, globalAmbient);

				for (uint32_t i = 0; i < kRenderMaxLights; ++i)
					ApplyRenderLight(i, state.lights[i]);

				ApplyRenderMaterial(state);

				gs_lightCache.valid = true;
				gs_lightCache.ambient = state.ambient;
				gs_lightCache.specular = state.specularEnable;
				std::memcpy(gs_lightCache.view, state.view, sizeof(state.view));
				gs_lightCache.material = state.material;
				std::memcpy(gs_lightCache.lights, state.lights, sizeof(state.lights));
			}

			void SetStageColorCombine(DWORD op, DWORD arg0, DWORD arg1, DWORD arg2)
			{
				(void)arg0; // only the shader-path ops (MULTIPLYADD/LERP) read COLORARG0
				const GLenum s0 = ToGLStageSource(arg1);
				const GLenum s1 = ToGLStageSource(arg2);

				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, ToGLColorOperand(arg1));
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, ToGLColorOperand(arg2));
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_ALPHA);
				glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, 1);
				switch (op)
				{
					case D3DTOP_DISABLE:
						// Color passes through from the previous stage.
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_PREVIOUS);
						break;
					case D3DTOP_SELECTARG1:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						break;
					case D3DTOP_SELECTARG2:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s1);
						break;
					case D3DTOP_ADD:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						break;
					case D3DTOP_ADDSIGNED:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD_SIGNED);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						break;
					case D3DTOP_ADDSIGNED2X:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD_SIGNED);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, 2);
						break;
					case D3DTOP_SUBTRACT:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_SUBTRACT);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						break;
					case D3DTOP_MODULATE2X:
					case D3DTOP_MODULATE4X:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, (op == D3DTOP_MODULATE2X) ? 2 : 4);
						break;
					case D3DTOP_BLENDDIFFUSEALPHA:
						// D3D: arg1 * diffuse.a + arg2 * (1 - diffuse.a);
						// PRIMARY_COLOR alpha is the diffuse (vertex/lit) alpha.
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_PRIMARY_COLOR);
						break;
					case D3DTOP_BLENDTEXTUREALPHA:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_TEXTURE);
						break;
					case D3DTOP_BLENDCURRENTALPHA:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_PREVIOUS);
						break;
					case D3DTOP_BLENDFACTORALPHA:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_CONSTANT);
						break;
					case D3DTOP_MODULATEALPHA_ADDCOLOR:
					case D3DTOP_MODULATECOLOR_ADDALPHA:
					case D3DTOP_MODULATEINVALPHA_ADDCOLOR:
					case D3DTOP_MODULATEINVCOLOR_ADDALPHA:
						// Approximation of the specular "add" stages: current + texture.
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_PREVIOUS);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						break;
					default:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, s1);
						break;
				}
			}

			void SetStageAlphaCombine(DWORD op, DWORD arg1, DWORD arg2)
			{
				const GLenum s0 = ToGLStageSource(arg1);
				const GLenum s1 = ToGLStageSource(arg2);

				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, ToGLAlphaOperand(arg1));
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_ALPHA, ToGLAlphaOperand(arg2));
				glTexEnvi(GL_TEXTURE_ENV, GL_ALPHA_SCALE, 1);

				switch (op)
				{
					case D3DTOP_DISABLE:
						// Alpha is passed through unchanged.
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, GL_PREVIOUS);
						break;
					case D3DTOP_SELECTARG1:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, s0);
						break;
					case D3DTOP_SELECTARG2:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, s1);
						break;
					case D3DTOP_ADD:
					case D3DTOP_ADDSIGNED:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_ADD);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_ALPHA, s1);
						break;
					case D3DTOP_SUBTRACT:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_SUBTRACT);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_ALPHA, s1);
						break;
					default:
						glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_MODULATE);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, s0);
						glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_ALPHA, s1);
						break;
				}
			}

			// Emulates D3DTSS_TCI_CAMERASPACEPOSITION with GL_EYE_LINEAR.
			// The D3D texture matrix is baked into the eye plane equations so that the
			// generated (s,t) coordinates are identical to the D3D ones, including the
			// eye-space Z and translation terms (which are essential for stable
			// world-space texture coordinates on the terrain).
			void ApplyCameraSpacePositionTexGen(const D3DXMATRIX* pTexMatrix, bool bProjected)
			{
				GLfloat s[4], t[4], r[4], q[4];
				if (pTexMatrix)
				{
					s[0] = pTexMatrix->_11;
					s[1] = pTexMatrix->_21;
					s[2] = pTexMatrix->_31;
					s[3] = pTexMatrix->_41;
					t[0] = pTexMatrix->_12;
					t[1] = pTexMatrix->_22;
					t[2] = pTexMatrix->_32;
					t[3] = pTexMatrix->_42;
					r[0] = pTexMatrix->_13;
					r[1] = pTexMatrix->_23;
					r[2] = pTexMatrix->_33;
					r[3] = pTexMatrix->_43;
					q[0] = pTexMatrix->_14;
					q[1] = pTexMatrix->_24;
					q[2] = pTexMatrix->_34;
					q[3] = pTexMatrix->_44;
				}
				else
				{
					s[0] = 1.0f;
					s[1] = 0.0f;
					s[2] = 0.0f;
					s[3] = 0.0f;
					t[0] = 0.0f;
					t[1] = 1.0f;
					t[2] = 0.0f;
					t[3] = 0.0f;
					r[0] = 0.0f;
					r[1] = 0.0f;
					r[2] = 1.0f;
					r[3] = 0.0f;
					q[0] = 0.0f;
					q[1] = 0.0f;
					q[2] = 0.0f;
					q[3] = 1.0f;
				}

				// GL transforms the supplied eye plane by the inverse of the modelview
				// matrix. Specify the planes with an identity modelview so they are stored
				// verbatim in eye space.
				glMatrixMode(GL_MODELVIEW);
				glPushMatrix();
				glLoadIdentity();

				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
				glTexGenfv(GL_S, GL_EYE_PLANE, s);
				glTexGenfv(GL_T, GL_EYE_PLANE, t);

				if (bProjected)
				{
					glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
					glTexGeni(GL_Q, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
					glTexGenfv(GL_R, GL_EYE_PLANE, r);
					glTexGenfv(GL_Q, GL_EYE_PLANE, q);
					glEnable(GL_TEXTURE_GEN_R);
					glEnable(GL_TEXTURE_GEN_Q);
				}
				else
				{
					glDisable(GL_TEXTURE_GEN_R);
					glDisable(GL_TEXTURE_GEN_Q);
				}

				glPopMatrix();

				glEnable(GL_TEXTURE_GEN_S);
				glEnable(GL_TEXTURE_GEN_T);
			}

			void SetupVertexArrays(const BYTE* vbData, UINT stride, DWORD fvf, const GLfloat* primaryColor)
			{
				DWORD posType = fvf & D3DFVF_POSITION_MASK;
				size_t offset = 0;

				glEnableClientState(GL_VERTEX_ARRAY);
				glVertexPointer(3, GL_FLOAT, stride, vbData + offset);
				if (posType == D3DFVF_XYZRHW)
				{
					offset += 16;
				}
				else
				{
					offset += 12;
				}

				if (fvf & D3DFVF_NORMAL)
				{
					glEnableClientState(GL_NORMAL_ARRAY);
					glNormalPointer(GL_FLOAT, stride, vbData + offset);
					offset += 12;
				}
				else
				{
					glDisableClientState(GL_NORMAL_ARRAY);
				}

				if (fvf & D3DFVF_PSIZE)
				{
					offset += 4;
				}

				if (fvf & D3DFVF_DIFFUSE)
				{
					glEnableClientState(GL_COLOR_ARRAY);
					glColorPointer(GL_BGRA, GL_UNSIGNED_BYTE, stride, vbData + offset);
					offset += 4;
				}
				else
				{
					glDisableClientState(GL_COLOR_ARRAY);
					glColor4fv(primaryColor);
				}

				if (fvf & D3DFVF_SPECULAR)
				{
					// Per-vertex specular channel is skipped in the layout:
					// the client never selects D3DTA_SPECULAR in a texture
					// stage (D3DTA_SPECULAR aliases the primary colour in all
					// backends; pinned by the fvf_specular CTest scene).
					offset += 4;
				}

				UINT numTex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
				if (numTex >= 1)
				{
					glClientActiveTexture(GL_TEXTURE0);
					glEnableClientState(GL_TEXTURE_COORD_ARRAY);
					glTexCoordPointer(2, GL_FLOAT, stride, vbData + offset);
					offset += 8;
				}
				else
				{
					glClientActiveTexture(GL_TEXTURE0);
					glDisableClientState(GL_TEXTURE_COORD_ARRAY);
				}

				if (numTex >= 2)
				{
					glClientActiveTexture(GL_TEXTURE1);
					glEnableClientState(GL_TEXTURE_COORD_ARRAY);
					glTexCoordPointer(2, GL_FLOAT, stride, vbData + offset);
					offset += 8;
				}
				else
				{
					glClientActiveTexture(GL_TEXTURE1);
					glDisableClientState(GL_TEXTURE_COORD_ARRAY);
				}
				glClientActiveTexture(GL_TEXTURE0);
			}

			void TeardownVertexArrays(DWORD fvf)
			{
				glDisableClientState(GL_VERTEX_ARRAY);
				if (fvf & D3DFVF_NORMAL) glDisableClientState(GL_NORMAL_ARRAY);
				if (fvf & D3DFVF_DIFFUSE) glDisableClientState(GL_COLOR_ARRAY);
				UINT numTex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
				if (numTex >= 1)
				{
					glClientActiveTexture(GL_TEXTURE0);
					glDisableClientState(GL_TEXTURE_COORD_ARRAY);
				}
				if (numTex >= 2)
				{
					glClientActiveTexture(GL_TEXTURE1);
					glDisableClientState(GL_TEXTURE_COORD_ARRAY);
				}
				glClientActiveTexture(GL_TEXTURE0);
				glDisable(GL_TEXTURE_GEN_S);
				glDisable(GL_TEXTURE_GEN_T);
			}

		} // namespace

		// GL error state is sticky: an error left by an earlier call must not
		// hide or fake the result of the operation being checked.
		// DrainGLErrors discards (and reports) pending errors before an
		// operation; CheckGLError reports what the operation itself raised.
		void DrainGLErrors(const char* where)
		{
			for (GLenum e = glGetError(); e != GL_NO_ERROR; e = glGetError())
				std::fprintf(stderr, "[gl] %s: discarded stale GL error 0x%04x\n", where, (unsigned)e);
		}

		bool CheckGLError(const char* where)
		{
			const GLenum err = glGetError();
			if (err == GL_NO_ERROR) return false;
			std::fprintf(stderr, "[gl] %s failed: GL error 0x%04x\n", where, (unsigned)err);
			while (glGetError() != GL_NO_ERROR) {}
			return true;
		}

		GLRenderBackend::~GLRenderBackend()
		{
			for (auto& slot : m_resources)
			{
				if (!slot.used || !slot.glName) continue;
				if (slot.kind == ResourceKind::Texture || slot.kind == ResourceKind::DepthTexture)
				{
					GLuint name = slot.glName;
					glDeleteTextures(1, &name);
				}
				else
				{
					GLuint name = slot.glName;
					glDeleteRenderbuffers(1, &name);
				}
			}
			if (m_dofProgram)
			{
				glDeleteProgram(m_dofProgram);
				m_dofProgram = 0;
			}
			if (m_combineProgram)
			{
				glDeleteProgram(m_combineProgram);
				m_combineProgram = 0;
			}
			if (m_framebuffer)
			{
				GLuint fbo = m_framebuffer;
				glDeleteFramebuffers(1, &fbo);
				m_framebuffer = 0;
			}
#if !defined(_WIN32)
			if (m_samplerObjects && (m_sampler[0] || m_sampler[1]))
				glDeleteSamplers(2, m_sampler);
#endif
		}

		void GLRenderBackend::EnsureSamplerObjects()
		{
			if (m_samplerInit) return;
			m_samplerInit = true;
#if !defined(_WIN32)
			const GLubyte* extensions = glGetString(GL_EXTENSIONS);
			const char* ext = extensions ? reinterpret_cast<const char*>(extensions) : "";
			if (std::strstr(ext, "GL_ARB_sampler_objects") || std::strstr(ext, "GL_VERSION_3_3"))
			{
				glGenSamplers(2, m_sampler);
				if (m_sampler[0] && m_sampler[1])
					m_samplerObjects = true;
			}
#endif
		}

		RenderCaps GLRenderBackend::Caps() const
		{
			EnsureCaps();
			return m_caps;
		}

		void GLRenderBackend::EnsureCaps() const
		{
			if (m_capsLoaded) return;
			m_capsLoaded = true;

			GLint maxTexture = 0;
			glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
			if (maxTexture < 0) maxTexture = 0;

			const GLubyte* extensions = glGetString(GL_EXTENSIONS);
			const char* ext = extensions ? reinterpret_cast<const char*>(extensions) : "";
			const bool s3tc = std::strstr(ext, "GL_EXT_texture_compression_s3tc") != nullptr;
			GLint majorVersion = 0, minorVersion = 0;
			glGetIntegerv(GL_MAJOR_VERSION, &majorVersion);
			glGetIntegerv(GL_MINOR_VERSION, &minorVersion);
			m_mirrorClampSupported =
				std::strstr(ext, "GL_ARB_texture_mirror_clamp_to_edge") != nullptr ||
				majorVersion > 4 || (majorVersion == 4 && minorVersion >= 4);

			m_caps.maxTextureSize = static_cast<uint32_t>(maxTexture);
			m_caps.dxt1 = s3tc;
			m_caps.dxt5 = s3tc;
			// Stencil and separate-alpha-blend state are not part of the seam,
			// and no backend allocates stencil storage (depth16 on GL/GLES,
			// D32_SFLOAT on Vulkan): the capability must be honest.
			m_caps.twoSidedStencil = false;
			m_caps.separateAlphaBlend = false;
			// The GL backend is the fixed-function reference implementation.
			m_caps.fixedFunction = true;
			// glPolygonMode(GL_LINE/GL_POINT) is available in desktop GL.
			m_caps.fillModeNonSolid = true;
		}

		GLRenderBackend::ResourceSlot* GLRenderBackend::Lookup(RenderHandle handle, ResourceKind kind)
		{
			if (!handle.IsValid() || handle.id > m_resources.size()) return nullptr;
			ResourceSlot& slot = m_resources[handle.id - 1];
			if (!slot.used || slot.kind != kind || slot.generation != handle.generation) return nullptr;
			return &slot;
		}

		RenderHandle GLRenderBackend::CreateTexture()
		{
			uint32_t index = 0;
			while (index < m_resources.size() && m_resources[index].used) ++index;
			if (index == m_resources.size()) m_resources.emplace_back();
			ResourceSlot& slot = m_resources[index];
			slot.used = true;
			slot.kind = ResourceKind::Texture;
			slot.glName = 0;
			slot.uploadFailed = false;
			slot.width = 0;
			slot.height = 0;
			++slot.generation;
			return RenderHandle{index + 1, slot.generation};
		}

		RenderHandle GLRenderBackend::CreateDepthStencil(uint32_t width, uint32_t height)
		{
			uint32_t index = 0;
			while (index < m_resources.size() && m_resources[index].used) ++index;
			if (index == m_resources.size()) m_resources.emplace_back();
			ResourceSlot& slot = m_resources[index];
			slot.used = true;
			slot.kind = ResourceKind::DepthStencil;
			slot.glName = 0;
			slot.width = width;
			slot.height = height;
			++slot.generation;

			GLuint name = 0;
			glGenRenderbuffers(1, &name);
			glBindRenderbuffer(GL_RENDERBUFFER, name);
			glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, width, height);
			glBindRenderbuffer(GL_RENDERBUFFER, 0);
			slot.glName = name;

			return RenderHandle{index + 1, slot.generation};
		}

		RenderHandle GLRenderBackend::CreateDepthTexture(uint32_t width, uint32_t height)
		{
			uint32_t index = 0;
			while (index < m_resources.size() && m_resources[index].used) ++index;
			if (index == m_resources.size()) m_resources.emplace_back();
			ResourceSlot& slot = m_resources[index];
			slot.used = true;
			slot.kind = ResourceKind::DepthTexture;
			slot.glName = 0;
			slot.width = width;
			slot.height = height;
			++slot.generation;

			GLuint name = 0;
			glGenTextures(1, &name);
			if (!name) return RenderHandle{0, 0};
			glBindTexture(GL_TEXTURE_2D, name);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, (GLsizei)width, (GLsizei)height, 0,
						 GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
			glBindTexture(GL_TEXTURE_2D, 0);
			slot.glName = name;

			return RenderHandle{index + 1, slot.generation};
		}

		void GLRenderBackend::Destroy(RenderHandle handle)
		{
			if (!handle.IsValid() || handle.id > m_resources.size()) return;
			ResourceSlot& slot = m_resources[handle.id - 1];
			if (!slot.used || slot.generation != handle.generation) return;

			if (slot.glName)
			{
				if (slot.kind == ResourceKind::Texture || slot.kind == ResourceKind::DepthTexture)
				{
					GLuint name = slot.glName;
					glDeleteTextures(1, &name);
				}
				else
				{
					GLuint name = slot.glName;
					glDeleteRenderbuffers(1, &name);
				}
			}
			slot.used = false;
			slot.glName = 0;
			slot.uploadFailed = false;
			slot.width = 0;
			slot.height = 0;
			++slot.generation;
		}

		bool GLRenderBackend::UploadTextureLevel(RenderHandle texture, uint32_t level, uint32_t format,
												 uint32_t width, uint32_t height, const void* data,
												 size_t dataSize)
		{
			ResourceSlot* slot = Lookup(texture, ResourceKind::Texture);
			if (!slot || !data || dataSize == 0) return false;
			DrainGLErrors("UploadTextureLevel");

			if (!slot->glName)
			{
				GLuint name = 0;
				glGenTextures(1, &name);
				if (!name)
				{
					NoteUploadResult(texture, *slot, false);
					return false;
				}
				slot->glName = name;
			}
			glBindTexture(GL_TEXTURE_2D, slot->glName);

			const GLsizei mipW = static_cast<GLsizei>(std::max(1u, width));
			const GLsizei mipH = static_cast<GLsizei>(std::max(1u, height));
			const D3DFORMAT fmt = static_cast<D3DFORMAT>(format);
			if (level == 0)
			{
				slot->width = width;
				slot->height = height;
			}

			if (fmt == D3DFMT_DXT1)
			{
				GLsizei size = (GLsizei)(std::max(1, (mipW + 3) / 4) * std::max(1, (mipH + 3) / 4) * 8);
				if ((size_t)size > dataSize) size = (GLsizei)dataSize;
				glCompressedTexImage2D(GL_TEXTURE_2D, level, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, mipW, mipH, 0, size, data);
			}
			else if (fmt == D3DFMT_DXT3)
			{
				GLsizei size = (GLsizei)(std::max(1, (mipW + 3) / 4) * std::max(1, (mipH + 3) / 4) * 16);
				if ((size_t)size > dataSize) size = (GLsizei)dataSize;
				glCompressedTexImage2D(GL_TEXTURE_2D, level, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, mipW, mipH, 0, size, data);
			}
			else if (fmt == D3DFMT_DXT5)
			{
				GLsizei size = (GLsizei)(std::max(1, (mipW + 3) / 4) * std::max(1, (mipH + 3) / 4) * 16);
				if ((size_t)size > dataSize) size = (GLsizei)dataSize;
				glCompressedTexImage2D(GL_TEXTURE_2D, level, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, mipW, mipH, 0, size, data);
			}
			else if (fmt == D3DFMT_A4R4G4B4)
			{
				std::vector<uint32_t> rgba((size_t)mipW * mipH);
				const uint16_t* src = (const uint16_t*)data;
				for (size_t i = 0; i < rgba.size(); ++i)
				{
					uint16_t val = src[i];
					uint8_t a = (val >> 12) & 0xF;
					a = (a << 4) | a;
					uint8_t r = (val >> 8) & 0xF;
					r = (r << 4) | r;
					uint8_t g = (val >> 4) & 0xF;
					g = (g << 4) | g;
					uint8_t b = val & 0xF;
					b = (b << 4) | b;
					rgba[i] = (a << 24) | (b << 16) | (g << 8) | r;
				}
				glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
			}
			else if (fmt == D3DFMT_R5G6B5)
			{
				// 16 bit 5-6-5: must be expanded explicitly. Passing the 2-byte source
				// to a GL_BGRA 32-bit upload reads out of bounds and produces garbage
				// (this is the character shadow map format).
				std::vector<uint32_t> rgba((size_t)mipW * mipH);
				const uint16_t* src = (const uint16_t*)data;
				for (size_t i = 0; i < rgba.size(); ++i)
				{
					uint16_t val = src[i];
					uint8_t r = (val >> 11) & 0x1F;
					r = (r << 3) | (r >> 2);
					uint8_t g = (val >> 5) & 0x3F;
					g = (g << 2) | (g >> 4);
					uint8_t b = val & 0x1F;
					b = (b << 3) | (b >> 2);
					rgba[i] = (0xFFu << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;
				}
				glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
			}
			else if (fmt == D3DFMT_A1R5G5B5)
			{
				std::vector<uint32_t> rgba((size_t)mipW * mipH);
				const uint16_t* src = (const uint16_t*)data;
				for (size_t i = 0; i < rgba.size(); ++i)
				{
					uint16_t val = src[i];
					uint8_t a = (val & 0x8000) ? 0xFF : 0x00;
					uint8_t r = (val >> 10) & 0x1F;
					r = (r << 3) | (r >> 2);
					uint8_t g = (val >> 5) & 0x1F;
					g = (g << 3) | (g >> 2);
					uint8_t b = val & 0x1F;
					b = (b << 3) | (b >> 2);
					rgba[i] = ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;
				}
				glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
			}
			else if (fmt == D3DFMT_X8R8G8B8)
			{
				// X8R8G8B8 has undefined alpha bits: D3D9 samples it as opaque.
				std::vector<uint8_t> rgba((size_t)mipW * mipH * 4, 255);
				const uint8_t* src = static_cast<const uint8_t*>(data);
				const size_t count = std::min((size_t)mipW * mipH, dataSize / 4);
				for (size_t i = 0; i < count; ++i)
				{
					rgba[i * 4 + 0] = src[i * 4 + 2];
					rgba[i * 4 + 1] = src[i * 4 + 1];
					rgba[i * 4 + 2] = src[i * 4 + 0];
					rgba[i * 4 + 3] = 255;
				}
				glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE,
							 rgba.data());
			}
			else
			{
				glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, mipW, mipH, 0, GL_BGRA, GL_UNSIGNED_BYTE, data);
			}
			// A rejected upload (size/format/out of memory) must not report
			// success: the facade keeps the texture dirty for a retry.
			const bool uploaded = !CheckGLError("UploadTextureLevel");
			NoteUploadResult(texture, *slot, uploaded);
			return uploaded;
		}

		bool GLRenderBackend::FinalizeTexture(RenderHandle texture, uint32_t maxLevel)
		{
			ResourceSlot* slot = Lookup(texture, ResourceKind::Texture);
			if (!slot || !slot->glName)
			{
				if (slot) NoteUploadResult(texture, *slot, false);
				return false;
			}
			DrainGLErrors("FinalizeTexture");

			glBindTexture(GL_TEXTURE_2D, slot->glName);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)maxLevel);
			if (maxLevel > 0)
			{
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
			}
			else
			{
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			}
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			const bool finalized = !CheckGLError("FinalizeTexture");
			NoteUploadResult(texture, *slot, finalized);
			return finalized;
		}

		void GLRenderBackend::EnsureFramebuffer()
		{
			if (!m_framebuffer)
				glGenFramebuffers(1, &m_framebuffer);
		}

		void GLRenderBackend::EnsureDefaultFramebuffer()
		{
			// The default render target is the framebuffer that was bound when the
			// backend first ran: 0 for a window context, the harness FBO for the
			// headless EGL surface. Capturing it keeps BindDefaultRenderTarget()
			// restoring the real default target in both environments.
			if (m_defaultCaptured) return;
			m_defaultCaptured = true;
			GLint binding = 0;
			glGetIntegerv(GL_FRAMEBUFFER_BINDING, &binding);
			m_defaultFramebuffer = binding > 0 ? (uint32_t)binding : 0;
		}

		uintptr_t GLRenderBackend::GetNativeTexture(RenderHandle texture)
		{
			ResourceSlot* slot = Lookup(texture, ResourceKind::Texture);
			return slot ? static_cast<uintptr_t>(slot->glName) : 0;
		}

		void GLRenderBackend::BindDefaultRenderTarget()
		{
			EnsureDefaultFramebuffer();
			m_targetNoop = false;
			m_targetFailed = false;
			m_colorTargetFailed = false;
			m_boundColor = RenderHandle{0, 0};
			m_boundColorWidth = m_boundColorHeight = 0;
			m_boundDepthWidth = m_boundDepthHeight = 0;
			glBindFramebuffer(GL_FRAMEBUFFER, m_defaultFramebuffer);
		}

		void GLRenderBackend::BindRenderTarget(RenderHandle colorTexture)
		{
			EnsureDefaultFramebuffer();
			ResourceSlot* slot = Lookup(colorTexture, ResourceKind::Texture);
			if (!slot)
			{
				BindDefaultRenderTarget();
				return;
			}

			m_boundColor = colorTexture;
			if (slot->uploadFailed)
			{
				// A recognised texture whose allocation/upload failed: the
				// target is invalid (not the intentional storage-less no-op
				// and not the default target). Clear/Draw return false and
				// leave every framebuffer untouched; the invalid colour state
				// persists across depth binds until a successful colour rebind
				m_targetFailed = false;
				m_colorTargetFailed = true;
				m_targetNoop = false;
				return;
			}

			EnsureFramebuffer();
			m_targetFailed = false;
			m_colorTargetFailed = false;
			m_targetNoop = slot->glName == 0; // no storage yet: documented no-op target
			m_boundColorWidth = slot->width;
			m_boundColorHeight = slot->height;
			m_boundDepthWidth = 0;
			m_boundDepthHeight = 0;
			glBindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
			glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, slot->glName, 0);
			RefreshTargetValidity();
		}

		// An attachment set that makes the FBO incomplete (e.g. colour/depth
		// size mismatch) is a real target setup failure: Clear/Draw
		// return false instead of dropping the operation.
		void GLRenderBackend::RefreshTargetValidity()
		{
			if (m_targetNoop)
			{
				m_targetFailed = false;
				return;
			}
			m_targetFailed = glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE;
			if (!m_targetFailed && m_boundColorWidth && m_boundDepthWidth &&
				(m_boundColorWidth != m_boundDepthWidth || m_boundColorHeight != m_boundDepthHeight))
				m_targetFailed = true;
		}

		// Colour-target invalidity is independent of attachment validity:
		// m_colorTargetFailed stays set through depth binds and FBO refreshes,
		// and a bound colour texture whose later upload was refused is invalid
		// even though its old image may still exist.
		bool GLRenderBackend::EffectiveTargetFailed()
		{
			if (m_colorTargetFailed || m_targetFailed) return true;
			const ResourceSlot* slot = Lookup(m_boundColor, ResourceKind::Texture);
			if (slot && slot->uploadFailed)
			{
				m_colorTargetFailed = true;
				return true;
			}
			return false;
		}

		void GLRenderBackend::NoteUploadResult(RenderHandle texture, ResourceSlot& slot, bool ok)
		{
			slot.uploadFailed = !ok;
			if (!ok && m_boundColor.id == texture.id && m_boundColor.generation == texture.generation)
				m_colorTargetFailed = true;
		}

		void GLRenderBackend::BindDepthStencil(RenderHandle depthStencil)
		{
			EnsureDefaultFramebuffer();
			ResourceSlot* slot = Lookup(depthStencil, ResourceKind::DepthStencil);
			if (!slot) return;

			EnsureFramebuffer();
			m_boundDepthWidth = slot->width;
			m_boundDepthHeight = slot->height;
			glBindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
			glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, slot->glName);
			RefreshTargetValidity();
		}

		void GLRenderBackend::BindDepthTexture(RenderHandle depthTexture)
		{
			EnsureDefaultFramebuffer();
			ResourceSlot* slot = Lookup(depthTexture, ResourceKind::DepthTexture);
			if (!slot) return;

			EnsureFramebuffer();
			m_boundDepthWidth = slot->width;
			m_boundDepthHeight = slot->height;
			glBindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, slot->glName, 0);
			RefreshTargetValidity();
		}

		bool GLRenderBackend::EnsureDepthOfFieldProgram()
		{
			if (m_dofProgram) return true;
			if (m_dofProgramTried) return false;
			m_dofProgramTried = true;

			// Shader sources live in backends/gl/shaders and are resolved by
			// Neoeter::LoadShaderSource (see docs/shaders.md).
			std::string vertexSource;
			std::string fragmentSource;
			std::string shaderError;
			if (!Neoeter::LoadShaderSource("gl/dof.vert", &vertexSource, &shaderError))
			{
				std::fprintf(stderr, "[GL] DOF vertex shader: %s\n", shaderError.c_str());
				return false;
			}
			if (!Neoeter::LoadShaderSource("gl/dof.frag", &fragmentSource, &shaderError))
			{
				std::fprintf(stderr, "[GL] DOF fragment shader: %s\n", shaderError.c_str());
				return false;
			}
			const char* vertexSourcePtr = vertexSource.c_str();
			const char* fragmentSourcePtr = fragmentSource.c_str();

			GLuint vertexShader = glCreateShader(GL_VERTEX_SHADER);
			glShaderSource(vertexShader, 1, &vertexSourcePtr, nullptr);
			glCompileShader(vertexShader);

			GLint compiled = 0;
			glGetShaderiv(vertexShader, GL_COMPILE_STATUS, &compiled);
			if (!compiled)
			{
				char log[1024] = {};
				glGetShaderInfoLog(vertexShader, (GLsizei)sizeof(log), nullptr, log);
				std::fprintf(stderr, "[GL] DOF vertex shader: %s\n", log);
				glDeleteShader(vertexShader);
				return false;
			}

			GLuint fragmentShader = glCreateShader(GL_FRAGMENT_SHADER);
			glShaderSource(fragmentShader, 1, &fragmentSourcePtr, nullptr);
			glCompileShader(fragmentShader);
			glGetShaderiv(fragmentShader, GL_COMPILE_STATUS, &compiled);
			if (!compiled)
			{
				char log[1024] = {};
				glGetShaderInfoLog(fragmentShader, (GLsizei)sizeof(log), nullptr, log);
				std::fprintf(stderr, "[GL] DOF fragment shader: %s\n", log);
				glDeleteShader(vertexShader);
				glDeleteShader(fragmentShader);
				return false;
			}

			GLuint program = glCreateProgram();
			glAttachShader(program, vertexShader);
			glAttachShader(program, fragmentShader);
			glLinkProgram(program);
			glDeleteShader(vertexShader);
			glDeleteShader(fragmentShader);

			GLint linked = 0;
			glGetProgramiv(program, GL_LINK_STATUS, &linked);
			if (!linked)
			{
				char log[1024] = {};
				glGetProgramInfoLog(program, (GLsizei)sizeof(log), nullptr, log);
				std::fprintf(stderr, "[GL] DOF program: %s\n", log);
				glDeleteProgram(program);
				return false;
			}

			m_dofProgram = program;
			m_dofSceneTexture = glGetUniformLocation(program, "uScene");
			m_dofDepthTexture = glGetUniformLocation(program, "uDepth");
			m_dofTexelSize = glGetUniformLocation(program, "uTexel");
			m_dofNearZ = glGetUniformLocation(program, "uNear");
			m_dofFarZ = glGetUniformLocation(program, "uFar");
			m_dofFocusDistance = glGetUniformLocation(program, "uFocus");
			m_dofFocusRange = glGetUniformLocation(program, "uRange");
			m_dofBlurRadius = glGetUniformLocation(program, "uBlur");
			return true;
		}

		bool GLRenderBackend::EnsureCombineProgram()
		{
			// Test hook: OPENMT2_GL_COMBINE_FAIL=1 makes the combiner program
			// unavailable so a CTest can prove the draw fails honestly instead
			// of silently skipping the D3DTOP combines.
			const char* forceFail = std::getenv("OPENMT2_GL_COMBINE_FAIL");
			if (forceFail && forceFail[0] == '1')
			{
				if (!m_combineFailureLogged)
				{
					m_combineFailureLogged = true;
					std::fprintf(stderr, "[gl] combine program unavailable (forced by OPENMT2_GL_COMBINE_FAIL)\n");
				}
				return false;
			}
			if (m_combineProgram) return true;
			if (m_combineProgramTried) return false;
			m_combineProgramTried = true;

			// Fragment source lives in backends/gl/shaders and is resolved by
			// Neoeter::LoadShaderSource (see docs/shaders.md).
			std::string fragmentSource;
			std::string shaderError;
			if (!Neoeter::LoadShaderSource("gl/combine.frag", &fragmentSource, &shaderError))
			{
				std::fprintf(stderr, "[gl] combine shader: %s\n", shaderError.c_str());
				return false;
			}
			const char* sourcePtr = fragmentSource.c_str();

			GLuint shader = glCreateShader(GL_FRAGMENT_SHADER);
			glShaderSource(shader, 1, &sourcePtr, nullptr);
			glCompileShader(shader);
			GLint compiled = 0;
			glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
			if (!compiled)
			{
				char log[1024] = {};
				glGetShaderInfoLog(shader, (GLsizei)sizeof(log), nullptr, log);
				std::fprintf(stderr, "[gl] combine shader: %s\n", log);
				glDeleteShader(shader);
				return false;
			}

			GLuint program = glCreateProgram();
			glAttachShader(program, shader);
			glLinkProgram(program);
			glDeleteShader(shader);
			GLint linked = 0;
			glGetProgramiv(program, GL_LINK_STATUS, &linked);
			if (!linked)
			{
				char log[1024] = {};
				glGetProgramInfoLog(program, (GLsizei)sizeof(log), nullptr, log);
				std::fprintf(stderr, "[gl] combine program: %s\n", log);
				glDeleteProgram(program);
				return false;
			}

			m_combineProgram = program;
			m_cStage0C = glGetUniformLocation(program, "uStage0C");
			m_cStage0A = glGetUniformLocation(program, "uStage0A");
			m_cStage1C = glGetUniformLocation(program, "uStage1C");
			m_cStage1A = glGetUniformLocation(program, "uStage1A");
			m_cTexFactor = glGetUniformLocation(program, "uTexFactor");
			m_cTex0 = glGetUniformLocation(program, "uTex0");
			m_cTex1 = glGetUniformLocation(program, "uTex1");
			m_cFogColor = glGetUniformLocation(program, "uFogColor");
			m_cFogParams = glGetUniformLocation(program, "uFogParams");
			m_cProjInv = glGetUniformLocation(program, "uProjInv");
			m_cViewport = glGetUniformLocation(program, "uViewport");
			m_cFogRange = glGetUniformLocation(program, "uFogRange");
			m_cDepthZeroToOne = glGetUniformLocation(program, "uDepthZeroToOne");
			// Clip depth mode: the client and the harness enable
			// ARB_clip_control ZERO_TO_ONE (D3D-style depth). Query the
			// current mode; unsupported contexts leave the GL default.
			GLint clipDepthMode = 0x935E; // GL_NEGATIVE_ONE_TO_ONE
			DrainGLErrors("EnsureCombineProgram/clip");
			glGetIntegerv(0x935D /* GL_CLIP_DEPTH_MODE */, &clipDepthMode);
			if (glGetError() != GL_NO_ERROR)
				clipDepthMode = 0x935E;
			m_depthZeroToOne = clipDepthMode == 0x935F; // GL_ZERO_TO_ONE
			glUseProgram(program);
			glUniform1i(m_cTex0, 0);
			glUniform1i(m_cTex1, 1);
			glUseProgram(0);
			return true;
		}

		bool GLRenderBackend::PostProcessDepthOfField(RenderHandle colorTexture, RenderHandle depthTexture,
													  const DepthOfFieldParams& params,
													  uint32_t width, uint32_t height)
		{
			if (EffectiveTargetFailed()) return false;
			EnsureDefaultFramebuffer();
			if (!EnsureDepthOfFieldProgram()) return false;
			DrainGLErrors("PostProcessDepthOfField");

			const ResourceSlot* color = Lookup(colorTexture, ResourceKind::Texture);
			const ResourceSlot* depth = Lookup(depthTexture, ResourceKind::DepthTexture);
			if (!color || !depth || !color->glName || !depth->glName) return false;
			if (!width || !height) return false;

			GLint previousProgram = 0;
			glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
			GLint previousActiveTexture = GL_TEXTURE0;
			glGetIntegerv(GL_ACTIVE_TEXTURE, &previousActiveTexture);
			GLint previousTexture0 = 0;
			GLint previousTexture1 = 0;
			glActiveTexture(GL_TEXTURE0);
			glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture0);
			glActiveTexture(GL_TEXTURE1);
			glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture1);

			GLfloat previousTextureMatrix[16];
			glMatrixMode(GL_TEXTURE);
			glGetFloatv(GL_TEXTURE_MATRIX, previousTextureMatrix);

			glPushAttrib(GL_ALL_ATTRIB_BITS);
			glMatrixMode(GL_PROJECTION);
			glPushMatrix();
			glLoadIdentity();
			glMatrixMode(GL_MODELVIEW);
			glPushMatrix();
			glLoadIdentity();
			glMatrixMode(GL_TEXTURE);
			glLoadIdentity();
			glMatrixMode(GL_MODELVIEW);

			glDisable(GL_DEPTH_TEST);
			glDepthMask(GL_FALSE);
			glDisable(GL_BLEND);
			glDisable(GL_ALPHA_TEST);
			glDisable(GL_CULL_FACE);
			glDisable(GL_LIGHTING);
			glDisable(GL_FOG);
			glDisable(GL_SCISSOR_TEST);
			glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

			glViewport(0, 0, (GLsizei)width, (GLsizei)height);

			glUseProgram(m_dofProgram);
#if !defined(_WIN32)
			// The DOF program configures filtering through texture-object
			// parameters; a sampler object left bound from a previous stage draw
			// would override them.
			if (m_samplerObjects)
			{
				glBindSampler(0, 0);
				glBindSampler(1, 0);
			}
#endif

			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, color->glName);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_2D, depth->glName);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

			glUniform1i(m_dofSceneTexture, 0);
			glUniform1i(m_dofDepthTexture, 1);
			glUniform2f(m_dofTexelSize, 1.0f / (float)width, 1.0f / (float)height);
			glUniform1f(m_dofNearZ, params.nearZ);
			glUniform1f(m_dofFarZ, params.farZ);
			glUniform1f(m_dofFocusDistance, params.focusDistance);
			glUniform1f(m_dofFocusRange, params.focusRange);
			glUniform1f(m_dofBlurRadius, params.blurRadius);

			glBegin(GL_TRIANGLE_STRIP);
			glTexCoord2f(0.0f, 1.0f);
			glVertex2f(-1.0f, -1.0f);
			glTexCoord2f(1.0f, 1.0f);
			glVertex2f(1.0f, -1.0f);
			glTexCoord2f(0.0f, 0.0f);
			glVertex2f(-1.0f, 1.0f);
			glTexCoord2f(1.0f, 0.0f);
			glVertex2f(1.0f, 1.0f);
			glEnd();

			glUseProgram((GLuint)previousProgram);

			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, (GLuint)previousTexture0);
			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_2D, (GLuint)previousTexture1);
			glActiveTexture((GLenum)previousActiveTexture);

			glMatrixMode(GL_TEXTURE);
			glLoadMatrixf(previousTextureMatrix);
			glMatrixMode(GL_MODELVIEW);
			glPopMatrix();
			glMatrixMode(GL_PROJECTION);
			glPopMatrix();
			glMatrixMode(GL_MODELVIEW);

			glPopAttrib();
			return !CheckGLError("PostProcessDepthOfField");
		}

		void GLRenderBackend::SetViewport(int32_t x, int32_t y, uint32_t width, uint32_t height)
		{
			m_viewportX = x;
			m_viewportY = y;
			m_viewportW = width;
			m_viewportH = height;
			glViewport(x, y, (GLsizei)width, (GLsizei)height);
		}

		bool GLRenderBackend::Clear(uint32_t flags, uint32_t color, float z, uint32_t stencil)
		{
			// Drain errors raised by earlier calls first, so the check below
			// reports only what this clear raised.
			DrainGLErrors("Clear");
			EnsureDefaultFramebuffer();
			if (EffectiveTargetFailed())
				return false;
			// Bound target has no storage: the clear is a documented no-op.
			if (m_targetNoop)
				return true;
			// The seam promises a full-target clear, like D3D9's: the scissor
			// rectangle and the colour/depth write masks do not restrict it.
			// glClear honours all three and ApplyState leaves them active, so
			// the scissor test is switched off and the write masks opened for
			// the clear; the saved state is restored before returning so the
			// draw state from the last ApplyState is still in effect.
			const GLboolean scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
			GLboolean colorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
			glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
			const bool colorMaskOpen = colorMask[0] && colorMask[1] && colorMask[2] && colorMask[3];
			GLboolean depthMask = GL_TRUE;
			glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
			if (scissorEnabled)
				glDisable(GL_SCISSOR_TEST);

			GLbitfield mask = 0;
			if (flags & D3DCLEAR_TARGET)
			{
				float a = ((color >> 24) & 0xFF) / 255.0f;
				float r = ((color >> 16) & 0xFF) / 255.0f;
				float g = ((color >> 8) & 0xFF) / 255.0f;
				float b = (color & 0xFF) / 255.0f;
				glClearColor(r, g, b, a);
				mask |= GL_COLOR_BUFFER_BIT;
			}
			if (flags & D3DCLEAR_ZBUFFER)
			{
				if (!depthMask)
					glDepthMask(GL_TRUE);
				glClearDepth(z);
				mask |= GL_DEPTH_BUFFER_BIT;
			}
			if (flags & D3DCLEAR_STENCIL)
			{
				// No stencil attachment exists (depth16): documented no-op.
				glClearStencil((GLint)stencil);
				mask |= GL_STENCIL_BUFFER_BIT;
			}
			if (mask)
			{
				if (!colorMaskOpen && (mask & GL_COLOR_BUFFER_BIT))
					glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
				glClear(mask);
			}
			// Restore the raster state saved above.
			if (!colorMaskOpen && (mask & GL_COLOR_BUFFER_BIT))
				glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
			if ((mask & GL_DEPTH_BUFFER_BIT) && !depthMask)
				glDepthMask(GL_FALSE);
			if (scissorEnabled)
				glEnable(GL_SCISSOR_TEST);
			return !CheckGLError("Clear");
		}

		bool GLRenderBackend::BeginFrame()
		{
			EnsureDefaultFramebuffer();
			// Frame boundaries stay with the window layer until the swapchain
			// abstraction lands (plan §4.4 item 4); the seam still exposes the hook
			// so the façade's BeginScene/EndScene have a single owner.
			gs_lightCache.valid = false;
			return true;
		}

		bool GLRenderBackend::Present()
		{
			// Presentation is SDL_GL_SwapWindow in EterLib (GrpScreen.cpp); the GL
			// backend does not own the swapchain yet.
			return true;
		}

		void GLRenderBackend::BindStageTexture(uint32_t stage, RenderHandle texture)
		{
			// Stages 2-7 are not applied by this backend (kAppliedStages = 2;
			// the client and the engine only ever use stages 0-1). Binding a
			// texture there must not enable the GL texture unit, otherwise the
			// fixed-function pipeline samples it with the default MODULATE env
			// while the D3D9 stage is DISABLED (pinned by test_render_pins).
			if (stage >= kAppliedStages) return;

			ResourceSlot* slot = Lookup(texture, ResourceKind::Texture);
			glActiveTexture(GL_TEXTURE0 + stage);
			if (slot && slot->glName)
			{
				glEnable(GL_TEXTURE_2D);
				glBindTexture(GL_TEXTURE_2D, slot->glName);
			}
			else
			{
				glBindTexture(GL_TEXTURE_2D, 0);
				glDisable(GL_TEXTURE_2D);
			}
		}

		void GLRenderBackend::ApplyState(const RenderState& state)
		{
			// Void seam entry point: a state that cannot be established (the
			// combine shader is required but unavailable) is reported by the
			// Draw() that would have used it.
			(void)ApplyStateChecked(state);
		}

		bool GLRenderBackend::ApplyStateChecked(const RenderState& state)
		{
			EnsureDefaultFramebuffer();
			EnsureSamplerObjects();
			// Texture units above the two applied stages stay disabled: nothing
			// else in the backend enables them (BindStageTexture rejects
			// stage >= kAppliedStages), so this runs once per process.
			static bool s_unusedUnitsDisabled = false;
			if (!s_unusedUnitsDisabled)
			{
				s_unusedUnitsDisabled = true;
				for (uint32_t stage = kAppliedStages; stage < kRenderMaxTextureStages; ++stage)
				{
					glActiveTexture(GL_TEXTURE0 + stage);
					glDisable(GL_TEXTURE_2D);
					glDisable(GL_TEXTURE_GEN_S);
					glDisable(GL_TEXTURE_GEN_T);
				}
				glActiveTexture(GL_TEXTURE0);
			}
			// 1. Matrix Setup
			// When rendering into an FBO we flip the clip-space Y axis. Direct3D render
			// targets store row 0 at the top, while OpenGL stores the bottom row first;
			// flipping keeps the resulting texture sampleable with the client's D3D
			// texture matrices (character shadow map, snow blur, ...).
			const bool flipY = state.inRenderTarget;
			// Negate the projection's Y output row (S * M, including translation) so
			// that D3D's top row lands at texture row 0.
			auto applyClipYFlip = [flipY]()
			{
				if (!flipY) return;
				GLfloat proj[16];
				glGetFloatv(GL_PROJECTION_MATRIX, proj);
				proj[1] = -proj[1];
				proj[5] = -proj[5];
				proj[9] = -proj[9];
				proj[13] = -proj[13];
				glLoadMatrixf(proj);
			};
			DWORD posType = state.fvf & D3DFVF_POSITION_MASK;
			bool isPerspective = false;
			if (posType == D3DFVF_XYZRHW)
			{
				// Pre-transformed 2D screen vertices
				glMatrixMode(GL_PROJECTION);
				glLoadIdentity();
				glOrtho(0.0, (double)state.viewportWidth, (double)state.viewportHeight, 0.0, -1000.0, 1000.0);
				applyClipYFlip();
				glMatrixMode(GL_MODELVIEW);
				glLoadIdentity();
			}
			else
			{
				// Direct3D 3D perspective projections have _44 == 0.0f (perspective divide).
				// The client's 2D interface projection (SetOrtho2D) is an off-centre
				// orthographic matrix with _41/_42 == -1/+1; it needs the half-pixel
				// screen-space replacement. Centred orthographic projections (shadow
				// map, SetOrtho3D) must use the matrix supplied by the client.
				const float* proj = state.projection;
				isPerspective = (proj[15] == 0.0f);
				const bool isScreenOrtho = !isPerspective && (proj[12] != 0.0f || proj[13] != 0.0f);
				glMatrixMode(GL_PROJECTION);
				if (isPerspective || !isScreenOrtho)
				{
					glLoadMatrixf(proj);
				}
				else
				{
					// 2D Orthographic Pipeline (UI with half-pixel texel offset)
					glLoadIdentity();
					glOrtho(-0.5, (double)state.viewportWidth - 0.5, (double)state.viewportHeight - 0.5, -0.5, -1000.0, 1000.0);
				}
				applyClipYFlip();
				glMatrixMode(GL_MODELVIEW);
				glLoadMatrixf(state.view);
				ApplyFixedFunctionLighting(state);
				glMultMatrixf(state.world);
			}

			if (posType == D3DFVF_XYZRHW)
				glDisable(GL_LIGHTING);

			// 2. Depth Test & Write
			if (state.zEnable)
			{
				glEnable(GL_DEPTH_TEST);
				glDepthFunc(ToGLCmpFunc(state.zFunc));
			}
			else
			{
				glDisable(GL_DEPTH_TEST);
			}
			glDepthMask(state.zWriteEnable ? GL_TRUE : GL_FALSE);

			// 3. Alpha Blending
			if (state.alphaBlendEnable)
			{
				glEnable(GL_BLEND);
				glBlendFunc(ToGLBlend(state.srcBlend), ToGLBlend(state.destBlend));
			}
			else
			{
				glDisable(GL_BLEND);
			}

			// 4. Alpha Testing
			if (state.alphaTestEnable)
			{
				glEnable(GL_ALPHA_TEST);
				glAlphaFunc(ToGLCmpFunc(state.alphaFunc), (GLclampf)(state.alphaRef / 255.0f));
			}
			else
			{
				glDisable(GL_ALPHA_TEST);
			}

			// 5. Fog (D3D9 vertex/table fog emulation)
			// The client enables fog per environment (CMapManager::BeginEnvironment) and
			// temporarily switches the fog colour to white while drawing multiplicative
			// shadow passes. GL's fixed-function fog uses the eye-space depth as the fog
			// coordinate, which matches D3D's non-range vertex fog closely enough.
			const DWORD fogMode = (state.fogTableMode != D3DFOG_NONE) ? state.fogTableMode : state.fogVertexMode;
			const bool fogActive = state.fogEnable && isPerspective && fogMode != D3DFOG_NONE &&
				(fogMode != D3DFOG_LINEAR || state.fogEnd > state.fogStart);
			// Fog state handed to the combiner shader: the fixed-function fog
			// stage does not run while a fragment shader is active, so the
			// shader evaluates the same three modes from these uniforms.
			const float fogModeCode = !fogActive ? 0.0f
				: (fogMode == D3DFOG_LINEAR) ? 1.0f
				: (fogMode == D3DFOG_EXP) ? 2.0f
				: 3.0f;
			if (fogActive)
			{
				glEnable(GL_FOG);
				// D3D9 RANGEFOGENABLE applies to vertex fog only: the fog
				// coordinate is the eye-space distance (per-vertex array set
				// up in Draw) instead of the fragment depth.
				const bool rangeFog = state.rangeFogEnable && state.fogTableMode == D3DFOG_NONE;
				glFogi(0x8450 /* GL_FOG_COORD_SRC */, rangeFog ? 0x8451 /* GL_FOG_COORD */
															  : 0x8452 /* GL_FRAGMENT_DEPTH */);
				const GLfloat fogColor[4] = {
					((state.fogColor >> 16) & 0xFF) / 255.0f,
					((state.fogColor >> 8) & 0xFF) / 255.0f,
					(state.fogColor & 0xFF) / 255.0f,
					((state.fogColor >> 24) & 0xFF) / 255.0f};
				glFogfv(GL_FOG_COLOR, fogColor);
				switch (fogMode)
				{
					case D3DFOG_LINEAR:
						glFogi(GL_FOG_MODE, GL_LINEAR);
						glFogf(GL_FOG_START, state.fogStart);
						glFogf(GL_FOG_END, state.fogEnd);
						break;
					case D3DFOG_EXP:
						glFogi(GL_FOG_MODE, GL_EXP);
						glFogf(GL_FOG_DENSITY, state.fogDensity);
						break;
					case D3DFOG_EXP2:
						glFogi(GL_FOG_MODE, GL_EXP2);
						glFogf(GL_FOG_DENSITY, state.fogDensity);
						break;
					default:
						break;
				}
				glHint(GL_FOG_HINT, GL_NICEST);
			}
			else
			{
				glDisable(GL_FOG);
			}

			// 6. Culling
			if (state.cullMode == D3DCULL_NONE)
			{
				glDisable(GL_CULL_FACE);
			}
			else
			{
				glEnable(GL_CULL_FACE);
				// D3D's front face is clockwise in screen space. The clip-space Y flip
				// used for render targets reverses the window-space winding.
				glFrontFace(flipY ? GL_CCW : GL_CW);
				glCullFace((state.cullMode == D3DCULL_CW) ? GL_FRONT : GL_BACK);
			}

			// 6b. Scissor (D3DRS_SCISSORTESTENABLE + SetScissorRect)
			if (state.scissorTest)
			{
				glEnable(GL_SCISSOR_TEST);
				glScissor((GLint)state.scissor[0], (GLint)state.scissor[1],
						  (GLsizei)(state.scissor[2] > 0 ? state.scissor[2] : 0),
						  (GLsizei)(state.scissor[3] > 0 ? state.scissor[3] : 0));
			}
			else
			{
				glDisable(GL_SCISSOR_TEST);
			}

			// 6c. Colour write mask (D3DRS_COLORWRITEENABLE)
			glColorMask((state.colorWriteEnable & 1u) ? GL_TRUE : GL_FALSE,
						(state.colorWriteEnable & 2u) ? GL_TRUE : GL_FALSE,
						(state.colorWriteEnable & 4u) ? GL_TRUE : GL_FALSE,
						(state.colorWriteEnable & 8u) ? GL_TRUE : GL_FALSE);

			// 7. Fill Mode
			if (state.fillMode == D3DFILL_WIREFRAME)
			{
				glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
			}
			else if (state.fillMode == D3DFILL_POINT)
			{
				glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
			}
			else
			{
				glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
			}

			// 8. Textures & Transforms
			const UINT numTex = (state.fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
			const GLfloat texFactor[4] = {
				((state.textureFactor >> 16) & 0xFF) / 255.0f,
				((state.textureFactor >> 8) & 0xFF) / 255.0f,
				(state.textureFactor & 0xFF) / 255.0f,
				((state.textureFactor >> 24) & 0xFF) / 255.0f};

			bool stageActive[2] = {false, false};
			bool needsCombineShader = false;
			for (uint32_t stage = 0; stage < kAppliedStages; ++stage)
			{
				const RenderState::TextureStage& ss = state.stages[stage];
				const ResourceSlot* texture = Lookup(state.textures[stage], ResourceKind::Texture);
				stageActive[stage] = texture && texture->glName &&
									 !(ss.colorOp == D3DTOP_DISABLE && ss.alphaOp == D3DTOP_DISABLE);
				if (stageActive[stage] && !IsFixedColorOpExact(ss.colorOp))
					needsCombineShader = true;
			}

			bool needsNormalize = ShouldUseLighting(state);
			for (uint32_t stage = 0; stage < kAppliedStages; ++stage)
			{
				const DWORD tciMode = state.stages[stage].texCoordIndex & 0xFFFF0000u;
				if (tciMode == D3DTSS_TCI_CAMERASPACENORMAL ||
					tciMode == D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR ||
					tciMode == D3DTSS_TCI_SPHEREMAP)
				{
					needsNormalize = true;
					break;
				}
			}
			if (needsNormalize)
				glEnable(GL_NORMALIZE);
			else
				glDisable(GL_NORMALIZE);

			for (uint32_t stage = 0; stage < kAppliedStages; ++stage)
			{
				glActiveTexture(GL_TEXTURE0 + stage);
				glDisable(GL_TEXTURE_GEN_R);
				glDisable(GL_TEXTURE_GEN_Q);

				const RenderState::TextureStage& ss = state.stages[stage];
				const RenderState::SamplerStage& sampler = state.samplers[stage];

				const ResourceSlot* texture = Lookup(state.textures[stage], ResourceKind::Texture);

				// If this texture stage is disabled or no texture is bound, disable it
				if ((ss.colorOp == D3DTOP_DISABLE && ss.alphaOp == D3DTOP_DISABLE) ||
					!texture || !texture->glName)
				{
					glBindTexture(GL_TEXTURE_2D, 0);
					glDisable(GL_TEXTURE_2D);
				#if !defined(_WIN32)
					if (m_samplerObjects) glBindSampler(stage, 0);
				#endif
					glDisable(GL_TEXTURE_GEN_S);
					glDisable(GL_TEXTURE_GEN_T);
					glMatrixMode(GL_TEXTURE);
					glLoadIdentity();
					glMatrixMode(GL_MODELVIEW);
					continue;
				}

				glEnable(GL_TEXTURE_2D);
				glBindTexture(GL_TEXTURE_2D, texture->glName);

				// Texture factor (D3DTA_TFACTOR maps to GL_CONSTANT)
				glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, texFactor);

				// Fixed-function combine emulation (color + alpha). In the
				// fragment-shader path the combine is evaluated from uniforms.
				if (!needsCombineShader)
				{
					SetStageColorCombine(ss.colorOp, ss.colorArg0, ss.colorArg1, ss.colorArg2);
					SetStageAlphaCombine(ss.alphaOp, ss.alphaArg1, ss.alphaArg2);
				}

				// Apply texture sampler states. Sampler objects (ARB_sampler_objects)
				// let each stage keep its own wrap/filter state even when the same
				// texture is bound to both units; the texture-object path remains the
				// fallback when the extension is absent.
				const bool hasMips = state.textureHasMips[stage];
				GLint wrapS = GL_REPEAT;
				if (sampler.addressU == D3DTADDRESS_CLAMP) wrapS = GL_CLAMP_TO_EDGE;
				else if (sampler.addressU == D3DTADDRESS_BORDER) wrapS = GL_CLAMP_TO_BORDER;
				else if (sampler.addressU == D3DTADDRESS_MIRROR) wrapS = 0x8370; // GL_MIRRORED_REPEAT
				else if (sampler.addressU == D3DTADDRESS_MIRRORONCE)
					wrapS = m_mirrorClampSupported ? 0x8743 /* GL_MIRROR_CLAMP_TO_EDGE */ : GL_CLAMP_TO_EDGE;
				GLint wrapT = GL_REPEAT;
				if (sampler.addressV == D3DTADDRESS_CLAMP) wrapT = GL_CLAMP_TO_EDGE;
				else if (sampler.addressV == D3DTADDRESS_BORDER) wrapT = GL_CLAMP_TO_BORDER;
				else if (sampler.addressV == D3DTADDRESS_MIRROR) wrapT = 0x8370; // GL_MIRRORED_REPEAT
				else if (sampler.addressV == D3DTADDRESS_MIRRORONCE)
					wrapT = m_mirrorClampSupported ? 0x8743 /* GL_MIRROR_CLAMP_TO_EDGE */ : GL_CLAMP_TO_EDGE;
				const GLint mag = (sampler.magFilter == D3DTEXF_POINT) ? GL_NEAREST : GL_LINEAR;
				GLint min;
				if (hasMips)
					min = (sampler.minFilter == D3DTEXF_POINT) ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR;
				else
					min = (sampler.minFilter == D3DTEXF_POINT) ? GL_NEAREST : GL_LINEAR;
				const bool border = sampler.addressU == D3DTADDRESS_BORDER ||
									sampler.addressV == D3DTADDRESS_BORDER;
				const DWORD c = sampler.borderColor;
				const GLfloat borderColor[4] = {
					((c >> 16) & 0xFF) / 255.0f,
					((c >> 8) & 0xFF) / 255.0f,
					(c & 0xFF) / 255.0f,
					((c >> 24) & 0xFF) / 255.0f};
				if (m_samplerObjects)
				{
#if !defined(_WIN32)
					const GLuint smp = m_sampler[stage];
					glBindSampler(stage, smp);
					glSamplerParameteri(smp, GL_TEXTURE_WRAP_S, wrapS);
					glSamplerParameteri(smp, GL_TEXTURE_WRAP_T, wrapT);
					glSamplerParameteri(smp, GL_TEXTURE_MAG_FILTER, mag);
					glSamplerParameteri(smp, GL_TEXTURE_MIN_FILTER, min);
					if (border)
						glSamplerParameterfv(smp, GL_TEXTURE_BORDER_COLOR, borderColor);
#endif
				}
				else
				{
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapS);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapT);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
					if (border)
						glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, borderColor);
				}

				// Texture coordinate generation / texture matrix.
				// In Direct3D, a cameraspace-position TCI produces the full camera-space
				// position (x, y, z, 1), which is then multiplied by the texture matrix.
				// Baking that matrix into GL_EYE_LINEAR planes reproduces it exactly.
				const DWORD tci = ss.texCoordIndex;
				const DWORD tciMode = tci & 0xFFFF0000u;
				const bool hasTransform = (ss.texTransformFlags & ~D3DTTFF_PROJECTED) != D3DTTFF_DISABLE;
				const bool isProjected = (ss.texTransformFlags & D3DTTFF_PROJECTED) != 0;
				const D3DXMATRIX* pTexMatrix = hasTransform
												   ? reinterpret_cast<const D3DXMATRIX*>(state.textureMatrices[stage])
												   : nullptr;

				if (tciMode == D3DTSS_TCI_CAMERASPACEPOSITION)
				{
					ApplyCameraSpacePositionTexGen(pTexMatrix, isProjected);
					glMatrixMode(GL_TEXTURE);
					glLoadIdentity();
					glMatrixMode(GL_MODELVIEW);
				}
				else if (tciMode == D3DTSS_TCI_CAMERASPACENORMAL ||
						 tciMode == D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR ||
						 tciMode == D3DTSS_TCI_SPHEREMAP)
				{
					GLenum genMode = GL_REFLECTION_MAP;
					if (tciMode == D3DTSS_TCI_CAMERASPACENORMAL)
						genMode = GL_NORMAL_MAP;
					else if (tciMode == D3DTSS_TCI_SPHEREMAP)
						genMode = GL_SPHERE_MAP;

					glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, genMode);
					glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, genMode);
					glEnable(GL_TEXTURE_GEN_S);
					glEnable(GL_TEXTURE_GEN_T);
					glMatrixMode(GL_TEXTURE);
					if (pTexMatrix)
						glLoadMatrixf((const GLfloat*)pTexMatrix);
					else
						glLoadIdentity();
					glMatrixMode(GL_MODELVIEW);
				}
				else if (tciMode == D3DTSS_TCI_PASSTHRU && stage >= (int)numTex)
				{
					// No per-vertex texture coordinates for this stage: preserve the
					// legacy eye-linear behaviour applied through the texture matrix.
					ApplyCameraSpacePositionTexGen(nullptr, false);
					glMatrixMode(GL_TEXTURE);
					if (pTexMatrix)
						glLoadMatrixf((const GLfloat*)pTexMatrix);
					else
						glLoadIdentity();
					glMatrixMode(GL_MODELVIEW);
				}
				else
				{
					glDisable(GL_TEXTURE_GEN_S);
					glDisable(GL_TEXTURE_GEN_T);
					glMatrixMode(GL_TEXTURE);
					if (pTexMatrix)
						glLoadMatrixf((const GLfloat*)pTexMatrix);
					else
						glLoadIdentity();
					glMatrixMode(GL_MODELVIEW);
				}
			}
			glActiveTexture(GL_TEXTURE0);

			if (needsCombineShader)
			{
				if (!EnsureCombineProgram())
				{
					// Honest failure: without the combiner program the
					// D3DTOP operations GL_COMBINE cannot express would be
					// skipped while program 0 renders the raw texel.
					if (!m_combineFailureLogged)
					{
						m_combineFailureLogged = true;
						std::fprintf(stderr, "[gl] draw blocked: combine shader unavailable\n");
					}
					glUseProgram(0);
					return false;
				}
				const RenderState::TextureStage& ss0 = state.stages[0];
				const RenderState::TextureStage& ss1 = state.stages[1];
				const GLfloat stage0C[4] = {(GLfloat)ss0.colorOp, (GLfloat)ss0.colorArg0,
											(GLfloat)ss0.colorArg1, (GLfloat)ss0.colorArg2};
				const GLfloat stage0A[4] = {(GLfloat)ss0.alphaOp, (GLfloat)ss0.alphaArg1,
											(GLfloat)ss0.alphaArg2, stageActive[0] ? 1.0f : 0.0f};
				const GLfloat stage1C[4] = {(GLfloat)ss1.colorOp, (GLfloat)ss1.colorArg0,
											(GLfloat)ss1.colorArg1, (GLfloat)ss1.colorArg2};
				const GLfloat stage1A[4] = {(GLfloat)ss1.alphaOp, (GLfloat)ss1.alphaArg1,
											(GLfloat)ss1.alphaArg2, stageActive[1] ? 1.0f : 0.0f};
				const GLfloat fogColor[4] = {
					((state.fogColor >> 16) & 0xFF) / 255.0f,
					((state.fogColor >> 8) & 0xFF) / 255.0f,
					(state.fogColor & 0xFF) / 255.0f,
					((state.fogColor >> 24) & 0xFF) / 255.0f};
				const GLfloat fogParams[4] = {state.fogStart, state.fogEnd, state.fogDensity, fogModeCode};
				glUseProgram(m_combineProgram);
				glUniform4fv(m_cStage0C, 1, stage0C);
				glUniform4fv(m_cStage0A, 1, stage0A);
				glUniform4fv(m_cStage1C, 1, stage1C);
				glUniform4fv(m_cStage1A, 1, stage1A);
				glUniform4fv(m_cTexFactor, 1, texFactor);
				glUniform4fv(m_cFogColor, 1, fogColor);
				glUniform4fv(m_cFogParams, 1, fogParams);
				GLfloat currentProj[16];
				glGetFloatv(GL_PROJECTION_MATRIX, currentProj);
				D3DXMATRIX projMat;
				std::memcpy(&projMat, currentProj, sizeof(projMat));
				D3DXMATRIX invProj;
				GLfloat invProjData[16] = {};
				if (D3DXMatrixInverse(&invProj, nullptr, &projMat))
				{
					std::memcpy(invProjData, &invProj, sizeof(invProjData));
					glUniformMatrix4fv(m_cProjInv, 1, GL_FALSE, invProjData);
				}
				const float vpW = m_viewportW ? (float)m_viewportW : (float)state.viewportWidth;
				const float vpH = m_viewportH ? (float)m_viewportH : (float)state.viewportHeight;
				glUniform4f(m_cViewport, (float)m_viewportX, (float)m_viewportY, vpW, vpH);
				const bool rangeFogShader = state.rangeFogEnable && state.fogTableMode == D3DFOG_NONE;
				glUniform1f(m_cFogRange, rangeFogShader ? 1.0f : 0.0f);
				glUniform1f(m_cDepthZeroToOne, m_depthZeroToOne ? 1.0f : 0.0f);
			}
			else
			{
				glUseProgram(0);
			}
			return true;
		}

		bool GLRenderBackend::Draw(const DrawCall& call)
		{
			auto drawWithState = [this, &call](const RenderState& state, bool writeAlpha) -> bool
			{
				// Invalid bound target (failed allocation): fail the draw
				// instead of drawing somewhere else.
				if (EffectiveTargetFailed())
					return false;
				// Bound target has no storage: the draw is the documented no-op.
				if (m_targetNoop)
					return true;
				// Drain errors from earlier calls so the result below reports
				// this draw only.
				DrainGLErrors("Draw");
				if (!ApplyStateChecked(state))
					return false;
				if (!writeAlpha)
				{
					// Glow pass: destination alpha stays untouched (GL
					// glColorMask) while the state's RGB write mask applies.
					glColorMask((state.colorWriteEnable & 1u) ? GL_TRUE : GL_FALSE,
								(state.colorWriteEnable & 2u) ? GL_TRUE : GL_FALSE,
								(state.colorWriteEnable & 4u) ? GL_TRUE : GL_FALSE, GL_FALSE);
				}

				const BYTE* vbData = static_cast<const BYTE*>(call.vertexData);
				SetupVertexArrays(vbData, call.stride, call.fvf, call.primaryColor);
				const bool rangeFog = RangeFogActive(state);
				if (rangeFog)
					SetupRangeFogVertexArray(call, state);

				const GLenum mode = ToGLPrimitive((D3DPRIMITIVETYPE)call.primitiveType);
				if (call.indexData)
				{
					const GLenum indexType = call.index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
					glDrawElements(mode, (GLsizei)call.indexCount, indexType, call.indexData);
				}
				else
				{
					glDrawArrays(mode, (GLint)call.startVertex, (GLsizei)call.vertexCount);
				}

				TeardownVertexArrays(call.fvf);
				if (rangeFog)
					glDisableClientState(0x8457 /* GL_FOG_COORD_ARRAY */);
				// A failed draw (e.g. a rejected allocation during the state
				// setup) must not report success.
				return !CheckGLError("Draw");
			};

			const ResourceSlot* sphereMap = Lookup(call.state.textures[1], ResourceKind::Texture);
			const bool specularAdd = sphereMap && sphereMap->glName &&
									 call.state.stages[1].colorOp == D3DTOP_MODULATEALPHA_ADDCOLOR;

			if (!specularAdd)
				return drawWithState(call.state, true);

			RenderState baseState = call.state;
			baseState.stages[1].colorOp = D3DTOP_DISABLE;
			baseState.stages[1].alphaOp = D3DTOP_DISABLE;
			if (!drawWithState(baseState, true))
				return false;

			if ((call.state.textureFactor >> 24) == 0)
				return true;

			RenderState glowState = call.state;
			glowState.stages[1].colorOp = D3DTOP_SELECTARG2;
			glowState.stages[1].colorArg2 = D3DTA_TEXTURE;
			glowState.stages[1].alphaOp = D3DTOP_SELECTARG1;
			glowState.stages[1].alphaArg1 = D3DTA_CURRENT;
			glowState.alphaBlendEnable = true;
			glowState.srcBlend = D3DBLEND_SRCALPHA;
			glowState.destBlend = D3DBLEND_ONE;
			glowState.zWriteEnable = false;
			if (glowState.zEnable)
				glowState.zFunc = D3DCMP_LESSEQUAL;
			return drawWithState(glowState, false);
		}

		bool GLRenderBackend::Readback(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
									   uint32_t* outArgb)
		{
			if (!outArgb || !width || !height) return false;
			// The GL error state is sticky: an error raised earlier in the frame
			// would make a successful readback look failed. Drain it first so the
			// check below only sees what this call raises.
			GLenum stale = glGetError();
			if (stale != GL_NO_ERROR)
			{
				// The error belongs to an earlier draw call, not to this read:
				// report it instead of letting it hide inside the drain.
				fprintf(stderr, "[gl] Readback: discarded stale GL error 0x%04x before reading\n", stale);
				while (glGetError() != GL_NO_ERROR) {}
			}
			glPixelStorei(GL_PACK_ALIGNMENT, 1);
			glReadPixels((GLint)x, (GLint)y, (GLsizei)width, (GLsizei)height,
						 GL_BGRA, GL_UNSIGNED_BYTE, outArgb);
			return glGetError() == GL_NO_ERROR;
		}

	} // namespace gl
} // namespace eterbase

#endif // OPENMT2_RENDERER_GL
