// Vulkan backend (experimental).
//
// The D3D9 compatibility façade above the renderer seam is unchanged: this
// file translates the same RenderState snapshot into Vulkan pipeline state and
// one GLSL 450 shader pair (compiled to SPIR-V at build time) that emulates
// the fixed-function stage. Offscreen rendering only: the default render
// target is a backend-owned colour image read back through Readback().

#if defined(OPENMT2_RENDERER_VK)

#include "VulkanRenderBackend.h"

#include <Neoeter/Platform/Base/BenchMode.h>

#include <Neoeter/Platform/DirectXMathCompat.h>

#include <vulkan/vulkan.h>

#include "vk_shaders_generated.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <tuple>
#include <vector>

	namespace eterbase
	{
		namespace vk
		{
			namespace
			{
				// Fault injection for the frame-safety witnesses: only the
				// exact named fault changes behaviour.
				bool VkFault(const char* name)
				{
					const char* v = std::getenv("OPENMT2_VK_FAULT");
					return v && name && std::strcmp(v, name) == 0;
				}

				// Teardown classification counters. Static so a
				// test can inspect them after Platform_ResetRenderBackend() has
				// deleted the backend instance.
				uint64_t g_teardownNormal = 0;
				uint64_t g_teardownDeviceLost = 0;
				uint64_t g_teardownUnproven = 0;
				size_t g_teardownPendingRemaining = 0;
				// Pending-destroy (quarantine) items actually retired by a
				// proven wait, accumulated across backend instances.
				uint64_t g_quarantineRetired = 0;

// Per-frame ring capacity: a measured in-game frame peaks at 2020
			// uniform slots and 15.5 MiB of vertex/index data once the map has
			// streamed its chunks in (the 16 MiB ring dropped the whole world
			// pass a few frames later), so keep a 4x / 2x margin.
			constexpr uint32_t kMaxUboSlots = 8192;
			constexpr uint32_t kVboBytes = 64u * 1024u * 1024u;

			// --- Texture format conversion -------------------------------------
			// The seam hands D3DFORMAT values; the backend expands every supported
			// format to RGBA8 so one shader path serves them all.

			inline uint8_t Expand4(uint32_t v) { return (uint8_t)(((v & 0xFu) << 4) | (v & 0xFu)); }
			inline uint8_t Expand5(uint32_t v) { return (uint8_t)(((v & 0x1Fu) << 3) | ((v & 0x1Fu) >> 2)); }
			inline uint8_t Expand6(uint32_t v) { return (uint8_t)(((v & 0x3Fu) << 2) | ((v & 0x3Fu) >> 4)); }

			inline void Expand565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b)
			{
				r = Expand5((c >> 11) & 0x1F);
				g = Expand6((c >> 5) & 0x3F);
				b = Expand5(c & 0x1F);
			}

			// Mesa's S3TC decode uses 8-bit fixed interpolation weights:
			// palette = ((256 - w) * c0 + w * c1) >> 8, with
			// w = floor(k * 255 / den). Reproducing the same integer table
			// makes the VK CPU decode byte-identical to GL/GLES.
			inline uint8_t BlendBc(uint8_t c0, uint8_t c1, uint32_t w)
			{
				return (uint8_t)(((256u - w) * c0 + w * c1) >> 8);
			}
			inline uint32_t BcWeight(uint32_t k, uint32_t den)
			{
				return (k * 255u) / den;
			}

			// Decodes one 4x4 BC1 colour block into 16 RGBA pixels.
			inline void DecodeBc1Colour(const uint8_t* block, uint8_t out[16][4], bool allowAlpha)
			{
				const uint16_t c0 = (uint16_t)(block[0] | (block[1] << 8));
				const uint16_t c1 = (uint16_t)(block[2] | (block[3] << 8));
				const uint32_t bits = (uint32_t)block[4] | ((uint32_t)block[5] << 8) |
									  ((uint32_t)block[6] << 16) | ((uint32_t)block[7] << 24);
				uint8_t r0, g0, b0, r1, g1, b1;
				Expand565(c0, r0, g0, b0);
				Expand565(c1, r1, g1, b1);
				uint8_t palette[4][4];
				palette[0][0] = r0; palette[0][1] = g0; palette[0][2] = b0; palette[0][3] = 255;
				palette[1][0] = r1; palette[1][1] = g1; palette[1][2] = b1; palette[1][3] = 255;
				if (c0 > c1 || !allowAlpha)
				{
					const uint32_t w2 = BcWeight(1, 3);
					const uint32_t w3 = BcWeight(2, 3);
					palette[2][0] = BlendBc(r0, r1, w2);
					palette[2][1] = BlendBc(g0, g1, w2);
					palette[2][2] = BlendBc(b0, b1, w2);
					palette[2][3] = 255;
					palette[3][0] = BlendBc(r0, r1, w3);
					palette[3][1] = BlendBc(g0, g1, w3);
					palette[3][2] = BlendBc(b0, b1, w3);
					palette[3][3] = 255;
				}
				else
				{
					// BC1 punch-through: average rounds up, index 3 transparent.
					palette[2][0] = (uint8_t)((r0 + r1 + 1) >> 1);
					palette[2][1] = (uint8_t)((g0 + g1 + 1) >> 1);
					palette[2][2] = (uint8_t)((b0 + b1 + 1) >> 1);
					palette[2][3] = 255;
					palette[3][0] = 0; palette[3][1] = 0; palette[3][2] = 0; palette[3][3] = 0;
				}
				for (int i = 0; i < 16; ++i)
				{
					const uint32_t idx = (bits >> (2 * i)) & 3u;
					out[i][0] = palette[idx][0];
					out[i][1] = palette[idx][1];
					out[i][2] = palette[idx][2];
					out[i][3] = palette[idx][3];
				}
			}

			// Decodes one 4x4 BC2/BC3 alpha block (BC2: explicit 4-bit, BC3: 3-bit indices).
			inline void DecodeBcAlpha(const uint8_t* block, bool explicit4, uint8_t alpha[16])
			{
				if (explicit4)
				{
					for (int i = 0; i < 16; ++i)
					{
						const uint8_t byte = block[i / 2];
						const uint8_t nibble = (i % 2 == 0) ? (byte & 0x0F) : (byte >> 4);
						alpha[i] = (uint8_t)(nibble * 17);
					}
					return;
				}
				const uint8_t a0 = block[0];
				const uint8_t a1 = block[1];
				uint8_t palette[8];
				palette[0] = a0;
				palette[1] = a1;
				if (a0 > a1)
				{
					for (uint32_t k = 1; k <= 6; ++k)
						palette[k + 1] = BlendBc(a0, a1, BcWeight(k, 7));
				}
				else
				{
					for (uint32_t k = 1; k <= 4; ++k)
						palette[k + 1] = BlendBc(a0, a1, BcWeight(k, 5));
					palette[6] = 0;
					palette[7] = 255;
				}
				uint64_t bits = 0;
				for (int i = 0; i < 6; ++i)
					bits |= (uint64_t)block[2 + i] << (8 * i);
				for (int i = 0; i < 16; ++i)
					alpha[i] = palette[(bits >> (3 * i)) & 7u];
			}

			// Expands a D3DFORMAT texture into RGBA8. Returns false for formats the
			// backend does not support yet.
			bool ConvertTextureToRgba(uint32_t format, uint32_t width, uint32_t height,
									  const void* data, size_t dataSize, std::vector<uint8_t>& out)
			{
				const D3DFORMAT fmt = static_cast<D3DFORMAT>(format);
				const uint8_t* src = static_cast<const uint8_t*>(data);
				const size_t pixels = (size_t)width * height;
				out.assign(pixels * 4, 0);

				switch (fmt)
				{
					case D3DFMT_A8R8G8B8:
					case D3DFMT_X8R8G8B8:
					{
						if (dataSize < pixels * 4) return false;
						for (size_t i = 0; i < pixels; ++i)
						{
							out[i * 4 + 0] = src[i * 4 + 2];
							out[i * 4 + 1] = src[i * 4 + 1];
							out[i * 4 + 2] = src[i * 4 + 0];
							out[i * 4 + 3] = (fmt == D3DFMT_X8R8G8B8) ? 255 : src[i * 4 + 3];
						}
						return true;
					}
					case D3DFMT_R8G8B8:
					{
						if (dataSize < pixels * 3) return false;
						for (size_t i = 0; i < pixels; ++i)
						{
							out[i * 4 + 0] = src[i * 3 + 0];
							out[i * 4 + 1] = src[i * 3 + 1];
							out[i * 4 + 2] = src[i * 3 + 2];
							out[i * 4 + 3] = 255;
						}
						return true;
					}
					case D3DFMT_R5G6B5:
					case D3DFMT_X1R5G5B5:
					case D3DFMT_A1R5G5B5:
					case D3DFMT_A4R4G4B4:
					case D3DFMT_X4R4G4B4:
					{
						if (dataSize < pixels * 2) return false;
						for (size_t i = 0; i < pixels; ++i)
						{
							const uint16_t v = (uint16_t)(src[i * 2] | (src[i * 2 + 1] << 8));
							uint8_t r, g, b, a = 255;
							if (fmt == D3DFMT_R5G6B5)
							{
								r = Expand5((v >> 11) & 0x1F);
								g = Expand6((v >> 5) & 0x3F);
								b = Expand5(v & 0x1F);
							}
							else if (fmt == D3DFMT_A4R4G4B4 || fmt == D3DFMT_X4R4G4B4)
							{
								r = Expand4((v >> 8) & 0xF);
								g = Expand4((v >> 4) & 0xF);
								b = Expand4(v & 0xF);
								a = (fmt == D3DFMT_X4R4G4B4) ? 255 : Expand4((v >> 12) & 0xF);
							}
							else
							{
								r = Expand5((v >> 10) & 0x1F);
								g = Expand5((v >> 5) & 0x1F);
								b = Expand5(v & 0x1F);
								a = (fmt == D3DFMT_X1R5G5B5) ? 255 : (((v >> 15) & 1) ? 255 : 0);
							}
							out[i * 4 + 0] = r;
							out[i * 4 + 1] = g;
							out[i * 4 + 2] = b;
							out[i * 4 + 3] = a;
						}
						return true;
					}
					case D3DFMT_DXT1:
					case D3DFMT_DXT3:
					case D3DFMT_DXT5:
					{
						const uint32_t bw = std::max(1u, (width + 3) / 4);
						const uint32_t bh = std::max(1u, (height + 3) / 4);
						const size_t blockBytes = (fmt == D3DFMT_DXT1) ? 8 : 16;
						if (dataSize < (size_t)bw * bh * blockBytes) return false;
						for (uint32_t by = 0; by < bh; ++by)
						{
							for (uint32_t bx = 0; bx < bw; ++bx)
							{
								const uint8_t* block = src + ((size_t)by * bw + bx) * blockBytes;
								uint8_t pixels4[16][4];
								uint8_t alpha[16];
								if (fmt == D3DFMT_DXT1)
								{
									DecodeBc1Colour(block, pixels4, true);
								}
								else
								{
									DecodeBcAlpha(block, fmt == D3DFMT_DXT3, alpha);
									DecodeBc1Colour(block + 8, pixels4, false);
									for (int i = 0; i < 16; ++i)
										pixels4[i][3] = alpha[i];
								}
								for (int py = 0; py < 4; ++py)
								{
									const uint32_t y = by * 4 + py;
									if (y >= height) continue;
									for (int px = 0; px < 4; ++px)
									{
										const uint32_t x = bx * 4 + px;
										if (x >= width) continue;
										const uint8_t* p = pixels4[py * 4 + px];
										uint8_t* dst = &out[((size_t)y * width + x) * 4];
										dst[0] = p[0]; dst[1] = p[1]; dst[2] = p[2]; dst[3] = p[3];
									}
								}
							}
						}
						return true;
					}
					default:
						return false;
				}
			}

			struct FrameData
			{
					float proj[16];
					float view[16];
					float world[16];
					float texMatrix[16];
					float primaryColor[4];
					float texFactor[4];
					float fogColor[4];
					float fogParams[4]; // x start, y end, z density, w mode
					float flags[4];     // x hasColor, y hasTexCoord, z useTexture, w alphaTest
					float alpha[4];     // x alphaFunc, y alphaRef
					float colorOp[4];   // x colorOp, y colorArg1, z colorArg2, w alphaOp
					float alphaOp[4];   // x alphaArg1, y alphaArg2, z colorArg0, w unused
					// Fixed-function lighting, mirroring the GL backend's GL_LIGHT/glMaterial
					// state; light positions and directions are converted to eye space on CPU.
					float lightFlags[4];    // x lighting enabled, y specular enabled
					float globalAmbient[4]; // rgb
					float matAmbient[4];    // rgb
					float matDiffuse[4];    // rgb, a
					float matEmissive[4];   // rgb
					float matSpecular[4];   // rgb
					float matPower[4];      // x shininess
					float lightPos[kRenderMaxLights][4];   // xyz eye space (w 1 positional, 0 directional)
					float lightDir[kRenderMaxLights][4];   // xyz eye-space spot direction, w 1 spot
					float lightDiffuse[kRenderMaxLights][4];
					float lightAmbient[kRenderMaxLights][4];
					float lightSpecular[kRenderMaxLights][4];
					float lightAtten[kRenderMaxLights][4]; // x constant, y linear, z quadratic
					float lightParam[kRenderMaxLights][4]; // x spot cutoff cosine, y spot exponent, z enabled
					float normalMat0[4];    // inverse-transpose modelview, columns
					float normalMat1[4];
					float normalMat2[4];
					// Stage 1 (second texture stage) and per-stage texture
					// coordinate generation, mirroring GLRenderBackend::ApplyState.
					float texMatrix1[16];
					float stage0Params[4];  // x tci mode, y projected, z transform active, w vertex texcoords
					float stage1Params[4];  // x tci mode, y projected, z transform active, w stage 1 bound
					float stage1ColorOp[4]; // x colorOp, y colorArg1, z colorArg2, w alphaOp
					float stage1AlphaOp[4]; // x alphaArg1, y alphaArg2, z vertex texcoords present, w stage1 colorArg0
			};
			static_assert(sizeof(FrameData) == 1568, "FrameData must match the std140 block");
			inline float ClampColorL(float v)
			{
				// NaN must not reach the fixed-function UBO.
				if (!(v > 0.0f)) return 0.0f;
				if (v > 1.0f) return 1.0f;
				return v;
			}

			inline void Normalize3L(float v[3])
			{
				const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
				if (len > 1e-20f)
				{
					v[0] /= len;
					v[1] /= len;
					v[2] /= len;
				}
				else
				{
					v[0] = 0.0f;
					v[1] = 0.0f;
					v[2] = 1.0f;
				}
			}

			// Column-vector convention (m[col * 4 + row]); translation is column 3.
			inline void TransformByView(const float m[16], const float v[3], float w, float out[3])
			{
				out[0] = m[0] * v[0] + m[4] * v[1] + m[8] * v[2] + m[12] * w;
				out[1] = m[1] * v[0] + m[5] * v[1] + m[9] * v[2] + m[13] * w;
				out[2] = m[2] * v[0] + m[6] * v[1] + m[10] * v[2] + m[14] * w;
			}

			// GL transforms a normal by the inverse transpose of the current
			// modelview. The view matrix is orthonormal, so M3^-T == M3.
			inline void TransformNormalByView(const float m[16], const float n[3], float out[3])
			{
				out[0] = m[0] * n[0] + m[4] * n[1] + m[8] * n[2];
				out[1] = m[1] * n[0] + m[5] * n[1] + m[9] * n[2];
				out[2] = m[2] * n[0] + m[6] * n[1] + m[10] * n[2];
			}

			// Inverse transpose of the upper-left 3x3 of (view * world), stored as
			// the three columns of the normal matrix.
			inline void ComputeNormalMatrix(const float view[16], const float world[16], float n0[4], float n1[4],
			                        float n2[4])
			{
				float m[9];
				for (int col = 0; col < 3; ++col)
				{
					for (int row = 0; row < 3; ++row)
					{
						m[col * 3 + row] = view[0 * 4 + row] * world[col * 4 + 0] + view[1 * 4 + row] * world[col * 4 + 1] +
						                   view[2 * 4 + row] * world[col * 4 + 2];
					}
				}
				const float a = m[0], b = m[1], c = m[2]; // column 0
				const float d = m[3], e = m[4], f = m[5]; // column 1
				const float g = m[6], h = m[7], i = m[8]; // column 2
				const float det = a * (e * i - f * h) - d * (b * i - c * h) + g * (b * f - c * e);
				float inv[9]; // inverse of m, same column-major layout
				if (std::fabs(det) > 1e-20f)
				{
					const float k = 1.0f / det;
					inv[0] = (e * i - f * h) * k;
					inv[1] = (c * h - b * i) * k;
					inv[2] = (b * f - c * e) * k;
					inv[3] = (f * g - d * i) * k;
					inv[4] = (a * i - c * g) * k;
					inv[5] = (c * d - a * f) * k;
					inv[6] = (d * h - e * g) * k;
					inv[7] = (b * g - a * h) * k;
					inv[8] = (a * e - b * d) * k;
				}
				else
				{
					inv[0] = inv[4] = inv[8] = 1.0f;
					inv[1] = inv[2] = inv[3] = inv[5] = inv[6] = inv[7] = 0.0f;
				}
				// N = transpose(inv): N[row][col] = inv[col][row]; store N column-wise.
				float cols[9];
				for (int row = 0; row < 3; ++row)
				{
					for (int col = 0; col < 3; ++col)
					{
						cols[col * 3 + row] = inv[row * 3 + col];
					}
				}
				n0[0] = cols[0]; n0[1] = cols[1]; n0[2] = cols[2]; n0[3] = 0.0f;
				n1[0] = cols[3]; n1[1] = cols[4]; n1[2] = cols[5]; n1[3] = 0.0f;
				n2[0] = cols[6]; n2[1] = cols[7]; n2[2] = cols[8]; n2[3] = 0.0f;
			}


			inline VkBlendFactor ToVkBlend(DWORD d3dBlend)
			{
				switch (d3dBlend)
				{
					case D3DBLEND_ZERO:
						return VK_BLEND_FACTOR_ZERO;
					case D3DBLEND_ONE:
						return VK_BLEND_FACTOR_ONE;
					case D3DBLEND_SRCCOLOR:
						return VK_BLEND_FACTOR_SRC_COLOR;
					case D3DBLEND_INVSRCCOLOR:
						return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
					case D3DBLEND_SRCALPHA:
						return VK_BLEND_FACTOR_SRC_ALPHA;
					case D3DBLEND_INVSRCALPHA:
						return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
					case D3DBLEND_DESTALPHA:
						return VK_BLEND_FACTOR_DST_ALPHA;
					case D3DBLEND_INVDESTALPHA:
						return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
					case D3DBLEND_DESTCOLOR:
						return VK_BLEND_FACTOR_DST_COLOR;
					case D3DBLEND_INVDESTCOLOR:
						return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
					default:
						return VK_BLEND_FACTOR_ONE;
				}
			}

			inline VkCompareOp ToVkCompare(DWORD d3dCmp)
			{
				switch (d3dCmp)
				{
					case D3DCMP_NEVER:
						return VK_COMPARE_OP_NEVER;
					case D3DCMP_LESS:
						return VK_COMPARE_OP_LESS;
					case D3DCMP_EQUAL:
						return VK_COMPARE_OP_EQUAL;
					case D3DCMP_LESSEQUAL:
						return VK_COMPARE_OP_LESS_OR_EQUAL;
					case D3DCMP_GREATER:
						return VK_COMPARE_OP_GREATER;
					case D3DCMP_NOTEQUAL:
						return VK_COMPARE_OP_NOT_EQUAL;
					case D3DCMP_GREATEREQUAL:
						return VK_COMPARE_OP_GREATER_OR_EQUAL;
					case D3DCMP_ALWAYS:
						return VK_COMPARE_OP_ALWAYS;
					default:
						return VK_COMPARE_OP_LESS_OR_EQUAL;
				}
			}

			inline VkPrimitiveTopology ToVkTopology(D3DPRIMITIVETYPE pt)
			{
				switch (pt)
				{
					case D3DPT_POINTLIST:
						return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
					case D3DPT_LINELIST:
						return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
					case D3DPT_LINESTRIP:
						return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
					case D3DPT_TRIANGLESTRIP:
						return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
					case D3DPT_TRIANGLEFAN:
						return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
					case D3DPT_TRIANGLELIST:
					default:
						return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
				}
			}

			inline uint32_t AlignUp(uint32_t value, uint32_t alignment)
			{
				return (value + alignment - 1) / alignment * alignment;
			}

			struct PipelineKey
			{
					uint32_t blendEnable;
					uint32_t srcBlend;
					uint32_t dstBlend;
					uint32_t depthEnable;
					uint32_t depthWrite;
					uint32_t depthFunc;
					uint32_t cullMode;
					uint32_t fillMode;     // D3DFILL_SOLID / WIREFRAME / POINT
					uint32_t topology;
					uint32_t hasColor;
					uint32_t hasTexCoord;
					uint32_t hasTexCoord1;
					uint32_t hasNormal;
					uint32_t posRHW;
					uint32_t targetFormat; // 0 = offscreen colour format, 1 = swapchain format
					uint32_t flipWinding;  // 1 when the projection y is mirrored (render-target flip)
					uint32_t alphaWrite;   // 0 when a glow pass masks the destination alpha (GL glColorMask)
					uint32_t colorWriteMask; // D3DRS_COLORWRITEENABLE bits (R=1,G=2,B=4,A=8)
					uint32_t stride;
					uint32_t colorOffset;
					uint32_t texOffset;
					uint32_t texOffset1;
					uint32_t normalOffset;
					uint32_t colorFormat;  // VkFormat of the colour attachment (pipeline compatibility)
					uint32_t hasDepth;     // 1 when the render pass carries a depth attachment

					bool operator<(const PipelineKey& o) const
					{
						return std::tie(blendEnable, srcBlend, dstBlend, depthEnable, depthWrite, depthFunc,
										cullMode, fillMode, topology, hasColor, hasTexCoord, hasTexCoord1, hasNormal, posRHW,
										targetFormat, flipWinding, alphaWrite, colorWriteMask, stride, colorOffset, texOffset,
										texOffset1, normalOffset, colorFormat, hasDepth) <
							   std::tie(o.blendEnable, o.srcBlend, o.dstBlend, o.depthEnable, o.depthWrite,
										o.depthFunc, o.cullMode, o.fillMode, o.topology, o.hasColor, o.hasTexCoord,
										o.hasTexCoord1, o.hasNormal, o.posRHW, o.targetFormat, o.flipWinding,
										o.alphaWrite, o.colorWriteMask, o.stride, o.colorOffset, o.texOffset, o.texOffset1,
										o.normalOffset, o.colorFormat, o.hasDepth);
					}
					};

			struct TextureResource
			{
				VkImage image = VK_NULL_HANDLE;
				VkDeviceMemory memory = VK_NULL_HANDLE;
				VkImageView view = VK_NULL_HANDLE;
				uint32_t width = 0;
				uint32_t height = 0;
				uint32_t mipLevels = 1;
				// A failed upload/allocation is distinct from a never
				// uploaded (storage-less) seam texture, which is the
				// documented no-op target.
				bool failed = false;
				// Bumped every time FinalizeTexture swaps the image view (mip
				// chain recreated); descriptor-set cache keys include it so a
				// cached set never points at a replaced (pending-destroy) view.
				uint32_t viewEpoch = 1;
				bool hasMips = false;
				VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
					// Converted RGBA8 levels kept until FinalizeTexture knows the
					// full mip chain (the image is recreated with mipLevels levels).
					struct Level
					{
							uint32_t level = 0;
							uint32_t width = 0;
							uint32_t height = 0;
							std::vector<uint8_t> rgba;
					};
					std::vector<Level> levels;
			};

			struct DepthResource
			{
					VkImage image = VK_NULL_HANDLE;
					VkDeviceMemory memory = VK_NULL_HANDLE;
					VkImageView view = VK_NULL_HANDLE;
					uint32_t width = 0;
					uint32_t height = 0;
					VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
			};

			enum class ResourceKind : uint32_t
			{
				Texture = 1,
				DepthStencil = 2,
				DepthTexture = 3
			};

			struct ResourceSlot
			{
					ResourceKind kind = ResourceKind::Texture;
					bool used = false;
					uint32_t generation = 0;
					TextureResource texture;
					DepthResource depth;
			};

		} // namespace

		struct VulkanRenderBackend::Impl
		{
				// Intrusive link in the retained-quarantine list.
				// Linking the live owner is allocation-free and non-throwing.
				Impl* retainedNext = nullptr;
				VkInstance instance = VK_NULL_HANDLE;
				VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
				bool debugUtilsEnabled = false;
				VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
				VkDevice device = VK_NULL_HANDLE;
				VkQueue queue = VK_NULL_HANDLE;
				uint32_t queueFamily = 0;
				VkCommandPool commandPool = VK_NULL_HANDLE;
				VkCommandBuffer cmd = VK_NULL_HANDLE;
				bool cmdRecording = false;
				bool renderPassActive = false;
				// Latched after a failed frame/device operation: blocks every
				// further submission until teardown.
				bool frameFailed = false;
				bool deviceReady = false;
				bool deviceFailed = false;
				// Set when a wait result did not prove queue completion and is
				// not DEVICE_LOST: potentially in-flight objects must not
				// be released or reused afterwards.
				bool completionUnproven = false;
				uint64_t oneTimeBuffersFreed = 0;
				uint64_t oneTimeBuffersLeaked = 0;
				// Upload staging activity: copies into the
				// staging buffer, staging creations/replacements, one-time
				// submissions issued.
				uint64_t uploadStagingWrites = 0;
				uint64_t uploadStagingReallocs = 0;
				uint64_t oneTimeSubmits = 0;

				RenderCaps caps{};
				bool capsLoaded = false;

				// Offscreen default target.
				uint32_t targetWidth = 0;
				uint32_t targetHeight = 0;
				uint32_t pendingResizeWidth = 0;
				uint32_t pendingResizeHeight = 0;
				VkImageLayout offscreenColorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				VkImageLayout offscreenDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;

				// Desired render target (D3D render-target state).
				// Noop = intentional storage-less no-op target; Invalid = failed
				// allocation/bind or failed target setup.
				enum class TargetKind : uint32_t { Default = 0, Texture = 1, Noop = 2, Invalid = 3 };
				enum class DepthAttach : uint32_t { None = 0, Default = 1, Resource = 2 };
				TargetKind targetKind = TargetKind::Default;
				uint32_t targetColorId = 0;
				uint32_t targetColorGen = 0;
				// Sticky colour-target failure (failed bind or a refused upload
				// on the bound colour texture): persisted until an explicit
				// successful colour rebind or the next frame.
				bool colorTargetFailed = false;
				DepthAttach targetDepth = DepthAttach::Default;
				uint32_t targetDepthId = 0;
				uint32_t targetDepthGen = 0;

				// Presentation target (optional swapchain attached by the window layer).
				std::vector<std::string> instanceExtensions;
				VkSurfaceKHR surface = VK_NULL_HANDLE;
				VkSwapchainKHR swapchain = VK_NULL_HANDLE;
				VkFormat swapFormat = VK_FORMAT_UNDEFINED;
				VkExtent2D swapExtent{0, 0};
				std::vector<VkImage> swapImages;
				std::vector<VkImageView> swapViews;
				VkImage swapDepthImage = VK_NULL_HANDLE;
				VkDeviceMemory swapDepthMemory = VK_NULL_HANDLE;
				VkImageView swapDepthView = VK_NULL_HANDLE;
				VkImageLayout swapDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				VkSemaphore imageAvailable = VK_NULL_HANDLE;
				VkSemaphore renderFinished = VK_NULL_HANDLE;
				uint32_t swapImageIndex = 0;
				uint32_t swapWidth = 0;
				uint32_t swapHeight = 0;
				bool swapAcquired = false;
				bool presenting = false;
				bool swapchainDirty = false;
				// Resolved current colour target (updated when a render pass begins).
				VkImage curColorImage = VK_NULL_HANDLE;
				VkImageView curColorView = VK_NULL_HANDLE;
				VkFramebuffer curFramebuffer = VK_NULL_HANDLE;
				VkRenderPass curRenderPass = VK_NULL_HANDLE;
				VkImageLayout curColorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				bool curBgra = false;
				bool curOnSwapchain = false;
				bool curHasDepth = false;
				VkFormat curColorFormat = VK_FORMAT_UNDEFINED;
				uint32_t curWidth = 0;
				uint32_t curHeight = 0;
				// Active render pass identity (for target-switch detection and cleanup).
				VkImageView activeColorView = VK_NULL_HANDLE;
				VkImageView activeDepthView = VK_NULL_HANDLE;
				VkRenderPass activeRenderPass = VK_NULL_HANDLE;
				uint32_t activeWidth = 0;
				uint32_t activeHeight = 0;
				bool activeColorIsResource = false;
				bool activeColorIsOffscreen = false;
				uint32_t activeColorId = 0;
				uint32_t activeColorGen = 0;
				bool activeDepthIsResource = false;
				bool activeDepthSampleable = false;
				bool activeDepthIsOffscreen = false;
				bool activeDepthIsSwap = false;
				uint32_t activeDepthId = 0;
				uint32_t activeDepthGen = 0;
				VkFormat colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
				VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;
				VkImage colorImage = VK_NULL_HANDLE;
				VkDeviceMemory colorMemory = VK_NULL_HANDLE;
				VkImageView colorView = VK_NULL_HANDLE;
				VkImage depthImage = VK_NULL_HANDLE;
				VkDeviceMemory depthMemory = VK_NULL_HANDLE;
				VkImageView depthView = VK_NULL_HANDLE;

				// Render pass / framebuffer caches keyed on attachment identity and
				// dimensions (two differently sized targets alternate per frame).
				struct FramebufferKey
				{
						uint32_t colorFormat = 0;
						uint32_t depthFormat = 0;
						VkImageView colorView = VK_NULL_HANDLE;
						VkImageView depthView = VK_NULL_HANDLE;
						uint32_t width = 0;
						uint32_t height = 0;
						bool operator<(const FramebufferKey& o) const
						{
							return std::tie(colorFormat, depthFormat, colorView, depthView, width, height) <
								   std::tie(o.colorFormat, o.depthFormat, o.colorView, o.depthView, o.width, o.height);
						}
				};
				std::map<std::pair<uint32_t, uint32_t>, VkRenderPass> renderPasses;
				std::map<FramebufferKey, VkFramebuffer> framebuffers;
				std::vector<VkFramebuffer> pendingFramebuffers;

				// Readback staging.
				VkBuffer stagingBuffer = VK_NULL_HANDLE;
				VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
				VkDeviceSize stagingSize = 0;
				void* stagingMapped = nullptr;

				// Upload staging.
				VkBuffer uploadBuffer = VK_NULL_HANDLE;
				VkDeviceMemory uploadMemory = VK_NULL_HANDLE;
				VkDeviceSize uploadSize = 0;
				void* uploadMapped = nullptr;

				// Pipelines and descriptors.
				VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
				// Set 1 holds the stage 1 texture only, so the two texture
				// dimensions do not multiply the descriptor set cache.
				VkDescriptorSetLayout setLayout1 = VK_NULL_HANDLE;
				VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
				VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
				uint32_t descriptorPoolSetBudget = 1024;
				uint32_t poolSetsUsed = 0;
				// Pools retired after a set-allocation failure or by the budget
				// accounting: kept alive until the recorded frame is
				// submitted and the queue is idle, then destroyed in
				// FlushPendingDestroy.
				std::vector<VkDescriptorPool> pendingPools;
				// Descriptor pool accounting: every created and destroyed
				// pool is counted so a frame path that fails to flush retired
				// pools is observable in the log. OPENMT2_VK_DESC_POOL_ACCOUNT=1
				// prints the counters; OPENMT2_VK_DESC_POOL_MAX_LIVE=<n> is the
				// fault hook: creating a pool while more than <n> retired pools
				// are still live is refused, reproducing resource exhaustion on
				// a driver (lavapipe) that does not enforce pool limits.
				uint32_t descPoolsCreated = 0;
				uint32_t descPoolsDestroyed = 0;
				bool mipTargetWarned = false;
				std::map<PipelineKey, VkPipeline> pipelines;
				std::map<uint64_t, VkSampler> samplers;
				// Descriptor sets keyed on (slot, slot generation, view epoch,
				// sampler key): the sampler cache key encodes every sampler state
				// bit and the view epoch invalidates sets when a mip chain swap
				// replaces the image view.
				std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint64_t>, VkDescriptorSet> textureSets;
				std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint64_t>, VkDescriptorSet> textureSets1;
				bool customBorderSupported = false;
				bool mirrorClampSupported = false;
				bool mirrorClampWarned = false;
				// VkPhysicalDeviceFeatures::fillModeNonSolid: polygon mode LINE/POINT.
				bool fillModeNonSolid = false;
				bool fillModeWarned = false;
				VkShaderModule vertModule = VK_NULL_HANDLE;
				VkShaderModule fragModule = VK_NULL_HANDLE;

				// Depth-of-field post-process resources.
				VkDescriptorSetLayout dofSetLayout = VK_NULL_HANDLE;
				VkPipelineLayout dofPipelineLayout = VK_NULL_HANDLE;
				VkShaderModule dofVertModule = VK_NULL_HANDLE;
				VkShaderModule dofFragModule = VK_NULL_HANDLE;
				std::map<std::pair<uint32_t, uint32_t>, VkPipeline> dofPipelines;
				std::map<std::tuple<uint64_t, uint64_t, uint32_t>, VkDescriptorSet> dofSets;

				// Dynamic buffers.
				VkBuffer ubo = VK_NULL_HANDLE;
				VkDeviceMemory uboMemory = VK_NULL_HANDLE;
				void* uboMapped = nullptr;
				uint32_t uboStride = 0;
				uint32_t uboUsed = 0;
				uint32_t uboSlots = kMaxUboSlots;
				VkBuffer vbo = VK_NULL_HANDLE;
				VkDeviceMemory vboMemory = VK_NULL_HANDLE;
				void* vboMapped = nullptr;
				uint32_t vboUsed = 0;
				uint32_t vboCapacity = kVboBytes;

				// Per-frame ring buffers that were replaced by growth: kept alive
				// until the recorded command buffer has been submitted and waited
				// (FlushPendingDestroy).
				struct PendingBuffer
				{
						VkBuffer buffer = VK_NULL_HANDLE;
						VkDeviceMemory memory = VK_NULL_HANDLE;
				};
				std::vector<PendingBuffer> pendingBuffers;

				// Dummy white texture for untextured draws.
				ResourceSlot dummyTexture;
				uint32_t dummySlotIndex = 0;

				// Resources.
				std::vector<ResourceSlot> resources;

				// Viewport.
				int32_t vpX = 0;
				int32_t vpY = 0;
				uint32_t vpW = 0;
				uint32_t vpH = 0;

				// State captured by ApplyState for the next Draw.
				RenderState pendingState{};
				bool hasPendingState = false;

				uint32_t FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties) const
				{
					VkPhysicalDeviceMemoryProperties memProps;
					vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
					for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
					{
						if ((typeBits & (1u << i)) &&
							(memProps.memoryTypes[i].propertyFlags & properties) == properties)
							return i;
					}
					return UINT32_MAX;
				}

				bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer& buffer,
								  VkDeviceMemory& memory, void** mapped)
				{
					VkBufferCreateInfo info{};
					info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
					info.size = size;
					info.usage = usage;
					info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
					if (vkCreateBuffer(device, &info, nullptr, &buffer) != VK_SUCCESS)
					{
						buffer = VK_NULL_HANDLE;
						return false;
					}
					VkMemoryRequirements req{};
					vkGetBufferMemoryRequirements(device, buffer, &req);
					VkMemoryAllocateInfo alloc{};
					alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
					alloc.allocationSize = req.size;
					alloc.memoryTypeIndex = FindMemoryType(req.memoryTypeBits,
														   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
					if (alloc.memoryTypeIndex == UINT32_MAX ||
						vkAllocateMemory(device, &alloc, nullptr, &memory) != VK_SUCCESS)
					{
						// No half-created buffer may escape on failure.
						vkDestroyBuffer(device, buffer, nullptr);
						buffer = VK_NULL_HANDLE;
						memory = VK_NULL_HANDLE;
						return false;
					}
					if (vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS)
					{
						vkFreeMemory(device, memory, nullptr);
						vkDestroyBuffer(device, buffer, nullptr);
						buffer = VK_NULL_HANDLE;
						memory = VK_NULL_HANDLE;
						return false;
					}
					if (mapped && vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, mapped) != VK_SUCCESS)
					{
						vkFreeMemory(device, memory, nullptr);
						vkDestroyBuffer(device, buffer, nullptr);
						buffer = VK_NULL_HANDLE;
						memory = VK_NULL_HANDLE;
						return false;
					}
					return true;
				}

				bool CreateImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
								 VkImageAspectFlags aspect, VkImage& image, VkDeviceMemory& memory,
								 VkImageView& view, uint32_t mipLevels = 1)
				{
					image = VK_NULL_HANDLE;
					memory = VK_NULL_HANDLE;
					view = VK_NULL_HANDLE;
					if (width == 0 || height == 0) return false;
					VkImageCreateInfo info{};
					info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
					info.imageType = VK_IMAGE_TYPE_2D;
					info.format = format;
					info.extent = {width, height, 1};
					info.mipLevels = mipLevels;
					info.arrayLayers = 1;
					info.samples = VK_SAMPLE_COUNT_1_BIT;
					info.tiling = VK_IMAGE_TILING_OPTIMAL;
					info.usage = usage;
					info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
					info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					if (vkCreateImage(device, &info, nullptr, &image) != VK_SUCCESS)
					{
						image = VK_NULL_HANDLE;
						return false;
					}
					VkMemoryRequirements req{};
					vkGetImageMemoryRequirements(device, image, &req);
					VkMemoryAllocateInfo alloc{};
					alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
					alloc.allocationSize = req.size;
					alloc.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
					if (alloc.memoryTypeIndex == UINT32_MAX ||
						vkAllocateMemory(device, &alloc, nullptr, &memory) != VK_SUCCESS)
					{
						vkDestroyImage(device, image, nullptr);
						image = VK_NULL_HANDLE;
						memory = VK_NULL_HANDLE;
						return false;
					}
					if (vkBindImageMemory(device, image, memory, 0) != VK_SUCCESS)
					{
						vkFreeMemory(device, memory, nullptr);
						vkDestroyImage(device, image, nullptr);
						image = VK_NULL_HANDLE;
						memory = VK_NULL_HANDLE;
						return false;
					}
					VkImageViewCreateInfo viewInfo{};
					viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
					viewInfo.image = image;
					viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
					viewInfo.format = format;
					viewInfo.subresourceRange.aspectMask = aspect;
					viewInfo.subresourceRange.levelCount = mipLevels;
					viewInfo.subresourceRange.layerCount = 1;
					if (vkCreateImageView(device, &viewInfo, nullptr, &view) != VK_SUCCESS)
					{
						vkFreeMemory(device, memory, nullptr);
						vkDestroyImage(device, image, nullptr);
						image = VK_NULL_HANDLE;
						memory = VK_NULL_HANDLE;
						view = VK_NULL_HANDLE;
						return false;
					}
					return true;
				}

				void CmdTransition(VkCommandBuffer commandBuffer, VkImage image, VkImageAspectFlags aspect,
								   VkImageLayout oldLayout, VkImageLayout newLayout, VkAccessFlags srcAccess,
								   VkAccessFlags dstAccess, VkPipelineStageFlags srcStage,
								   VkPipelineStageFlags dstStage, uint32_t levelCount = 1)
				{
					VkImageMemoryBarrier barrier{};
					barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
					barrier.oldLayout = oldLayout;
					barrier.newLayout = newLayout;
					barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					barrier.image = image;
					barrier.subresourceRange.aspectMask = aspect;
					barrier.subresourceRange.levelCount = levelCount;
					barrier.subresourceRange.layerCount = 1;
					barrier.srcAccessMask = srcAccess;
					barrier.dstAccessMask = dstAccess;
					vkCmdPipelineBarrier(commandBuffer, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
				}

				bool SubmitOneTime(const std::function<void(VkCommandBuffer)>& record,
								   bool uploadWork = false)
				{
					// Terminal latch: never allocate or submit anything
					// while completion is unproven or the frame failed.
					if (TerminalLatched("SubmitOneTime"))
						return false;
					VkCommandBufferAllocateInfo alloc{};
					alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
					alloc.commandPool = commandPool;
					alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
					alloc.commandBufferCount = 1;
					VkCommandBuffer oneTime = VK_NULL_HANDLE;
					if (vkAllocateCommandBuffers(device, &alloc, &oneTime) != VK_SUCCESS)
						return false;
					VkCommandBufferBeginInfo begin{};
					begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
					begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
					if (vkBeginCommandBuffer(oneTime, &begin) != VK_SUCCESS)
					{
						vkFreeCommandBuffers(device, commandPool, 1, &oneTime);
						return false;
					}
					record(oneTime);
					if (vkEndCommandBuffer(oneTime) != VK_SUCCESS)
					{
						vkFreeCommandBuffers(device, commandPool, 1, &oneTime);
						return false;
					}
					VkSubmitInfo submit{};
					submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					submit.commandBufferCount = 1;
					submit.pCommandBuffers = &oneTime;
					++oneTimeSubmits;
					const VkResult result = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
					VkResult waitResult = VK_SUCCESS;
					if (result == VK_SUCCESS)
						waitResult = vkQueueWaitIdle(queue);
					if (result == VK_SUCCESS && waitResult == VK_SUCCESS &&
						((uploadWork && VkFault("upload_wait")) ||
						 (!uploadWork && VkFault("onetime_wait"))))
					{
						std::fprintf(stderr, "[VK] one-time submission wait failed (fault injected)\n");
						waitResult = VK_ERROR_OUT_OF_HOST_MEMORY;
					}
					// VK_ERROR_DEVICE_LOST is completion-equivalent: no work
					// remains in flight. Any other wait failure does NOT prove
					// completion.
					const bool completionProven = result != VK_SUCCESS ||
						waitResult == VK_SUCCESS || waitResult == VK_ERROR_DEVICE_LOST;
					if (!completionProven)
					{
						// The submitted command buffer may still be in flight:
						// releasing or reusing it would touch an in-flight
						// object. Terminal policy: leave it live and latch the
						// frame so nothing else is submitted.
						completionUnproven = true;
						frameFailed = true;
						++oneTimeBuffersLeaked;
						std::fprintf(stderr, "[VK] one-time submission failed (submit=%d wait=%d): "
									 "command buffer left in flight\n",
									 (int)result, (int)waitResult);
						return false;
					}
					vkFreeCommandBuffers(device, commandPool, 1, &oneTime);
					++oneTimeBuffersFreed;
					if (result != VK_SUCCESS || waitResult != VK_SUCCESS)
					{
						frameFailed = true;
						std::fprintf(stderr, "[VK] one-time submission failed (submit=%d wait=%d)\n",
									 (int)result, (int)waitResult);
						return false;
					}
					return true;
				}

				// Descriptor pool factory. The budget is 1,024 sets (one dynamic
				// uniform buffer and up to two image descriptors each): the
				// fixed 1,024 UBO / 2,048 image pool of the first revision.
				// Allocations past the budget recycle the pool
				// (RecycleDescriptorPool below). The test hook
				// OPENMT2_VK_DESC_POOL_SETS shrinks the budget so the churn
				// CTest can force recycles quickly.
				uint32_t DescriptorPoolSetBudget() const
				{
					const char* override = std::getenv("OPENMT2_VK_DESC_POOL_SETS");
					if (override && override[0])
					{
						const long value = std::strtol(override, nullptr, 10);
						if (value >= 4 && value <= 1024)
							return (uint32_t)value;
					}
					return 1024;
				}

				bool DescPoolAccountEnabled() const
				{
					const char* env = std::getenv("OPENMT2_VK_DESC_POOL_ACCOUNT");
					return env && env[0] && env[0] != '0';
				}

				long DescPoolMaxLive() const
				{
					const char* env = std::getenv("OPENMT2_VK_DESC_POOL_MAX_LIVE");
					if (!env || !env[0]) return 0;
					const long value = std::strtol(env, nullptr, 10);
					return value > 0 ? value : 0;
				}

				void LogDescPoolAccount(const char* event) const
				{
					if (!DescPoolAccountEnabled()) return;
					const size_t live = pendingPools.size() + (descriptorPool ? 1u : 0u);
					std::fprintf(stderr,
								 "[VK] desc pool %s: created=%u destroyed=%u live=%zu\n",
								 event, descPoolsCreated, descPoolsDestroyed, live);
				}

				VkDescriptorPool CreateDescriptorPool()
				{
					const uint32_t budget = DescriptorPoolSetBudget();
					VkDescriptorPoolSize poolSizes[2]{};
					poolSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
					poolSizes[0].descriptorCount = budget;
					poolSizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					poolSizes[1].descriptorCount = budget * 2;
					VkDescriptorPoolCreateInfo info{};
					info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
					info.maxSets = budget;
					info.poolSizeCount = 2;
					info.pPoolSizes = poolSizes;
					VkDescriptorPool pool = VK_NULL_HANDLE;
					if (vkCreateDescriptorPool(device, &info, nullptr, &pool) != VK_SUCCESS)
						return VK_NULL_HANDLE;
					++descPoolsCreated;
					descriptorPoolSetBudget = budget;
					poolSetsUsed = 0;
					LogDescPoolAccount("create");
					return pool;
				}

				// Descriptor sets are cached per (slot, generation, view epoch,
				// sampler key, uniform buffer generation). Every churned texture
				// generation, view replacement, DOF pair or uniform ring growth
				// adds a set to the fixed-size pool, so the pool would eventually
				// run out for good. When the budget is reached (or the driver
				// rejects an allocation) the current pool is retired (destroyed
				// with its sets once the recorded frame has been submitted and
				// the queue is idle), the caches are dropped and a fresh pool is
				// created: allocations stay bounded by the live cache plus one
				// frame of churn.
				void RecycleDescriptorPool()
				{
					if (descriptorPool)
					{
						pendingPools.push_back(descriptorPool);
						descriptorPool = VK_NULL_HANDLE;
					}
					textureSets.clear();
					textureSets1.clear();
					dofSets.clear();
					// Fault injection: refuse a new pool while too many retired
					// pools are still alive. A bounded one-frame retirement keeps
					// pendingPools <= 1, so the hook only trips when retired pools
					// pile up across frames.
					const long maxLive = DescPoolMaxLive();
					if (maxLive > 0 && (long)pendingPools.size() > maxLive)
					{
						std::fprintf(stderr,
									 "[VK] descriptor pool creation refused: %zu retired pools live (OPENMT2_VK_DESC_POOL_MAX_LIVE=%ld)\n",
									 pendingPools.size(), maxLive);
						LogDescPoolAccount("refuse");
						return;
					}
					descriptorPool = CreateDescriptorPool();
				}

				VkDescriptorSet AllocateDescriptorSet(VkDescriptorSetLayout layout)
				{
					if (!layout) return VK_NULL_HANDLE;
					// The budget is enforced here rather than relying on the
					// driver to fail an over-budget allocation (lavapipe does
					// not enforce descriptor pool limits).
					if (!descriptorPool || poolSetsUsed >= descriptorPoolSetBudget)
						RecycleDescriptorPool();
					if (!descriptorPool) return VK_NULL_HANDLE;
					VkDescriptorSet set = VK_NULL_HANDLE;
					VkDescriptorSetAllocateInfo alloc{};
					alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
					alloc.descriptorPool = descriptorPool;
					alloc.descriptorSetCount = 1;
					alloc.pSetLayouts = &layout;
					if (vkAllocateDescriptorSets(device, &alloc, &set) == VK_SUCCESS)
					{
						++poolSetsUsed;
						return set;
					}
					// Pool exhausted or fragmented by the driver: retire it and
					// retry once on a fresh pool.
					RecycleDescriptorPool();
					if (!descriptorPool) return VK_NULL_HANDLE;
					alloc.descriptorPool = descriptorPool;
					if (vkAllocateDescriptorSets(device, &alloc, &set) != VK_SUCCESS)
						return VK_NULL_HANDLE;
					++poolSetsUsed;
					return set;
				}

				// Per-frame rings grow instead of dropping draws when a frame
				// exceeds the initial 8192 uniform slots / 64 MiB vertex ring
				// The replaced buffer stays alive in pendingBuffers until
				// the recorded command buffer is submitted and the queue is idle.
				bool GrowUbo()
				{
					const uint32_t newSlots = uboSlots < (1u << 22) ? uboSlots * 2 : uboSlots + (1u << 20);
					VkBuffer buffer = VK_NULL_HANDLE;
					VkDeviceMemory memory = VK_NULL_HANDLE;
					void* mapped = nullptr;
					if (!CreateBuffer((VkDeviceSize)uboStride * newSlots, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
									  buffer, memory, &mapped))
					{
						std::fprintf(stderr, "[VK] failed to grow the uniform ring to %u slots\n", newSlots);
						return false;
					}
					pendingBuffers.push_back({ubo, uboMemory});
					std::fprintf(stderr, "[VK] uniform ring grown: %u -> %u slots\n", uboSlots, newSlots);
					ubo = buffer;
					uboMemory = memory;
					uboMapped = mapped;
					uboSlots = newSlots;
					// Cached set-0 descriptors embed the old uniform buffer: drop
					// them so later draws allocate sets bound to the new buffer.
					textureSets.clear();
					return true;
				}

				bool GrowVbo(uint32_t neededBytes)
				{
					uint32_t newCapacity = vboCapacity ? vboCapacity : kVboBytes;
					while (newCapacity < neededBytes)
						newCapacity *= 2;
					VkBuffer buffer = VK_NULL_HANDLE;
					VkDeviceMemory memory = VK_NULL_HANDLE;
					void* mapped = nullptr;
					if (!CreateBuffer(newCapacity, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
									  buffer, memory, &mapped))
					{
						std::fprintf(stderr, "[VK] failed to grow the vertex ring to %u bytes\n", newCapacity);
						return false;
					}
					pendingBuffers.push_back({vbo, vboMemory});
					std::fprintf(stderr, "[VK] vertex ring grown: %u -> %u bytes\n", vboCapacity, newCapacity);
					vbo = buffer;
					vboMemory = memory;
					vboMapped = mapped;
					vboCapacity = newCapacity;
					vboUsed = 0;
					return true;
				}

				void DestroyOffscreen()
				{
					if (colorView) { DropFramebuffersForView(colorView); vkDestroyImageView(device, colorView, nullptr); colorView = VK_NULL_HANDLE; }
					if (colorImage) { vkDestroyImage(device, colorImage, nullptr); colorImage = VK_NULL_HANDLE; }
					if (colorMemory) { vkFreeMemory(device, colorMemory, nullptr); colorMemory = VK_NULL_HANDLE; }
					if (depthView) { DropFramebuffersForView(depthView); vkDestroyImageView(device, depthView, nullptr); depthView = VK_NULL_HANDLE; }
					if (depthImage) { vkDestroyImage(device, depthImage, nullptr); depthImage = VK_NULL_HANDLE; }
					if (depthMemory) { vkFreeMemory(device, depthMemory, nullptr); depthMemory = VK_NULL_HANDLE; }
					targetWidth = 0;
					targetHeight = 0;
					offscreenColorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					offscreenDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				}

				void DropFramebuffersForView(VkImageView view)
				{
					if (!view) return;
					for (auto it = framebuffers.begin(); it != framebuffers.end();)
					{
						if (it->first.colorView == view || it->first.depthView == view)
						{
							if (cmdRecording)
								pendingFramebuffers.push_back(it->second);
							else
								vkDestroyFramebuffer(device, it->second, nullptr);
							it = framebuffers.erase(it);
						}
						else
							++it;
					}
				}

				VkRenderPass GetRenderPass(VkFormat colorFormat, VkFormat format)
				{
					const std::pair<uint32_t, uint32_t> key{(uint32_t)colorFormat, (uint32_t)format};
					auto it = renderPasses.find(key);
					if (it != renderPasses.end()) return it->second;

					const bool hasDepth = format != VK_FORMAT_UNDEFINED;
					VkAttachmentDescription attachments[2]{};
					attachments[0].format = colorFormat;
					attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
					attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
					attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
					attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
					attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
					attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
					attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
					if (hasDepth)
					{
						attachments[1].format = format;
						attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
						attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
						attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
						attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
						attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
						attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
						attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
					}

					VkAttachmentReference colorRef{};
					colorRef.attachment = 0;
					colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
					VkAttachmentReference depthRef{};
					depthRef.attachment = 1;
					depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

					VkSubpassDescription subpass{};
					subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
					subpass.colorAttachmentCount = 1;
					subpass.pColorAttachments = &colorRef;
					subpass.pDepthStencilAttachment = hasDepth ? &depthRef : nullptr;

					VkSubpassDependency dependency{};
					dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
					dependency.dstSubpass = 0;
					dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
											  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
											  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
					dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
											  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
											  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
					// The render pass loads its attachments (LOAD/STORE), so the
					// incoming dependency must cover the writes the previous
					// pass (or a clear/draw) made to them: srcAccessMask = 0
					// left the load unordered against those writes when a pass
					// was reopened on the same layout.
					dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
											   (hasDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
															VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT)
														 : 0);
					dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
											   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
											   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
											   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

					VkRenderPassCreateInfo rpInfo{};
					rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
					rpInfo.attachmentCount = hasDepth ? 2u : 1u;
					rpInfo.pAttachments = attachments;
					rpInfo.subpassCount = 1;
					rpInfo.pSubpasses = &subpass;
					rpInfo.dependencyCount = 1;
					rpInfo.pDependencies = &dependency;
					VkRenderPass pass = VK_NULL_HANDLE;
					if (vkCreateRenderPass(device, &rpInfo, nullptr, &pass) != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] failed to create the render pass\n");
						return VK_NULL_HANDLE;
					}
					renderPasses[key] = pass;
					return pass;
				}

				VkFramebuffer GetFramebuffer(VkFormat colorFormat, VkFormat format, VkImageView colorView,
											 VkImageView depthView, uint32_t width, uint32_t height)
				{
					FramebufferKey key{};
					key.colorFormat = (uint32_t)colorFormat;
					key.depthFormat = (uint32_t)format;
					key.colorView = colorView;
					key.depthView = depthView;
					key.width = width;
					key.height = height;
					auto it = framebuffers.find(key);
					if (it != framebuffers.end()) return it->second;
					VkRenderPass pass = GetRenderPass(colorFormat, format);
					if (!pass) return VK_NULL_HANDLE;
					VkImageView views[2] = {colorView, depthView};
					VkFramebufferCreateInfo fbInfo{};
					fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
					fbInfo.renderPass = pass;
					fbInfo.attachmentCount = depthView ? 2u : 1u;
					fbInfo.pAttachments = views;
					fbInfo.width = width;
					fbInfo.height = height;
					fbInfo.layers = 1;
					VkFramebuffer fb = VK_NULL_HANDLE;
					if (vkCreateFramebuffer(device, &fbInfo, nullptr, &fb) != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] failed to create the framebuffer\n");
						return VK_NULL_HANDLE;
					}
					framebuffers[key] = fb;
					return fb;
				}

				static VkPipelineStageFlags StageForLayout(VkImageLayout layout)
				{
					switch (layout)
					{
						case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
							return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
						case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
							return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
								   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
						case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
							return VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
						case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
						case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
							return VK_PIPELINE_STAGE_TRANSFER_BIT;
						case VK_IMAGE_LAYOUT_UNDEFINED:
							return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
						case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
							return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
						default:
							return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
					}
				}

				static VkAccessFlags AccessForLayout(VkImageLayout layout)
				{
					switch (layout)
					{
						case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
							return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
						case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
							return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
								   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
						case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
							return VK_ACCESS_SHADER_READ_BIT;
						case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
							return VK_ACCESS_TRANSFER_READ_BIT;
						case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
							return VK_ACCESS_TRANSFER_WRITE_BIT;
						case VK_IMAGE_LAYOUT_UNDEFINED:
							return 0;
						default:
							return VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
					}
				}

				void CmdTransitionTracked(VkImage image, VkImageAspectFlags aspect, VkImageLayout& tracked,
										  VkImageLayout newLayout, uint32_t levels = 1)
				{
					if (tracked == newLayout)
					{
						// Same layout: no transition is needed, but the
						// consuming stage still needs an execution and memory
						// dependency on the writes made in this layout (a
						// default-target clear or draw followed by a DOF reopen
						// used to skip any barrier here).
						if (cmdRecording && newLayout != VK_IMAGE_LAYOUT_UNDEFINED)
						{
							const VkPipelineStageFlags stage = StageForLayout(newLayout);
							const VkAccessFlags access = AccessForLayout(newLayout);
							CmdTransition(cmd, image, aspect, newLayout, newLayout, access, access, stage,
										  stage, levels);
						}
						return;
					}
					if (!cmdRecording)
					{
						tracked = newLayout;
						return;
					}
					const VkImageLayout oldLayout = tracked;
					VkPipelineStageFlags srcStage = StageForLayout(oldLayout);
					VkPipelineStageFlags dstStage = StageForLayout(newLayout);
					VkAccessFlags srcAccess = AccessForLayout(oldLayout);
					VkAccessFlags dstAccess = AccessForLayout(newLayout);
					if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
					{
						srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
						srcAccess = 0;
					}
					if (newLayout == VK_IMAGE_LAYOUT_UNDEFINED)
					{
						dstStage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
						dstAccess = 0;
					}
					CmdTransition(cmd, image, aspect, oldLayout, newLayout, srcAccess, dstAccess,
								  srcStage, dstStage, levels);
					tracked = newLayout;
				}

				ResourceSlot* LookupById(uint32_t id, uint32_t generation, ResourceKind kind)
				{
					RenderHandle handle{id, generation};
					return Lookup(handle, kind);
				}

				ResourceSlot* LookupAnyDepth(uint32_t id, uint32_t generation)
				{
					ResourceSlot* slot = LookupById(id, generation, ResourceKind::DepthStencil);
					if (!slot) slot = LookupById(id, generation, ResourceKind::DepthTexture);
					return slot;
				}

				struct ResolvedTarget
				{
						bool valid = false;
						bool incomplete = false;
						bool invalid = false;
						bool swap = false;
						VkImage colorImage = VK_NULL_HANDLE;
						VkImageView colorView = VK_NULL_HANDLE;
						VkFormat colorFormat = VK_FORMAT_UNDEFINED;
						VkImage depthImage = VK_NULL_HANDLE;
						VkImageView depthView = VK_NULL_HANDLE;
						bool depthSampleable = false;
						bool colorIsResource = false;
						bool colorIsOffscreen = false;
						uint32_t colorId = 0;
						uint32_t colorGen = 0;
						bool depthIsResource = false;
						bool depthIsOffscreen = false;
						bool depthIsSwap = false;
						uint32_t depthId = 0;
						uint32_t depthGen = 0;
						uint32_t width = 0;
						uint32_t height = 0;
						bool bgra = false;
				};

				bool ResolveTarget(ResolvedTarget& t)
				{
					t = ResolvedTarget{};
				if (targetKind == TargetKind::Noop)
				{
					if (targetColorId)
					{
						ResourceSlot* slot = LookupById(targetColorId, targetColorGen, ResourceKind::Texture);
						if (!slot)
						{
							// The bound storage-less resource was destroyed:
							// restore the default target (mirrors Texture).
							targetKind = TargetKind::Default;
							targetDepth = DepthAttach::Default;
							colorTargetFailed = false;
						}
						else if (colorTargetFailed || slot->texture.failed)
						{
							// Upload/allocation failed after the bind: an
							// invalid target, not the storage-less no-op.
							t.valid = true;
							t.invalid = true;
							return true;
						}
						else
						{
							t.valid = true;
							t.incomplete = true;
							return true;
						}
					}
					else
					{
						t.valid = true;
						t.incomplete = true;
						return true;
					}
				}
					if (targetKind == TargetKind::Invalid)
					{
						t.valid = true;
						t.invalid = true;
						return true;
					}
					if (targetKind == TargetKind::Texture)
					{
						ResourceSlot* slot = LookupById(targetColorId, targetColorGen, ResourceKind::Texture);
						if (!slot)
						{
							// The bound colour resource was destroyed: restore the default target.
							targetKind = TargetKind::Default;
							targetDepth = DepthAttach::Default;
							colorTargetFailed = false;
						}
						else if (colorTargetFailed || slot->texture.failed)
						{
							// Invalid colour target, whether the failure was at
							// bind time or on a later refused upload while the
							// old image still exists.
							t.valid = true;
							t.invalid = true;
							return true;
						}
						else if (!slot->texture.image || !slot->texture.view ||
								 slot->texture.width == 0 || slot->texture.height == 0)
						{
							t.valid = true;
							t.incomplete = true;
							return true;
						}
						else if (slot->texture.mipLevels > 1)
						{
							// The sampled view of a mip-chained texture covers
							// every level, and a framebuffer attachment view
							// must have levelCount 1: a mip-chained texture is
							// not a valid colour target (documented exception)
							// This is a real setup failure, not the
							// storage-less no-op.
							if (!mipTargetWarned)
							{
								mipTargetWarned = true;
								std::fprintf(stderr,
											 "[VK] mip-chained texture bound as a render target; "
											 "draws and clears against it are rejected\n");
							}
							t.valid = true;
							t.invalid = true;
							return true;
						}
						else
						{
							t.valid = true;
							t.colorImage = slot->texture.image;
							t.colorView = slot->texture.view;
							t.colorFormat = colorFormat;
							t.width = slot->texture.width;
							t.height = slot->texture.height;
							t.colorIsResource = true;
							t.colorId = targetColorId;
							t.colorGen = targetColorGen;
							if (targetDepth == DepthAttach::Resource)
							{
								ResourceSlot* d = LookupAnyDepth(targetDepthId, targetDepthGen);
								if (d && d->depth.image && d->depth.view)
								{
									if (d->depth.width != t.width || d->depth.height != t.height)
									{
										t.invalid = true;
										return true;
									}
									t.depthImage = d->depth.image;
									t.depthView = d->depth.view;
									t.depthSampleable = d->kind == ResourceKind::DepthTexture;
									t.depthIsResource = true;
									t.depthId = targetDepthId;
									t.depthGen = targetDepthGen;
								}
							}
							return true;
						}
					}
					if (presenting && swapchain && swapImageIndex < swapViews.size())
					{
						t.valid = true;
						t.swap = true;
						t.colorImage = swapImages[swapImageIndex];
						t.colorView = swapViews[swapImageIndex];
						t.colorFormat = swapFormat;
						t.width = swapExtent.width;
						t.height = swapExtent.height;
						t.bgra = swapFormat == VK_FORMAT_B8G8R8A8_UNORM || swapFormat == VK_FORMAT_B8G8R8A8_SRGB;
						if (targetDepth == DepthAttach::Resource)
						{
							ResourceSlot* d = LookupAnyDepth(targetDepthId, targetDepthGen);
							if (d && d->depth.image && d->depth.view)
							{
								if (d->depth.width != t.width || d->depth.height != t.height)
								{
									t.invalid = true;
									return true;
								}
								t.depthImage = d->depth.image;
								t.depthView = d->depth.view;
								t.depthSampleable = d->kind == ResourceKind::DepthTexture;
								t.depthIsResource = true;
								t.depthId = targetDepthId;
								t.depthGen = targetDepthGen;
							}
							else if (swapDepthView)
							{
								t.depthImage = swapDepthImage;
								t.depthView = swapDepthView;
								t.depthIsSwap = true;
							}
						}
						else if (swapDepthView)
						{
							t.depthImage = swapDepthImage;
							t.depthView = swapDepthView;
							t.depthIsSwap = true;
						}
						return true;
					}
					if (colorImage && colorView && targetWidth > 0 && targetHeight > 0)
					{
						t.valid = true;
						t.colorImage = colorImage;
						t.colorView = colorView;
						t.colorFormat = colorFormat;
						t.width = targetWidth;
						t.height = targetHeight;
						t.colorIsOffscreen = true;
						if (targetDepth == DepthAttach::Resource)
						{
							ResourceSlot* d = LookupAnyDepth(targetDepthId, targetDepthGen);
							if (d && d->depth.image && d->depth.view)
							{
								if (d->depth.width != t.width || d->depth.height != t.height)
								{
									t.invalid = true;
									return true;
								}
								t.depthImage = d->depth.image;
								t.depthView = d->depth.view;
								t.depthSampleable = d->kind == ResourceKind::DepthTexture;
								t.depthIsResource = true;
								t.depthId = targetDepthId;
								t.depthGen = targetDepthGen;
							}
							else if (depthView)
							{
								t.depthImage = depthImage;
								t.depthView = depthView;
								t.depthIsOffscreen = true;
							}
						}
						else if (depthView)
						{
							t.depthImage = depthImage;
							t.depthView = depthView;
							t.depthIsOffscreen = true;
						}
						return true;
					}
					return false;
				}

				bool EnsureOffscreen(uint32_t width, uint32_t height)
				{
					if (width == 0 || height == 0) return false;
					if (targetWidth == width && targetHeight == height && colorImage) return true;
					if (renderPassActive || cmdRecording) return false;

					DestroyOffscreen();

					const VkImageUsageFlags colorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
														 VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
														 VK_IMAGE_USAGE_TRANSFER_DST_BIT |
														 VK_IMAGE_USAGE_SAMPLED_BIT;
					if (!CreateImage(width, height, colorFormat, colorUsage, VK_IMAGE_ASPECT_COLOR_BIT,
									 colorImage, colorMemory, colorView))
					{
						std::fprintf(stderr, "[VK] failed to create the offscreen colour image\n");
						DestroyOffscreen();
						return false;
					}
					if (!CreateImage(width, height, depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
									 VK_IMAGE_ASPECT_DEPTH_BIT, depthImage, depthMemory, depthView))
					{
						std::fprintf(stderr, "[VK] failed to create the offscreen depth image\n");
						DestroyOffscreen();
						return false;
					}
					offscreenColorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					offscreenDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					targetWidth = width;
					targetHeight = height;
					return true;
				}

				// --- Presentation (swapchain) -------------------------------------
				void DestroySwapchain()
				{
					for (VkImageView view : swapViews) DropFramebuffersForView(view);
					for (VkImageView view : swapViews) vkDestroyImageView(device, view, nullptr);
					swapViews.clear();
					swapImages.clear();
					if (swapDepthView) { DropFramebuffersForView(swapDepthView); vkDestroyImageView(device, swapDepthView, nullptr); swapDepthView = VK_NULL_HANDLE; }
					if (swapDepthImage) { vkDestroyImage(device, swapDepthImage, nullptr); swapDepthImage = VK_NULL_HANDLE; }
					if (swapDepthMemory) { vkFreeMemory(device, swapDepthMemory, nullptr); swapDepthMemory = VK_NULL_HANDLE; }
					if (swapchain) { vkDestroySwapchainKHR(device, swapchain, nullptr); swapchain = VK_NULL_HANDLE; }
					swapDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					swapAcquired = false;
					presenting = false;
				}

				bool CreateSwapchain(uint32_t width, uint32_t height)
				{
					if (!surface) return false;
					VkSurfaceCapabilitiesKHR caps{};
					if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &caps) != VK_SUCCESS)
						return false;
					VkExtent2D extent = caps.currentExtent;
					if (extent.width == 0xFFFFFFFFu || extent.height == 0xFFFFFFFFu)
					{
						extent.width = std::max(caps.minImageExtent.width, std::min(caps.maxImageExtent.width, width));
						extent.height = std::max(caps.minImageExtent.height, std::min(caps.maxImageExtent.height, height));
					}
					if (extent.width == 0 || extent.height == 0) return false;

					// OPENMT2_BENCH_NOLIMIT selects a non-blocking present mode
					// (MAILBOX first, then IMMEDIATE); the default stays FIFO.
					VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
					if (Neoeter::Bench::NoLimit())
					{
						uint32_t presentModeCount = 0;
						std::vector<VkPresentModeKHR> presentModes;
						if (vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &presentModeCount, nullptr) == VK_SUCCESS
							&& presentModeCount > 0)
						{
							presentModes.resize(presentModeCount);
							if (vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &presentModeCount, presentModes.data()) != VK_SUCCESS)
								presentModes.clear();
						}
						const VkPresentModeKHR wanted[2] = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
						for (int i = 0; i < 2; ++i)
						{
							if (std::find(presentModes.begin(), presentModes.end(), wanted[i]) != presentModes.end())
							{
								presentMode = wanted[i];
								break;
							}
						}
						const char* presentModeName = presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX"
							: presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE"
							: "FIFO (fallback, no non-blocking mode supported)";
						std::fprintf(stderr, "[VK] bench no-limit: present mode %s (surface reports %u modes)\n",
									 presentModeName, (unsigned)presentModeCount);
					}

					uint32_t formatCount = 0;
					vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, nullptr);
					std::vector<VkSurfaceFormatKHR> formats(formatCount);
					vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, formats.data());
					VkSurfaceFormatKHR chosen{};
					bool found = false;
					for (const auto& f : formats)
					{
						if (f.format == colorFormat)
						{
							chosen = f;
							found = true;
							break;
						}
					}
					if (!found)
					{
						// Prefer the offscreen format (one render pass); fall back to
						// the common BGRA8 surface format (UNORM before SRGB) with its
						// own render pass.
						for (const auto& f : formats)
						{
							if (f.format == VK_FORMAT_B8G8R8A8_UNORM)
							{
								chosen = f;
								found = true;
								break;
							}
						}
					}
					if (!found)
					{
						for (const auto& f : formats)
						{
							if (f.format == VK_FORMAT_B8G8R8A8_SRGB)
							{
								chosen = f;
								found = true;
								break;
							}
						}
					}
					if (!found && !formats.empty())
					{
						chosen = formats[0];
						found = true;
					}
					if (!found)
					{
						std::fprintf(stderr, "[VK] surface reports no formats\n");
						return false;
					}
					swapFormat = chosen.format;

					uint32_t imageCount = caps.minImageCount + 1;
					if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount) imageCount = caps.maxImageCount;

					VkSwapchainCreateInfoKHR info{};
					info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
					info.surface = surface;
					info.minImageCount = imageCount;
					info.imageFormat = chosen.format;
					info.imageColorSpace = chosen.colorSpace;
					info.imageExtent = extent;
					info.imageArrayLayers = 1;
					info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
					info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
					info.preTransform = caps.currentTransform;
					info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
					info.presentMode = presentMode;
					info.clipped = VK_TRUE;
					info.oldSwapchain = VK_NULL_HANDLE;
					if (vkCreateSwapchainKHR(device, &info, nullptr, &swapchain) != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] vkCreateSwapchainKHR failed\n");
						return false;
					}

					uint32_t count = 0;
					vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
					swapImages.resize(count);
					vkGetSwapchainImagesKHR(device, swapchain, &count, swapImages.data());
					swapViews.resize(count);
					for (uint32_t i = 0; i < count; ++i)
					{
						VkImageViewCreateInfo viewInfo{};
						viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
						viewInfo.image = swapImages[i];
						viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
						viewInfo.format = swapFormat;
						viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
						viewInfo.subresourceRange.levelCount = 1;
						viewInfo.subresourceRange.layerCount = 1;
						if (vkCreateImageView(device, &viewInfo, nullptr, &swapViews[i]) != VK_SUCCESS)
							return false;
					}

					if (!CreateImage(extent.width, extent.height, depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
									 VK_IMAGE_ASPECT_DEPTH_BIT, swapDepthImage, swapDepthMemory, swapDepthView))
						return false;
					swapDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;

					swapExtent = extent;
					swapchainDirty = false;
					return true;
				}

				bool RecreateSwapchain()
				{
					if (!surface) { frameFailed = true; return false; }
					if (cmdRecording || renderPassActive) return false;
					const VkResult idle = vkDeviceWaitIdle(device);
					if (idle != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] RecreateSwapchain: vkDeviceWaitIdle failed: %d\n", (int)idle);
						frameFailed = true;
						return false;
					}
					if (VkFault("recreate_fail"))
					{
						std::fprintf(stderr, "[VK] RecreateSwapchain failed (fault injected)\n");
						frameFailed = true;
						return false;
					}
					DestroySwapchain();
					if (!CreateSwapchain(swapWidth, swapHeight))
					{
						std::fprintf(stderr, "[VK] RecreateSwapchain: CreateSwapchain failed\n");
						frameFailed = true;
						return false;
					}
					return true;
				}

				bool FrameBlocked(const char* where)
				{
					if (!frameFailed) return false;
					std::fprintf(stderr, "[VK] %s blocked: previous frame failure latched\n", where);
					return true;
				}

				// Terminal failure latch: while completion is unproven
				// or a frame failed, no upload/finalize/one-time submission may
				// touch staging storage, the queue or report success.
				bool TerminalLatched(const char* where) const
				{
					if (!completionUnproven && !frameFailed)
						return false;
					std::fprintf(stderr, "[VK] %s rejected: terminal failure latched\n", where);
					return true;
				}

				// Post-acquire failure recovery: consume the imageAvailable
				// semaphore with an empty submit, wait for it, and mark the
				// swapchain for recreation.
				bool RecoverAcquiredImage()
				{
					if (!swapAcquired) return true;
					VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
					VkSubmitInfo rec{};
					rec.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					rec.waitSemaphoreCount = 1;
					rec.pWaitSemaphores = &imageAvailable;
					rec.pWaitDstStageMask = &waitStage;
					const VkResult submitResult = vkQueueSubmit(queue, 1, &rec, VK_NULL_HANDLE);
					const VkResult waitResult = submitResult == VK_SUCCESS ? vkQueueWaitIdle(queue) : submitResult;
					swapAcquired = false;
					presenting = false;
					swapchainDirty = true;
					if (submitResult != VK_SUCCESS || waitResult != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] acquired image recovery failed submit=%d wait=%d\n",
									 (int)submitResult, (int)waitResult);
						return false;
					}
					return true;
				}

				bool EnsureRecording()
				{
					if (cmdRecording) return true;
					if (!cmd) return false;
					VkCommandBufferBeginInfo begin{};
					begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
					begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
					if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS)
						return false;
					cmdRecording = true;
					return true;
				}

				void TransitionTargetForPass(const ResolvedTarget& t)
				{
					if (t.colorIsResource)
					{
						ResourceSlot* s = LookupById(t.colorId, t.colorGen, ResourceKind::Texture);
						if (s)
							CmdTransitionTracked(s->texture.image, VK_IMAGE_ASPECT_COLOR_BIT, s->texture.layout,
												 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, s->texture.mipLevels);
					}
					else if (t.colorIsOffscreen)
					{
						CmdTransitionTracked(colorImage, VK_IMAGE_ASPECT_COLOR_BIT, offscreenColorLayout,
											 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 1);
					}
					if (t.depthView)
					{
						if (t.depthIsResource)
						{
							ResourceSlot* d = LookupAnyDepth(t.depthId, t.depthGen);
							if (d)
								CmdTransitionTracked(d->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, d->depth.layout,
													 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 1);
						}
						else if (t.depthIsSwap)
						{
							CmdTransitionTracked(swapDepthImage, VK_IMAGE_ASPECT_DEPTH_BIT, swapDepthLayout,
												 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 1);
						}
						else if (t.depthIsOffscreen)
						{
							CmdTransitionTracked(depthImage, VK_IMAGE_ASPECT_DEPTH_BIT, offscreenDepthLayout,
												 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 1);
						}
					}
				}

				// True while the default target is not set up yet: no viewport has
				// sized the offscreen image and no swapchain image has been
				// acquired. The D3D9 device clears the back buffer during
				// creation, before the first SetViewport/BeginFrame, so that
				// clear is an expected no-op instead of a failure.
				bool AwaitingFirstTarget() const
				{
					if (targetKind != TargetKind::Default) return false;
					if (presenting && swapchain && swapImageIndex < swapViews.size()) return false;
					return !(colorImage && colorView && targetWidth > 0 && targetHeight > 0);
				}

				// A texture marked failed is invalid as a colour target; if it is
				// the currently bound colour target the invalid state is sticky
				// until an explicit successful colour rebind.
				void MarkTextureFailed(RenderHandle handle, TextureResource& tex)
				{
					tex.failed = true;
					if ((targetKind == TargetKind::Texture || targetKind == TargetKind::Noop) &&
						targetColorId == handle.id && targetColorGen == handle.generation)
						colorTargetFailed = true;
				}

				// The bound seam target has no storage (a never-uploaded
				// texture): draws and clears against it are the documented
				// no-op. A failed allocation or invalid setup is NOT
				// this state (ResolvedTarget::invalid).
				bool BoundTargetNoop()
				{
					ResolvedTarget t;
					return ResolveTarget(t) && t.valid && t.incomplete && !t.invalid;
				}

				bool BeginRenderPassIfNeeded()
				{
					if (frameFailed) return false;
					if (!EnsureRecording()) return false;
					ResolvedTarget t;
					if (!ResolveTarget(t) || !t.valid) return false;
					if (t.invalid || t.incomplete) return false;
					const VkFormat depthFmt = t.depthView ? depthFormat : VK_FORMAT_UNDEFINED;
					if (renderPassActive)
					{
						if (activeColorView == t.colorView && activeDepthView == t.depthView &&
							activeWidth == t.width && activeHeight == t.height &&
							activeRenderPass == GetRenderPass(t.colorFormat, depthFmt))
							return true;
						EndRenderPassIfActive();
					}
					TransitionTargetForPass(t);
					VkRenderPass pass = GetRenderPass(t.colorFormat, depthFmt);
					if (!pass) return false;
					VkFramebuffer fb = GetFramebuffer(t.colorFormat, depthFmt, t.colorView, t.depthView,
													   t.width, t.height);
					if (!fb) return false;

					curColorImage = t.colorImage;
					curColorView = t.colorView;
					curFramebuffer = fb;
					curRenderPass = pass;
					curBgra = t.bgra;
					curOnSwapchain = t.swap;
					curHasDepth = t.depthView != VK_NULL_HANDLE;
					curColorFormat = t.colorFormat;
					curWidth = t.width;
					curHeight = t.height;
					curColorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

					activeColorView = t.colorView;
					activeDepthView = t.depthView;
					activeRenderPass = pass;
					activeWidth = t.width;
					activeHeight = t.height;
					activeColorIsResource = t.colorIsResource;
					activeColorIsOffscreen = t.colorIsOffscreen;
					activeColorId = t.colorId;
					activeColorGen = t.colorGen;
					activeDepthIsResource = t.depthIsResource;
					activeDepthSampleable = t.depthSampleable;
					activeDepthIsOffscreen = t.depthIsOffscreen;
					activeDepthIsSwap = t.depthIsSwap;
					activeDepthId = t.depthId;
					activeDepthGen = t.depthGen;

					VkRenderPassBeginInfo info{};
					info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
					info.renderPass = pass;
					info.framebuffer = fb;
					info.renderArea.offset = {0, 0};
					info.renderArea.extent = {t.width, t.height};
					info.clearValueCount = 0;
					info.pClearValues = nullptr;
					vkCmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
					renderPassActive = true;
					return true;
				}

				void EndRenderPassIfActive()
				{
					if (!renderPassActive) return;
					vkCmdEndRenderPass(cmd);
					renderPassActive = false;
					if (activeColorIsResource)
					{
						ResourceSlot* s = LookupById(activeColorId, activeColorGen, ResourceKind::Texture);
						if (s && s->texture.image == curColorImage)
							CmdTransitionTracked(s->texture.image, VK_IMAGE_ASPECT_COLOR_BIT, s->texture.layout,
												 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, s->texture.mipLevels);
						curColorLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					}
					else
					{
						curColorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
					}
					if (activeDepthIsResource && activeDepthSampleable)
					{
						ResourceSlot* d = LookupAnyDepth(activeDepthId, activeDepthGen);
						if (d)
							CmdTransitionTracked(d->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, d->depth.layout,
												 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 1);
					}
					else if (activeDepthIsOffscreen)
					{
						offscreenDepthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
					}
					else if (activeDepthIsSwap)
					{
						swapDepthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
					}
					if (activeColorIsOffscreen)
						offscreenColorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
				}

				VkPipeline GetDofPipeline(VkFormat passColorFormat, VkFormat passDepthFormat)
				{
					const std::pair<uint32_t, uint32_t> key{(uint32_t)passColorFormat, (uint32_t)passDepthFormat};
					auto it = dofPipelines.find(key);
					if (it != dofPipelines.end()) return it->second;
					VkRenderPass pass = GetRenderPass(passColorFormat, passDepthFormat);
					if (!pass) return VK_NULL_HANDLE;

					VkPipelineShaderStageCreateInfo stages[2]{};
					stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
					stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
					stages[0].module = dofVertModule;
					stages[0].pName = "main";
					stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
					stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
					stages[1].module = dofFragModule;
					stages[1].pName = "main";

					VkPipelineVertexInputStateCreateInfo vertexInput{};
					vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

					VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
					inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
					inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
					inputAssembly.primitiveRestartEnable = VK_FALSE;

					VkPipelineViewportStateCreateInfo viewportState{};
					viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
					viewportState.viewportCount = 1;
					viewportState.scissorCount = 1;

					VkPipelineRasterizationStateCreateInfo raster{};
					raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
					raster.polygonMode = VK_POLYGON_MODE_FILL;
					raster.cullMode = VK_CULL_MODE_NONE;
					raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
					raster.lineWidth = 1.0f;

					VkPipelineMultisampleStateCreateInfo multisample{};
					multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
					multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

					VkPipelineDepthStencilStateCreateInfo depthStencil{};
					depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
					depthStencil.depthTestEnable = VK_FALSE;
					depthStencil.depthWriteEnable = VK_FALSE;
					depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
					depthStencil.depthBoundsTestEnable = VK_FALSE;
					depthStencil.stencilTestEnable = VK_FALSE;

					VkPipelineColorBlendAttachmentState blendAttachment{};
					blendAttachment.blendEnable = VK_FALSE;
					blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
													 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
					VkPipelineColorBlendStateCreateInfo colorBlend{};
					colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
					colorBlend.attachmentCount = 1;
					colorBlend.pAttachments = &blendAttachment;

					const VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
					VkPipelineDynamicStateCreateInfo dynamic{};
					dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
					dynamic.dynamicStateCount = 2;
					dynamic.pDynamicStates = dynamicStates;

					VkGraphicsPipelineCreateInfo info{};
					info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
					info.stageCount = 2;
					info.pStages = stages;
					info.pVertexInputState = &vertexInput;
					info.pInputAssemblyState = &inputAssembly;
					info.pViewportState = &viewportState;
					info.pRasterizationState = &raster;
					info.pMultisampleState = &multisample;
					info.pDepthStencilState = &depthStencil;
					info.pColorBlendState = &colorBlend;
					info.pDynamicState = &dynamic;
					info.layout = dofPipelineLayout;
					info.renderPass = pass;
					info.subpass = 0;

					VkPipeline pipeline = VK_NULL_HANDLE;
					if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] failed to create the depth-of-field pipeline\n");
						return VK_NULL_HANDLE;
					}
					dofPipelines[key] = pipeline;
					return pipeline;
				}

				VkDescriptorSet GetDofSet(RenderHandle colorHandle, RenderHandle depthHandle,
										  const TextureResource& color, const DepthResource& depth)
				{
					const uint64_t k1 = ((uint64_t)colorHandle.id << 32) | colorHandle.generation;
					const uint64_t k2 = ((uint64_t)depthHandle.id << 32) | depthHandle.generation;
					const std::tuple<uint64_t, uint64_t, uint32_t> key{k1, k2, color.viewEpoch};
					auto it = dofSets.find(key);
					if (it != dofSets.end()) return it->second;

					VkSampler sceneSampler = GetSampler(D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP,
														D3DTEXF_LINEAR, D3DTEXF_LINEAR, false, 0);
					VkSampler depthSampler = GetSampler(D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP,
														D3DTEXF_POINT, D3DTEXF_POINT, false, 0);
					if (!sceneSampler || !depthSampler || !dofSetLayout) return VK_NULL_HANDLE;

					VkDescriptorSet set = AllocateDescriptorSet(dofSetLayout);
					if (!set)
						return VK_NULL_HANDLE;

					VkDescriptorImageInfo images[2]{};
					images[0].sampler = sceneSampler;
					images[0].imageView = color.view;
					images[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					images[1].sampler = depthSampler;
					images[1].imageView = depth.view;
					images[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					VkWriteDescriptorSet writes[2]{};
					for (uint32_t i = 0; i < 2; ++i)
					{
						writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
						writes[i].dstSet = set;
						writes[i].dstBinding = i;
						writes[i].descriptorCount = 1;
						writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
						writes[i].pImageInfo = &images[i];
					}
					vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
					dofSets[key] = set;
					return set;
				}

				VkSampler GetSampler(uint32_t wrapS, uint32_t wrapT, uint32_t mag, uint32_t min,
									 bool hasMips, uint32_t borderColor, uint64_t* outKey = nullptr)
				{
					// Full state key: addressing modes are 3 bits each (WRAP,
					// MIRROR, CLAMP, BORDER, MIRRORONCE), filters 3 bits, the
					// mip-chain flag 1 bit and the border colour is the full
					// D3DCOLOR.
					const uint64_t key = (uint64_t)(wrapS & 0x7u) |
										 ((uint64_t)(wrapT & 0x7u) << 3) |
										 ((uint64_t)(mag & 0x7u) << 6) |
										 ((uint64_t)(min & 0x7u) << 9) |
										 ((uint64_t)(hasMips ? 1u : 0u) << 12) |
										 ((uint64_t)borderColor << 13);
					if (outKey) *outKey = key;
					auto it = samplers.find(key);
					if (it != samplers.end()) return it->second;

					auto addressMode = [&](uint32_t mode) -> VkSamplerAddressMode {
						if (mode == D3DTADDRESS_CLAMP) return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
						if (mode == D3DTADDRESS_BORDER)
							return customBorderSupported ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
														 : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
						if (mode == D3DTADDRESS_MIRROR) return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
						if (mode == D3DTADDRESS_MIRRORONCE)
						{
							if (mirrorClampSupported)
								return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
							if (!mirrorClampWarned)
							{
								mirrorClampWarned = true;
								std::fprintf(stderr,
											 "[VK] VK_KHR_sampler_mirror_clamp_to_edge unavailable; "
											 "D3DTADDRESS_MIRRORONCE falls back to clamp\n");
							}
							return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
						}
						return VK_SAMPLER_ADDRESS_MODE_REPEAT;
					};
					VkSamplerCreateInfo info{};
					info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
					info.magFilter = (mag == D3DTEXF_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
					info.minFilter = (min == D3DTEXF_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
					// The GL backend picks the mip filter from the min filter
					// (NEAREST_MIPMAP_NEAREST vs LINEAR_MIPMAP_LINEAR); mirror it.
					info.mipmapMode = (min == D3DTEXF_POINT) ? VK_SAMPLER_MIPMAP_MODE_NEAREST
															 : VK_SAMPLER_MIPMAP_MODE_LINEAR;
					info.addressModeU = addressMode(wrapS);
					info.addressModeW = info.addressModeU;
					info.addressModeV = addressMode(wrapT);
					info.anisotropyEnable = VK_FALSE;
					info.maxAnisotropy = 1.0f;
					info.compareEnable = VK_FALSE;
					info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
					info.unnormalizedCoordinates = VK_FALSE;
					// Upper mip levels are sampled when the chain exists; without
					// mips the sampler is clamped to level 0 (default minLod/maxLod
					// were both 0, which limited every sampler to the base level).
					info.minLod = 0.0f;
					info.maxLod = hasMips ? VK_LOD_CLAMP_NONE : 0.0f;
					info.mipLodBias = 0.0f;
					VkSamplerCustomBorderColorCreateInfoEXT customBorder{};
					if (customBorderSupported &&
						(wrapS == D3DTADDRESS_BORDER || wrapT == D3DTADDRESS_BORDER))
					{
						customBorder.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
						customBorder.customBorderColor.float32[0] = ((borderColor >> 16) & 0xFF) / 255.0f;
						customBorder.customBorderColor.float32[1] = ((borderColor >> 8) & 0xFF) / 255.0f;
						customBorder.customBorderColor.float32[2] = (borderColor & 0xFF) / 255.0f;
						customBorder.customBorderColor.float32[3] = ((borderColor >> 24) & 0xFF) / 255.0f;
						customBorder.format = VK_FORMAT_R8G8B8A8_UNORM;
						info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
						info.pNext = &customBorder;
					}
					VkSampler sampler = VK_NULL_HANDLE;
					if (vkCreateSampler(device, &info, nullptr, &sampler) != VK_SUCCESS)
						return VK_NULL_HANDLE;
					samplers[key] = sampler;
					return sampler;
				}

				VkDescriptorSet GetTextureSet(uint32_t slotIndex, uint32_t generation,
											  uint32_t viewEpoch, const TextureResource& texture,
											  uint64_t samplerKey, VkSampler sampler)
				{
					// The generation keeps a recycled slot from reusing a descriptor
					// set that still points at the destroyed image view; the view
					// epoch invalidates sets after a mip-chain view swap.
					const std::tuple<uint32_t, uint32_t, uint32_t, uint64_t> key{
						slotIndex, generation, viewEpoch, samplerKey};
					auto it = textureSets.find(key);
					if (it != textureSets.end()) return it->second;

					VkDescriptorSet set = AllocateDescriptorSet(setLayout);
					if (!set)
						return VK_NULL_HANDLE;

					VkDescriptorBufferInfo bufferInfo{};
					bufferInfo.buffer = ubo;
					bufferInfo.offset = 0;
					bufferInfo.range = sizeof(FrameData);

					VkDescriptorImageInfo imageInfo{};
					imageInfo.sampler = sampler;
					imageInfo.imageView = texture.view;
					imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

					VkWriteDescriptorSet writes[2]{};
					writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[0].dstSet = set;
					writes[0].dstBinding = 0;
					writes[0].descriptorCount = 1;
					writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
					writes[0].pBufferInfo = &bufferInfo;
					writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[1].dstSet = set;
					writes[1].dstBinding = 1;
					writes[1].descriptorCount = 1;
					writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					writes[1].pImageInfo = &imageInfo;
					vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
					textureSets[key] = set;
					return set;
				}

				VkDescriptorSet GetTextureSet1(uint32_t slotIndex, uint32_t generation,
											   uint32_t viewEpoch, const TextureResource& texture,
											   uint64_t samplerKey, VkSampler sampler)
				{
					const std::tuple<uint32_t, uint32_t, uint32_t, uint64_t> key{
						slotIndex, generation, viewEpoch, samplerKey};
					auto it = textureSets1.find(key);
					if (it != textureSets1.end()) return it->second;

					VkDescriptorSet set = AllocateDescriptorSet(setLayout1);
					if (!set)
						return VK_NULL_HANDLE;

					VkDescriptorImageInfo imageInfo{};
					imageInfo.sampler = sampler;
					imageInfo.imageView = texture.view;
					imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

					VkWriteDescriptorSet write{};
					write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					write.dstSet = set;
					write.dstBinding = 0;
					write.descriptorCount = 1;
					write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					write.pImageInfo = &imageInfo;
					vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
					textureSets1[key] = set;
					return set;
				}

				VkPipeline GetPipeline(const PipelineKey& key, uint32_t stride, uint32_t colorOffset,
									   uint32_t texOffset, uint32_t texOffset1, uint32_t normalOffset)
				{
					auto it = pipelines.find(key);
					if (it != pipelines.end()) return it->second;

					VkPipelineShaderStageCreateInfo stages[2]{};
					stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
					stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
					stages[0].module = vertModule;
					stages[0].pName = "main";
					stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
					stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
					stages[1].module = fragModule;
					stages[1].pName = "main";

					VkVertexInputBindingDescription binding{};
					binding.binding = 0;
					binding.stride = stride;
					binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

					// All five locations declared by the vertex shader are always described:
					// Vulkan validation requires every input location in the shader module to
					// exist in the pipeline vertex input (VUID-VkGraphicsPipelineCreateInfo-
					// Input-07904). Attributes the FVF does not carry fall back to offset 0 and
					// the shader ignores them through the state flags.
					VkVertexInputAttributeDescription attributes[5]{};
					uint32_t attributeCount = 0;
					attributes[attributeCount].location = 0;
					attributes[attributeCount].binding = 0;
					attributes[attributeCount].format = VK_FORMAT_R32G32B32_SFLOAT;
					attributes[attributeCount].offset = 0;
					++attributeCount;
					attributes[attributeCount].location = 1;
					attributes[attributeCount].binding = 0;
					attributes[attributeCount].format = VK_FORMAT_R8G8B8A8_UNORM;
					attributes[attributeCount].offset = key.hasColor ? colorOffset : 0;
					++attributeCount;
					attributes[attributeCount].location = 2;
					attributes[attributeCount].binding = 0;
					attributes[attributeCount].format = VK_FORMAT_R32G32_SFLOAT;
					attributes[attributeCount].offset = key.hasTexCoord ? texOffset : 0;
					++attributeCount;
					attributes[attributeCount].location = 3;
					attributes[attributeCount].binding = 0;
					attributes[attributeCount].format = VK_FORMAT_R32G32B32_SFLOAT;
					attributes[attributeCount].offset = key.hasNormal ? normalOffset : 0;
					++attributeCount;
					attributes[attributeCount].location = 4;
					attributes[attributeCount].binding = 0;
					attributes[attributeCount].format = VK_FORMAT_R32G32_SFLOAT;
					attributes[attributeCount].offset = key.hasTexCoord1 ? texOffset1 : 0;
					++attributeCount;

					VkPipelineVertexInputStateCreateInfo vertexInput{};
					vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
					vertexInput.vertexBindingDescriptionCount = 1;
					vertexInput.pVertexBindingDescriptions = &binding;
					vertexInput.vertexAttributeDescriptionCount = attributeCount;
					vertexInput.pVertexAttributeDescriptions = attributes;

					VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
					inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
					inputAssembly.topology = (VkPrimitiveTopology)key.topology;
					inputAssembly.primitiveRestartEnable = VK_FALSE;

					VkPipelineViewportStateCreateInfo viewportState{};
					viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
					viewportState.viewportCount = 1;
					viewportState.scissorCount = 1;

					VkPipelineRasterizationStateCreateInfo raster{};
					raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
					raster.polygonMode = VK_POLYGON_MODE_FILL;
					if (key.fillMode == D3DFILL_WIREFRAME || key.fillMode == D3DFILL_POINT)
					{
						if (fillModeNonSolid)
						{
							raster.polygonMode = (key.fillMode == D3DFILL_WIREFRAME)
													 ? VK_POLYGON_MODE_LINE
													 : VK_POLYGON_MODE_POINT;
						}
						else if (!fillModeWarned)
						{
							// Documented limit: a device without fillModeNonSolid has no
							// polygon line/point mode; say so once instead of silently
							// drawing solid (caps.fillModeNonSolid is false).
							fillModeWarned = true;
							std::fprintf(stderr,
										 "[VK] fillModeNonSolid unavailable; D3DFILL_WIREFRAME/POINT draw solid\n");
						}
					}
					raster.cullMode = (key.cullMode == D3DCULL_NONE)
										  ? VK_CULL_MODE_NONE
										  : ((key.cullMode == D3DCULL_CW) ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT);
					raster.frontFace = key.flipWinding ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
					raster.lineWidth = 1.0f;

					VkPipelineMultisampleStateCreateInfo multisample{};
					multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
					multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

					VkPipelineDepthStencilStateCreateInfo depthStencil{};
					depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
					depthStencil.depthTestEnable = key.depthEnable ? VK_TRUE : VK_FALSE;
					depthStencil.depthWriteEnable = key.depthWrite ? VK_TRUE : VK_FALSE;
					depthStencil.depthCompareOp = ToVkCompare(key.depthFunc);
					depthStencil.depthBoundsTestEnable = VK_FALSE;
					depthStencil.stencilTestEnable = VK_FALSE;

					VkPipelineColorBlendAttachmentState blendAttachment{};
					blendAttachment.blendEnable = key.blendEnable ? VK_TRUE : VK_FALSE;
					blendAttachment.srcColorBlendFactor = ToVkBlend(key.srcBlend);
					blendAttachment.dstColorBlendFactor = ToVkBlend(key.dstBlend);
					blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
					blendAttachment.srcAlphaBlendFactor = ToVkBlend(key.srcBlend);
					blendAttachment.dstAlphaBlendFactor = ToVkBlend(key.dstBlend);
					blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
					blendAttachment.colorWriteMask =
						((key.colorWriteMask & 1u) ? VK_COLOR_COMPONENT_R_BIT : 0u) |
						((key.colorWriteMask & 2u) ? VK_COLOR_COMPONENT_G_BIT : 0u) |
						((key.colorWriteMask & 4u) ? VK_COLOR_COMPONENT_B_BIT : 0u) |
						((key.colorWriteMask & 8u) ? VK_COLOR_COMPONENT_A_BIT : 0u);

					VkPipelineColorBlendStateCreateInfo colorBlend{};
					colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
					colorBlend.attachmentCount = 1;
					colorBlend.pAttachments = &blendAttachment;

					const VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
					VkPipelineDynamicStateCreateInfo dynamic{};
					dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
					dynamic.dynamicStateCount = 2;
					dynamic.pDynamicStates = dynamicStates;

					VkGraphicsPipelineCreateInfo info{};
					info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
					info.stageCount = 2;
					info.pStages = stages;
					info.pVertexInputState = &vertexInput;
					info.pInputAssemblyState = &inputAssembly;
					info.pViewportState = &viewportState;
					info.pRasterizationState = &raster;
					info.pMultisampleState = &multisample;
					info.pDepthStencilState = &depthStencil;
					info.pColorBlendState = &colorBlend;
					info.pDynamicState = &dynamic;
					info.layout = pipelineLayout;
					info.renderPass = GetRenderPass((VkFormat)key.colorFormat,
													key.hasDepth ? depthFormat : VK_FORMAT_UNDEFINED);
					if (!info.renderPass) return VK_NULL_HANDLE;
					info.subpass = 0;

					VkPipeline pipeline = VK_NULL_HANDLE;
					if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] failed to create a graphics pipeline\n");
						return VK_NULL_HANDLE;
					}
					pipelines[key] = pipeline;
					return pipeline;
				}

				bool EnsureInstance()
				{
					if (instance) return true;
					if (deviceFailed) return false;
					VkApplicationInfo app{};
					app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
					app.pApplicationName = "Neoeter";
					app.applicationVersion = 1;
					app.pEngineName = "Neoeter";
					app.engineVersion = 1;
					app.apiVersion = VK_API_VERSION_1_1;

					VkInstanceCreateInfo instanceInfo{};
					instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
					instanceInfo.pApplicationInfo = &app;
					std::vector<const char*> extensionNames;
					for (const std::string& name : instanceExtensions)
						extensionNames.push_back(name.c_str());
					// VK_EXT_debug_utils lets the validation layer (when the
					// environment enables it) report through a messenger this
					// backend owns, so validation runs see every message.
					uint32_t availableCount = 0;
					if (vkEnumerateInstanceExtensionProperties(nullptr, &availableCount, nullptr) == VK_SUCCESS &&
						availableCount > 0)
					{
						std::vector<VkExtensionProperties> available(availableCount);
						if (vkEnumerateInstanceExtensionProperties(nullptr, &availableCount, available.data()) == VK_SUCCESS)
						{
							for (const VkExtensionProperties& prop : available)
							{
								if (std::strcmp(prop.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0 &&
									std::find(extensionNames.begin(), extensionNames.end(), VK_EXT_DEBUG_UTILS_EXTENSION_NAME) ==
										extensionNames.end())
								{
									debugUtilsEnabled = true;
									extensionNames.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
									break;
								}
							}
						}
					}
					if (!extensionNames.empty())
					{
						instanceInfo.enabledExtensionCount = (uint32_t)extensionNames.size();
						instanceInfo.ppEnabledExtensionNames = extensionNames.data();
					}
					if (vkCreateInstance(&instanceInfo, nullptr, &instance) != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] vkCreateInstance failed\n");
						deviceFailed = true;
						return false;
					}
					if (debugUtilsEnabled)
					{
						auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
							vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
						if (createMessenger)
						{
							VkDebugUtilsMessengerCreateInfoEXT info{};
							info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
							info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
												   VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
							info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
											   VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
											   VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
							info.pfnUserCallback = &Impl::DebugCallback;
							if (createMessenger(instance, &info, nullptr, &debugMessenger) == VK_SUCCESS)
								std::fprintf(stderr, "[VK] debug utils messenger installed\n");
							else
								debugMessenger = VK_NULL_HANDLE;
						}
					}
					return true;
				}

				static VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
					VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT type,
					const VkDebugUtilsMessengerCallbackDataEXT* data, void* userData)
				{
					(void)type;
					(void)userData;
					const char* level = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
											? "Validation Error"
											: (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
												  ? "Validation Warning"
												  : "Validation Info";
					const char* message = (data && data->pMessage) ? data->pMessage : "(no message)";
					const char* idName = (data && data->pMessageIdName) ? data->pMessageIdName : "";
					// Emit every validation message (with severity and VUID/id)
					// to stderr; run_validation.sh greps this stream.
					if (idName[0])
						std::fprintf(stderr, "[VK] %s %s (id=%d): %s\n", level, idName,
									 (int)(data ? data->messageIdNumber : 0), message);
					else
						std::fprintf(stderr, "[VK] %s: %s\n", level, message);
					std::fflush(stderr);
					return VK_FALSE;
				}

				bool EnsureDevice()
				{
					if (deviceReady) return true;
					if (deviceFailed) return false;
					if (!EnsureInstance()) return false;

					uint32_t deviceCount = 0;
					vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);
					if (deviceCount == 0)
					{
						std::fprintf(stderr, "[VK] no Vulkan physical device\n");
						deviceFailed = true;
						return false;
					}
					std::vector<VkPhysicalDevice> devices(deviceCount);
					vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data());

					// Prefer a discrete GPU, then an integrated one, then a CPU device.
					int bestScore = -1;
					for (VkPhysicalDevice candidate : devices)
					{
						VkPhysicalDeviceProperties props{};
						vkGetPhysicalDeviceProperties(candidate, &props);
						int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 3
									: (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ? 2
									: (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? 1 : 0;
						if (score > bestScore)
						{
							bestScore = score;
							physicalDevice = candidate;
						}
					}

					VkPhysicalDeviceProperties props{};
					vkGetPhysicalDeviceProperties(physicalDevice, &props);
					std::printf("[VK] device: %s (api %u.%u.%u, driver %u)\n", props.deviceName,
								VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
								VK_VERSION_PATCH(props.apiVersion), props.driverVersion);

					uint32_t familyCount = 0;
					vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
					std::vector<VkQueueFamilyProperties> families(familyCount);
					vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());
					bool foundQueue = false;
					for (uint32_t i = 0; i < familyCount; ++i)
					{
						if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
						{
							queueFamily = i;
							foundQueue = true;
							break;
						}
					}
					if (!foundQueue)
					{
						std::fprintf(stderr, "[VK] no graphics queue family\n");
						deviceFailed = true;
						return false;
					}

					const float priority = 1.0f;
					VkDeviceQueueCreateInfo queueInfo{};
					queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
					queueInfo.queueFamilyIndex = queueFamily;
					queueInfo.queueCount = 1;
					queueInfo.pQueuePriorities = &priority;

					VkDeviceCreateInfo deviceInfo{};
					deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
					deviceInfo.queueCreateInfoCount = 1;
					deviceInfo.pQueueCreateInfos = &queueInfo;
					// The swapchain extension is only requested when a presentation
					// surface was attached before the device was created.
					std::vector<const char*> deviceExtensions;
					if (surface)
						deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
					// Custom border colour: lets a sampler return D3D9's
					// D3DTADDRESS_BORDER colour without shader emulation.
					customBorderSupported = false;
					fillModeNonSolid = false;
					VkPhysicalDeviceCustomBorderColorFeaturesEXT customBorderFeature{};
					customBorderFeature.sType =
						VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
					VkPhysicalDeviceFeatures2 availableFeatures{};
					availableFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
					availableFeatures.pNext = &customBorderFeature;
					uint32_t deviceExtensionCount = 0;
					vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &deviceExtensionCount, nullptr);
					std::vector<VkExtensionProperties> deviceExtensionProps(deviceExtensionCount);
					if (deviceExtensionCount > 0)
						vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &deviceExtensionCount,
															 deviceExtensionProps.data());
					bool hasCustomBorder = false;
					bool hasMirrorClamp = false;
					for (const VkExtensionProperties& prop : deviceExtensionProps)
					{
						if (std::strcmp(prop.extensionName, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME) == 0)
							hasCustomBorder = true;
						if (std::strcmp(prop.extensionName,
										VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME) == 0)
							hasMirrorClamp = true;
					}
					mirrorClampSupported = hasMirrorClamp;
					if (hasMirrorClamp)
						deviceExtensions.push_back(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME);
					vkGetPhysicalDeviceFeatures2(physicalDevice, &availableFeatures);
					fillModeNonSolid = availableFeatures.features.fillModeNonSolid == VK_TRUE;
					if (hasCustomBorder)
						customBorderSupported = customBorderFeature.customBorderColors == VK_TRUE;
					if (customBorderSupported)
						deviceExtensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
					if (customBorderSupported || fillModeNonSolid)
					{
						// Chain only structures whose features/extensions are enabled.
						availableFeatures.features = VkPhysicalDeviceFeatures{};
						availableFeatures.features.fillModeNonSolid = fillModeNonSolid ? VK_TRUE : VK_FALSE;
						if (customBorderSupported)
						{
							customBorderFeature.customBorderColors = VK_TRUE;
							customBorderFeature.customBorderColorWithoutFormat =
								customBorderFeature.customBorderColorWithoutFormat ? VK_TRUE : VK_FALSE;
							availableFeatures.pNext = &customBorderFeature;
						}
						else
						{
							availableFeatures.pNext = nullptr;
						}
						deviceInfo.pNext = &availableFeatures;
					}
					deviceInfo.enabledExtensionCount = (uint32_t)deviceExtensions.size();
					deviceInfo.ppEnabledExtensionNames =
						deviceExtensions.empty() ? nullptr : deviceExtensions.data();
					if (vkCreateDevice(physicalDevice, &deviceInfo, nullptr, &device) != VK_SUCCESS)
					{
						std::fprintf(stderr, "[VK] vkCreateDevice failed\n");
						deviceFailed = true;
						return false;
					}
					vkGetDeviceQueue(device, queueFamily, 0, &queue);

					VkCommandPoolCreateInfo poolInfo{};
					poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
					poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
					poolInfo.queueFamilyIndex = queueFamily;
					if (vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}
					VkCommandBufferAllocateInfo cmdAlloc{};
					cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
					cmdAlloc.commandPool = commandPool;
					cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
					cmdAlloc.commandBufferCount = 1;
					if (vkAllocateCommandBuffers(device, &cmdAlloc, &cmd) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}

					// Descriptor set layout: dynamic UBO + combined image sampler.
					VkDescriptorSetLayoutBinding bindings[2]{};
					bindings[0].binding = 0;
					bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
					bindings[0].descriptorCount = 1;
					bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
					bindings[1].binding = 1;
					bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					bindings[1].descriptorCount = 1;
					bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
					VkDescriptorSetLayoutCreateInfo layoutInfo{};
					layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
					layoutInfo.bindingCount = 2;
					layoutInfo.pBindings = bindings;
					if (vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &setLayout) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}

					VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
					pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
					pipelineLayoutInfo.setLayoutCount = 1;
					pipelineLayoutInfo.pSetLayouts = &setLayout;

					// Stage 1 texture set: one combined image sampler.
					VkDescriptorSetLayoutBinding binding1{};
					binding1.binding = 0;
					binding1.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					binding1.descriptorCount = 1;
					binding1.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
					VkDescriptorSetLayoutCreateInfo layoutInfo1{};
					layoutInfo1.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
					layoutInfo1.bindingCount = 1;
					layoutInfo1.pBindings = &binding1;
					if (vkCreateDescriptorSetLayout(device, &layoutInfo1, nullptr, &setLayout1) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}

					const VkDescriptorSetLayout layouts[2] = {setLayout, setLayout1};
					pipelineLayoutInfo.setLayoutCount = 2;
					pipelineLayoutInfo.pSetLayouts = layouts;
					if (vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}

					descriptorPool = CreateDescriptorPool();
					if (!descriptorPool)
					{
						deviceFailed = true;
						return false;
					}

					// Shader modules.
					VkShaderModuleCreateInfo vertInfo{};
					vertInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
					vertInfo.codeSize = kVertSpvSize;
					vertInfo.pCode = kVertSpv;
					if (vkCreateShaderModule(device, &vertInfo, nullptr, &vertModule) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}
					VkShaderModuleCreateInfo fragInfo{};
					fragInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
					fragInfo.codeSize = kFragSpvSize;
					fragInfo.pCode = kFragSpv;
					if (vkCreateShaderModule(device, &fragInfo, nullptr, &fragModule) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}

					// Depth-of-field pass: descriptor set layout (scene colour + depth
					// sampler), push-constant pipeline layout and the shader modules.
					VkDescriptorSetLayoutBinding dofBindings[2]{};
					dofBindings[0].binding = 0;
					dofBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					dofBindings[0].descriptorCount = 1;
					dofBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
					dofBindings[1].binding = 1;
					dofBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					dofBindings[1].descriptorCount = 1;
					dofBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
					VkDescriptorSetLayoutCreateInfo dofLayoutInfo{};
					dofLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
					dofLayoutInfo.bindingCount = 2;
					dofLayoutInfo.pBindings = dofBindings;
					if (vkCreateDescriptorSetLayout(device, &dofLayoutInfo, nullptr, &dofSetLayout) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}
					VkPushConstantRange pushRange{};
					pushRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
					pushRange.offset = 0;
					pushRange.size = 28;
					VkPipelineLayoutCreateInfo dofPipelineInfo{};
					dofPipelineInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
					dofPipelineInfo.setLayoutCount = 1;
					dofPipelineInfo.pSetLayouts = &dofSetLayout;
					dofPipelineInfo.pushConstantRangeCount = 1;
					dofPipelineInfo.pPushConstantRanges = &pushRange;
					if (vkCreatePipelineLayout(device, &dofPipelineInfo, nullptr, &dofPipelineLayout) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}
					VkShaderModuleCreateInfo dofVertInfo{};
					dofVertInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
					dofVertInfo.codeSize = kDofVertSpvSize;
					dofVertInfo.pCode = kDofVertSpv;
					if (vkCreateShaderModule(device, &dofVertInfo, nullptr, &dofVertModule) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}
					VkShaderModuleCreateInfo dofFragInfo{};
					dofFragInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
					dofFragInfo.codeSize = kDofFragSpvSize;
					dofFragInfo.pCode = kDofFragSpv;
					if (vkCreateShaderModule(device, &dofFragInfo, nullptr, &dofFragModule) != VK_SUCCESS)
					{
						deviceFailed = true;
						return false;
					}

					// Dynamic uniform buffer (one slot per draw) and vertex buffer.
					uboStride = AlignUp((uint32_t)sizeof(FrameData), (uint32_t)props.limits.minUniformBufferOffsetAlignment);
					if (!CreateBuffer((VkDeviceSize)uboStride * kMaxUboSlots, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
									  ubo, uboMemory, &uboMapped))
					{
						deviceFailed = true;
						return false;
					}
					if (!CreateBuffer(kVboBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, vbo, vboMemory, &vboMapped))
					{
						deviceFailed = true;
						return false;
					}

					// Dummy 1x1 white texture for untextured draws.
					dummyTexture.used = true;
					dummyTexture.kind = ResourceKind::Texture;
					dummyTexture.generation = 1;
					const uint8_t white[4] = {255, 255, 255, 255};
					if (!CreateImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM,
									 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
									 VK_IMAGE_ASPECT_COLOR_BIT, dummyTexture.texture.image,
									 dummyTexture.texture.memory, dummyTexture.texture.view))
					{
						deviceFailed = true;
						return false;
					}
					dummyTexture.texture.width = 1;
					dummyTexture.texture.height = 1;
					if (!UploadToImage(dummyTexture.texture.image, 1, 1, white, 4))
					{
						deviceFailed = true;
						return false;
					}
					dummyTexture.texture.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					dummySlotIndex = 0xFFFFFFFFu;

					deviceReady = true;
					frameFailed = false;
					return true;
				}

				bool UploadToImage(VkImage image, uint32_t width, uint32_t height, const void* data, size_t size)
				{
					if (TerminalLatched("UploadToImage")) return false;
					if (size < (size_t)width * height * 4) return false;
					if (!EnsureUploadBuffer(size)) return false;
					std::memcpy(uploadMapped, data, size);
					++uploadStagingWrites;
					const bool ok = SubmitOneTime([&](VkCommandBuffer c) {
						CmdTransition(c, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
									  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
									  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
						VkBufferImageCopy region{};
						region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
						region.imageSubresource.layerCount = 1;
						region.imageExtent = {width, height, 1};
						vkCmdCopyBufferToImage(c, uploadBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
						CmdTransition(c, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
									  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
									  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
									  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
					}, true);
					return ok;
				}

				// Uploads a set of converted RGBA8 levels into a mipmapped image in
				// one submission.
				bool UploadLevelsToImage(VkImage image, VkImageLayout oldLayout,
										 const std::vector<TextureResource::Level>& levels,
										 uint32_t mipLevels)
				{
					if (TerminalLatched("UploadLevelsToImage")) return false;
					if (levels.empty()) return false;
					size_t total = 0;
					for (const auto& level : levels)
						total += level.rgba.size();
					if (!EnsureUploadBuffer(total)) return false;

					size_t offset = 0;
					std::vector<VkBufferImageCopy> regions;
					for (const auto& level : levels)
					{
						if (level.level >= mipLevels) continue;
						std::memcpy(static_cast<uint8_t*>(uploadMapped) + offset, level.rgba.data(),
									level.rgba.size());
						++uploadStagingWrites;
						VkBufferImageCopy region{};
						region.bufferOffset = offset;
						region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
						region.imageSubresource.mipLevel = level.level;
						region.imageSubresource.layerCount = 1;
						region.imageExtent = {level.width, level.height, 1};
						regions.push_back(region);
						offset += level.rgba.size();
					}
					if (regions.empty()) return false;

					VkPipelineStageFlags srcStage = StageForLayout(oldLayout);
					VkAccessFlags srcAccess = AccessForLayout(oldLayout);
					if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
					{
						srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
						srcAccess = 0;
					}
					return SubmitOneTime([&](VkCommandBuffer c) {
						CmdTransition(c, image, VK_IMAGE_ASPECT_COLOR_BIT, oldLayout,
									  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, srcAccess, VK_ACCESS_TRANSFER_WRITE_BIT,
									  srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT, mipLevels);
						vkCmdCopyBufferToImage(c, uploadBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
											   (uint32_t)regions.size(), regions.data());
						CmdTransition(c, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
									  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
									  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
									  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, mipLevels);
					}, true);
				}

				bool EnsureUploadBuffer(VkDeviceSize size)
				{
					// The staging buffer may still be the source of an in-flight
					// upload when completion is unproven: never reuse or free it
					if (TerminalLatched("EnsureUploadBuffer")) return false;
					if (uploadBuffer && uploadSize >= size) return true;
					if (uploadBuffer)
					{
						vkUnmapMemory(device, uploadMemory);
						vkDestroyBuffer(device, uploadBuffer, nullptr);
						vkFreeMemory(device, uploadMemory, nullptr);
						uploadBuffer = VK_NULL_HANDLE;
						uploadMemory = VK_NULL_HANDLE;
						uploadMapped = nullptr;
						uploadSize = 0;
					}
					uploadSize = std::max<VkDeviceSize>(size, 1u << 20);
					++uploadStagingReallocs;
					return CreateBuffer(uploadSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, uploadBuffer, uploadMemory,
										&uploadMapped);
				}

				bool EnsureStagingBuffer(VkDeviceSize size)
				{
					if (stagingBuffer && stagingSize >= size) return true;
					if (stagingBuffer)
					{
						vkUnmapMemory(device, stagingMemory);
						vkDestroyBuffer(device, stagingBuffer, nullptr);
						vkFreeMemory(device, stagingMemory, nullptr);
						stagingBuffer = VK_NULL_HANDLE;
						stagingMemory = VK_NULL_HANDLE;
						stagingMapped = nullptr;
						stagingSize = 0;
					}
					stagingSize = size;
					return CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, stagingBuffer, stagingMemory,
										&stagingMapped);
				}

				ResourceSlot* Lookup(RenderHandle handle, ResourceKind kind)
				{
					if (!handle.IsValid() || handle.id > resources.size()) return nullptr;
					ResourceSlot& slot = resources[handle.id - 1];
					if (!slot.used || slot.kind != kind || slot.generation != handle.generation) return nullptr;
					return &slot;
				}

				// Resources are destroyed after the frame that used them has been
				// submitted: the command buffer is recorded until Readback(), so a
				// texture released mid-scene must not be destroyed while recorded
				// commands still reference its view.
				struct PendingDestroy
				{
						VkImageView view = VK_NULL_HANDLE;
						VkImage image = VK_NULL_HANDLE;
						VkDeviceMemory memory = VK_NULL_HANDLE;
				};
				std::vector<PendingDestroy> pendingDestroy;
				// Number of pending-destroy items actually destroyed by
				// FlushPendingDestroy (a failed Present wait must
				// not advance this).
				uint64_t pendingDestroyFlushed = 0;

				void FlushPendingDestroy()
				{
					pendingDestroyFlushed += pendingDestroy.size() + pendingBuffers.size() +
											 pendingFramebuffers.size() + pendingPools.size();
					// Quarantined view/image/memory items retired by this proven
					// wait. Static so teardown tests can observe it after
					// the backend instance is gone.
					g_quarantineRetired += pendingDestroy.size();
					for (const PendingDestroy& item : pendingDestroy)
					{
						if (item.view) vkDestroyImageView(device, item.view, nullptr);
						if (item.image) vkDestroyImage(device, item.image, nullptr);
						if (item.memory) vkFreeMemory(device, item.memory, nullptr);
					}
					pendingDestroy.clear();
					for (const PendingBuffer& item : pendingBuffers)
					{
						if (item.buffer) vkDestroyBuffer(device, item.buffer, nullptr);
						if (item.memory) vkFreeMemory(device, item.memory, nullptr);
					}
					pendingBuffers.clear();
					for (VkFramebuffer fb : pendingFramebuffers)
						vkDestroyFramebuffer(device, fb, nullptr);
					pendingFramebuffers.clear();
					bool destroyedPool = false;
					for (VkDescriptorPool pool : pendingPools)
					{
						vkDestroyDescriptorPool(device, pool, nullptr);
						++descPoolsDestroyed;
						destroyedPool = true;
					}
					pendingPools.clear();
					if (destroyedPool) LogDescPoolAccount("flush");
				}

				void DestroySlot(ResourceSlot& slot)
				{
					if (slot.kind == ResourceKind::Texture)
					{
						DropFramebuffersForView(slot.texture.view);
						pendingDestroy.push_back({slot.texture.view, slot.texture.image, slot.texture.memory});
						slot.texture = TextureResource{};
					}
					else
					{
						DropFramebuffersForView(slot.depth.view);
						pendingDestroy.push_back({slot.depth.view, slot.depth.image, slot.depth.memory});
						slot.depth = DepthResource{};
					}
					slot.used = false;
					++slot.generation;
				}

				// Returns true when the device, its children and the instance
				// are released. Returns false when the idle wait did not prove
				// completion: nothing is retired and the caller keeps this
				// owner alive. `drainRetry` marks the later wait from
				// DrainRetainedQuarantine, not a new teardown.
				bool DestroyAll(bool drainRetry = false)
				{
					// Device-level objects first; the instance and the surface are
					// released even when device creation failed half-way.
					if (device)
					{
						VkResult idleResult = vkDeviceWaitIdle(device);
						if (idleResult == VK_SUCCESS && VkFault("destroy_idle_fail"))
						{
							std::fprintf(stderr, "[VK] DestroyAll: idle wait failed (fault injected)\n");
							idleResult = VK_ERROR_OUT_OF_HOST_MEMORY;
						}
						else if (idleResult == VK_SUCCESS && VkFault("destroy_idle_lost"))
						{
							std::fprintf(stderr, "[VK] DestroyAll: device lost (fault injected)\n");
							idleResult = VK_ERROR_DEVICE_LOST;
						}
						if (idleResult != VK_SUCCESS && idleResult != VK_ERROR_DEVICE_LOST)
						{
							// The idle wait did not prove completion and the
							// failure is not DEVICE_LOST: destroying or freeing
							// objects that may still be in flight is unsafe
							// Retire nothing; the destructor moves this
							// owner into the retained-quarantine registry
							// so it stays reachable and drainable.
							std::fprintf(stderr, "[VK] DestroyAll: vkDeviceWaitIdle failed: %d; "
										 "completion unproven, retiring nothing\n",
										 (int)idleResult);
							frameFailed = true;
							completionUnproven = true;
							if (!drainRetry) ++g_teardownUnproven;
							g_teardownPendingRemaining = pendingDestroy.size() + pendingBuffers.size() +
														 pendingFramebuffers.size() + pendingPools.size();
							return false;
						}
						if (idleResult == VK_ERROR_DEVICE_LOST)
						{
							// Device loss is completion-equivalent: no work
							// remains in flight, so the normal teardown proceeds.
							std::fprintf(stderr, "[VK] DestroyAll: vkDeviceWaitIdle device lost; "
										 "completion equivalent, retiring resources\n");
							frameFailed = true;
							++g_teardownDeviceLost;
						}
						else
						{
							++g_teardownNormal;
						}
						for (auto& slot : resources)
						{
							if (slot.used) DestroySlot(slot);
						}
						resources.clear();
						if (dummyTexture.used) DestroySlot(dummyTexture);
						FlushPendingDestroy();
						for (auto& entry : pipelines) vkDestroyPipeline(device, entry.second, nullptr);
						pipelines.clear();
						for (auto& entry : dofPipelines) vkDestroyPipeline(device, entry.second, nullptr);
						dofPipelines.clear();
						dofSets.clear();
						for (auto& entry : samplers) vkDestroySampler(device, entry.second, nullptr);
						samplers.clear();
						textureSets.clear();
						if (vertModule) vkDestroyShaderModule(device, vertModule, nullptr);
						if (fragModule) vkDestroyShaderModule(device, fragModule, nullptr);
						if (dofVertModule) vkDestroyShaderModule(device, dofVertModule, nullptr);
						if (dofFragModule) vkDestroyShaderModule(device, dofFragModule, nullptr);
						for (auto& entry : framebuffers) vkDestroyFramebuffer(device, entry.second, nullptr);
						framebuffers.clear();
						for (VkFramebuffer fb : pendingFramebuffers) vkDestroyFramebuffer(device, fb, nullptr);
						pendingFramebuffers.clear();
						for (auto& entry : renderPasses) vkDestroyRenderPass(device, entry.second, nullptr);
						renderPasses.clear();
						if (ubo) { vkUnmapMemory(device, uboMemory); vkDestroyBuffer(device, ubo, nullptr); vkFreeMemory(device, uboMemory, nullptr); }
						if (vbo) { vkUnmapMemory(device, vboMemory); vkDestroyBuffer(device, vbo, nullptr); vkFreeMemory(device, vboMemory, nullptr); }
						if (stagingBuffer) { vkUnmapMemory(device, stagingMemory); vkDestroyBuffer(device, stagingBuffer, nullptr); vkFreeMemory(device, stagingMemory, nullptr); }
						if (uploadBuffer) { vkUnmapMemory(device, uploadMemory); vkDestroyBuffer(device, uploadBuffer, nullptr); vkFreeMemory(device, uploadMemory, nullptr); }
						DestroySwapchain();
						if (imageAvailable) { vkDestroySemaphore(device, imageAvailable, nullptr); imageAvailable = VK_NULL_HANDLE; }
						if (renderFinished) { vkDestroySemaphore(device, renderFinished, nullptr); renderFinished = VK_NULL_HANDLE; }
						DestroyOffscreen();
						for (VkDescriptorPool pool : pendingPools)
						{
							vkDestroyDescriptorPool(device, pool, nullptr);
							++descPoolsDestroyed;
						}
						pendingPools.clear();
						if (descriptorPool)
						{
							vkDestroyDescriptorPool(device, descriptorPool, nullptr);
							descriptorPool = VK_NULL_HANDLE;
							++descPoolsDestroyed;
						}
						LogDescPoolAccount("destroy");
						if (pipelineLayout) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
						if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
						if (setLayout1) vkDestroyDescriptorSetLayout(device, setLayout1, nullptr);
						if (dofPipelineLayout) vkDestroyPipelineLayout(device, dofPipelineLayout, nullptr);
						if (dofSetLayout) vkDestroyDescriptorSetLayout(device, dofSetLayout, nullptr);
						if (commandPool) vkDestroyCommandPool(device, commandPool, nullptr);
						vkDestroyDevice(device, nullptr);
						device = VK_NULL_HANDLE;
					}
					if (surface) { vkDestroySurfaceKHR(instance, surface, nullptr); surface = VK_NULL_HANDLE; }
					if (debugMessenger && instance)
					{
						auto destroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
							vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
						if (destroyMessenger)
							destroyMessenger(instance, debugMessenger, nullptr);
						debugMessenger = VK_NULL_HANDLE;
					}
					if (instance) vkDestroyInstance(instance, nullptr);
					instance = VK_NULL_HANDLE;
					deviceReady = false;
					g_teardownPendingRemaining = pendingDestroy.size() + pendingBuffers.size() +
												 pendingFramebuffers.size() + pendingPools.size();
					return true;
				}
		};

		VulkanRenderBackend::VulkanRenderBackend()
		{
			m_impl = new Impl();
		}

		VulkanRenderBackend::~VulkanRenderBackend()
		{
			if (!m_impl) return;
			if (!m_impl->DestroyAll())
			{
				// Unproven teardown: the device and its children
				// stay alive and owned by the process-lifetime registry
				// instead of being deleted. A later
				// Platform_ResetRenderBackend() and new instance do not
				// lose them; DrainRetainedQuarantine() finishes the
				// teardown once a wait proves completion. The transfer
				// links the live owner into an intrusive list with a
				// zero-initialized static head: no allocation,
				// no throw, no capacity limit.
				m_impl->retainedNext = RetainedHead();
				RetainedHead() = m_impl;
				m_impl = nullptr;
				return;
			}
			delete m_impl;
			m_impl = nullptr;
		}

		uint64_t VulkanRenderBackend::PendingDestroyFlushedCount() const
		{
			return m_impl ? m_impl->pendingDestroyFlushed : 0;
		}

		size_t VulkanRenderBackend::PendingDestroyPendingCount() const
		{
			if (!m_impl) return 0;
			return m_impl->pendingDestroy.size() + m_impl->pendingBuffers.size() +
				   m_impl->pendingFramebuffers.size() + m_impl->pendingPools.size();
		}

		uint64_t VulkanRenderBackend::OneTimeBuffersLeakedCount() const
		{
			return m_impl ? m_impl->oneTimeBuffersLeaked : 0;
		}

		uint64_t VulkanRenderBackend::OneTimeBuffersFreedCount() const
		{
			return m_impl ? m_impl->oneTimeBuffersFreed : 0;
		}

		size_t VulkanRenderBackend::QuarantinePendingCount() const
		{
			return m_impl ? m_impl->pendingDestroy.size() : 0;
		}

		uint64_t VulkanRenderBackend::QuarantineRetiredCount()
		{
			return g_quarantineRetired;
		}

		uint64_t VulkanRenderBackend::UploadStagingWriteCount() const
		{
			return m_impl ? m_impl->uploadStagingWrites : 0;
		}

		uint64_t VulkanRenderBackend::UploadStagingReallocCount() const
		{
			return m_impl ? m_impl->uploadStagingReallocs : 0;
		}

		uintptr_t VulkanRenderBackend::UploadStagingBufferHandle() const
		{
			return m_impl ? reinterpret_cast<uintptr_t>(m_impl->uploadBuffer) : 0;
		}

		uint64_t VulkanRenderBackend::OneTimeSubmitCount() const
		{
			return m_impl ? m_impl->oneTimeSubmits : 0;
		}

		uint64_t VulkanRenderBackend::TeardownNormalCount()
		{
			return g_teardownNormal;
		}

		uint64_t VulkanRenderBackend::TeardownDeviceLossCount()
		{
			return g_teardownDeviceLost;
		}

		uint64_t VulkanRenderBackend::TeardownUnprovenCount()
		{
			return g_teardownUnproven;
		}

		size_t VulkanRenderBackend::TeardownPendingItemsRemaining()
		{
			return g_teardownPendingRemaining;
		}

		VulkanRenderBackend::Impl*& VulkanRenderBackend::RetainedHead()
		{
			// Constant-initialized (zero-initialized) pointer: no dynamic
			// initialization, no allocation.
			static Impl* head = nullptr;
			return head;
		}

		size_t VulkanRenderBackend::RetainedQuarantineOwnerCount()
		{
			size_t count = 0;
			for (Impl* impl = RetainedHead(); impl; impl = impl->retainedNext)
				++count;
			return count;
		}

		size_t VulkanRenderBackend::RetainedQuarantinePendingCount()
		{
			size_t total = 0;
			for (Impl* impl = RetainedHead(); impl; impl = impl->retainedNext)
				total += impl->pendingDestroy.size() + impl->pendingBuffers.size() +
						 impl->pendingFramebuffers.size() + impl->pendingPools.size();
			return total;
		}

		uintptr_t VulkanRenderBackend::RetainedQuarantineDevice()
		{
			Impl* head = RetainedHead();
			return head ? reinterpret_cast<uintptr_t>(head->device) : 0;
		}

		uintptr_t VulkanRenderBackend::RetainedQuarantineImage()
		{
			for (Impl* impl = RetainedHead(); impl; impl = impl->retainedNext)
				if (!impl->pendingDestroy.empty())
					return reinterpret_cast<uintptr_t>(impl->pendingDestroy.front().image);
			return 0;
		}

		size_t VulkanRenderBackend::DrainRetainedQuarantine()
		{
			size_t drained = 0;
			Impl** link = &RetainedHead();
			while (Impl* impl = *link)
			{
				Impl* next = impl->retainedNext;
				if (impl->DestroyAll(true))
				{
					delete impl;
					*link = next;
					++drained;
				}
				else
				{
					link = &impl->retainedNext;
				}
			}
			return drained;
		}

		RenderCaps VulkanRenderBackend::Caps() const
		{
			if (!m_impl->capsLoaded)
			{
				m_impl->capsLoaded = true;
				if (m_impl->EnsureDevice())
				{
					VkPhysicalDeviceProperties props{};
					vkGetPhysicalDeviceProperties(m_impl->physicalDevice, &props);
					m_impl->caps.maxTextureSize = props.limits.maxImageDimension2D;
					m_impl->caps.dxt1 = true;
					m_impl->caps.dxt5 = true;
					m_impl->caps.twoSidedStencil = false;
					m_impl->caps.separateAlphaBlend = false;
					m_impl->caps.fixedFunction = false;
					m_impl->caps.fillModeNonSolid = m_impl->fillModeNonSolid;
				}
			}
			return m_impl->caps;
		}

		RenderHandle VulkanRenderBackend::CreateTexture()
		{
			uint32_t index = 0;
			while (index < m_impl->resources.size() && m_impl->resources[index].used) ++index;
			if (index == m_impl->resources.size()) m_impl->resources.emplace_back();
			ResourceSlot& slot = m_impl->resources[index];
			slot.used = true;
			slot.kind = ResourceKind::Texture;
			slot.texture = TextureResource{};
			++slot.generation;
			return RenderHandle{index + 1, slot.generation};
		}

		RenderHandle VulkanRenderBackend::CreateDepthStencil(uint32_t width, uint32_t height)
		{
			if (width == 0 || height == 0) return RenderHandle{0, 0};
			if (!m_impl->EnsureDevice()) return RenderHandle{0, 0};
			uint32_t index = 0;
			while (index < m_impl->resources.size() && m_impl->resources[index].used) ++index;
			if (index == m_impl->resources.size()) m_impl->resources.emplace_back();
			ResourceSlot& slot = m_impl->resources[index];
			slot.used = true;
			slot.kind = ResourceKind::DepthStencil;
			slot.depth = DepthResource{};
			++slot.generation;
			if (!m_impl->CreateImage(width, height, m_impl->depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
									 VK_IMAGE_ASPECT_DEPTH_BIT, slot.depth.image, slot.depth.memory, slot.depth.view))
			{
				std::fprintf(stderr, "[VK] failed to create a depth-stencil resource\n");
				slot.used = false;
				slot.depth = DepthResource{};
				++slot.generation;
				return RenderHandle{0, 0};
			}
			slot.depth.width = width;
			slot.depth.height = height;
			slot.depth.layout = VK_IMAGE_LAYOUT_UNDEFINED;
			return RenderHandle{index + 1, slot.generation};
		}

		RenderHandle VulkanRenderBackend::CreateDepthTexture(uint32_t width, uint32_t height)
		{
			if (width == 0 || height == 0) return RenderHandle{0, 0};
			if (!m_impl->EnsureDevice()) return RenderHandle{0, 0};
			uint32_t index = 0;
			while (index < m_impl->resources.size() && m_impl->resources[index].used) ++index;
			if (index == m_impl->resources.size()) m_impl->resources.emplace_back();
			ResourceSlot& slot = m_impl->resources[index];
			slot.used = true;
			slot.kind = ResourceKind::DepthTexture;
			slot.depth = DepthResource{};
			++slot.generation;
			if (!m_impl->CreateImage(width, height, m_impl->depthFormat,
									 VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
									 VK_IMAGE_ASPECT_DEPTH_BIT, slot.depth.image, slot.depth.memory, slot.depth.view))
			{
				std::fprintf(stderr, "[VK] failed to create a depth texture\n");
				slot.used = false;
				slot.depth = DepthResource{};
				++slot.generation;
				return RenderHandle{0, 0};
			}
			slot.depth.width = width;
			slot.depth.height = height;
			slot.depth.layout = VK_IMAGE_LAYOUT_UNDEFINED;
			return RenderHandle{index + 1, slot.generation};
		}

		void VulkanRenderBackend::Destroy(RenderHandle handle)
		{
			if (!handle.IsValid() || handle.id > m_impl->resources.size()) return;
			ResourceSlot& slot = m_impl->resources[handle.id - 1];
			if (!slot.used || slot.generation != handle.generation) return;
			const bool isColorTarget = (m_impl->targetKind == m_impl->TargetKind::Texture ||
						   m_impl->targetKind == m_impl->TargetKind::Noop) &&
						   m_impl->targetColorId == handle.id && m_impl->targetColorGen == handle.generation;
			const bool isDepthTarget = m_impl->targetDepth == m_impl->DepthAttach::Resource &&
									   m_impl->targetDepthId == handle.id && m_impl->targetDepthGen == handle.generation;
			if (isColorTarget || isDepthTarget)
			{
				if (m_impl->renderPassActive)
					m_impl->EndRenderPassIfActive();
				m_impl->targetKind = m_impl->TargetKind::Default;
				m_impl->targetDepth = m_impl->DepthAttach::Default;
				m_impl->colorTargetFailed = false;
			}
			m_impl->DestroySlot(slot);
		}

		bool VulkanRenderBackend::UploadTextureLevel(RenderHandle texture, uint32_t level, uint32_t format,
													 uint32_t width, uint32_t height, const void* data,
													 size_t dataSize)
		{
			if (m_impl->TerminalLatched("UploadTextureLevel"))
				return false;
			ResourceSlot* slot = m_impl->Lookup(texture, ResourceKind::Texture);
			if (!slot || !data || dataSize == 0 || !m_impl->EnsureDevice())
			{
				std::fprintf(stderr, "[VK] texture upload rejected (invalid handle, empty data or no device)\n");
				return false;
			}
			// Image limits are not enforced by every driver at vkCreateImage:
			// reject an upload the device cannot hold instead of publishing an
			// unusable texture.
			const RenderCaps caps = Caps();
			if (caps.maxTextureSize && (width > caps.maxTextureSize || height > caps.maxTextureSize))
			{
				m_impl->MarkTextureFailed(texture, slot->texture);
				std::fprintf(stderr, "[VK] texture upload rejected: %ux%u exceeds maxTextureSize %u\n",
							 width, height, caps.maxTextureSize);
				return false;
			}

			std::vector<uint8_t> rgba;
			if (!ConvertTextureToRgba(format, width, height, data, dataSize, rgba))
			{
				m_impl->MarkTextureFailed(texture, slot->texture);
				std::fprintf(stderr, "[VK] unsupported texture format %u\n", (unsigned)format);
				return false;
			}

			TextureResource& tex = slot->texture;
			bool replaced = false;
			for (auto& existing : tex.levels)
			{
				if (existing.level == level)
				{
					existing.width = width;
					existing.height = height;
					existing.rgba = std::move(rgba);
					replaced = true;
					break;
				}
			}
			if (!replaced)
				tex.levels.push_back({level, width, height, std::move(rgba)});

			if (level == 0)
			{
				const bool created = !tex.image;
				if (!tex.image)
				{
					if (!m_impl->CreateImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,
											 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
											 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
											 VK_IMAGE_ASPECT_COLOR_BIT, tex.image, tex.memory, tex.view))
					{
						m_impl->MarkTextureFailed(texture, tex);
						std::fprintf(stderr, "[VK] failed to create the texture image (%ux%u)\n", width, height);
						return false;
					}
					// New image and view: any cached descriptor set for this
					// slot/generation must not survive.
					tex.viewEpoch += 1;
					tex.width = width;
					tex.height = height;
					tex.mipLevels = 1;
				}
				// Upload level 0 now so the texture is usable before FinalizeTexture.
				// When commands are already recorded in the command buffer, an
				// in-place upload would also change the texture contents seen by
				// those earlier draws: defer to FinalizeTexture, which allocates a
				// new image (snapshot) and leaves the old view alive for the
				// recorded commands.
				if (!created && m_impl->cmdRecording)
					return true;
				for (const auto& stored : tex.levels)
				{
					if (stored.level == 0)
					{
						if (!m_impl->UploadToImage(tex.image, stored.width, stored.height,
												   stored.rgba.data(), stored.rgba.size()))
						{
							// Honest failure: do not leave an uninitialised image
							// behind. The destination stays owned in the quarantine
							// (pending-destroy) list until a later proven wait
							// retires it: with unproven completion the in-flight
							// upload may still read or write it.
							m_impl->DropFramebuffersForView(tex.view);
							if (tex.view || tex.image || tex.memory)
								m_impl->pendingDestroy.push_back({tex.view, tex.image, tex.memory});
							tex.image = VK_NULL_HANDLE;
							tex.memory = VK_NULL_HANDLE;
							tex.view = VK_NULL_HANDLE;
							tex.layout = VK_IMAGE_LAYOUT_UNDEFINED;
							m_impl->MarkTextureFailed(texture, tex);
							// A retry creates a fresh image/view; the bump keeps
							// any descriptor set cached for the dead view out of
							// the cache.
							tex.viewEpoch += 1;
							std::fprintf(stderr, "[VK] texture upload command failed (destination quarantined)\n");
							return false;
						}
						tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
						tex.failed = false;
						break;
					}
				}
			}
			return true;
		}

		bool VulkanRenderBackend::FinalizeTexture(RenderHandle texture, uint32_t maxLevel)
		{
			if (m_impl->TerminalLatched("FinalizeTexture"))
				return false;
			ResourceSlot* slot = m_impl->Lookup(texture, ResourceKind::Texture);
			if (!slot) return false;
			TextureResource& tex = slot->texture;
			const bool wantMips = maxLevel > 0;
			if (!tex.image)
			{
				// Level 0 was never created (upload failure): the texture is unusable.
				tex.hasMips = wantMips;
				m_impl->MarkTextureFailed(texture, tex);
				return false;
			}
			if (!m_impl->EnsureDevice()) return false;
			const uint32_t mipLevels = maxLevel + 1;
			// A mid-frame unlock must not mutate an image that already-recorded
			// draws reference: snapshot into a fresh image view (new viewEpoch)
			// and leave the old one pending-destroy until the frame is flushed.
			const bool snapshot = m_impl->cmdRecording;
			if (tex.mipLevels != mipLevels || snapshot)
			{
				// The image was created with one level (or another chain size):
				// recreate it with the full mip chain and upload every stored
				// level.
				VkImage image = VK_NULL_HANDLE;
				VkDeviceMemory memory = VK_NULL_HANDLE;
				VkImageView view = VK_NULL_HANDLE;
				if (!m_impl->CreateImage(tex.width, tex.height, VK_FORMAT_R8G8B8A8_UNORM,
										 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
										 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
										 VK_IMAGE_ASPECT_COLOR_BIT, image, memory, view, mipLevels))
				{
					m_impl->MarkTextureFailed(texture, tex);
					std::fprintf(stderr, "[VK] failed to recreate the texture mip chain\n");
					return false;
				}
				if (!m_impl->UploadLevelsToImage(image, VK_IMAGE_LAYOUT_UNDEFINED, tex.levels, mipLevels))
				{
					// The fresh mip destination stays owned in the quarantine
					// until a proven wait retires it; the previous image
					// remains owned by the slot.
					if (view || image || memory)
						m_impl->pendingDestroy.push_back({view, image, memory});
					m_impl->MarkTextureFailed(texture, tex);
					std::fprintf(stderr, "[VK] failed to upload the texture mip chain (destination quarantined)\n");
					return false;
				}
				// The old image may still be referenced by a recorded command buffer.
				m_impl->DropFramebuffersForView(tex.view);
				m_impl->pendingDestroy.push_back({tex.view, tex.image, tex.memory});
				tex.image = image;
				tex.memory = memory;
				tex.view = view;
				tex.mipLevels = mipLevels;
				tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				tex.viewEpoch += 1;
				tex.hasMips = wantMips;
				tex.failed = false;
				return true;
			}
			tex.hasMips = wantMips;
			if (!wantMips)
			{
				tex.failed = false;
				return true;
			}
			// Same chain size: unlock may have overwritten lower mip levels, so
			// reupload every stored level into the existing image (the old code
			// returned early and kept stale lower mips).
			if (!m_impl->UploadLevelsToImage(tex.image, tex.layout, tex.levels, mipLevels))
			{
				m_impl->MarkTextureFailed(texture, tex);
				std::fprintf(stderr, "[VK] failed to reupload mip levels\n");
				return false;
			}
			tex.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			tex.failed = false;
			return true;
		}

		uintptr_t VulkanRenderBackend::GetNativeTexture(RenderHandle texture)
		{
			ResourceSlot* slot = m_impl->Lookup(texture, ResourceKind::Texture);
			return slot ? reinterpret_cast<uintptr_t>(slot->texture.image) : 0;
		}

		void VulkanRenderBackend::BindDefaultRenderTarget()
		{
			m_impl->targetKind = Impl::TargetKind::Default;
			m_impl->targetDepth = Impl::DepthAttach::Default;
			m_impl->colorTargetFailed = false;
		}

		void VulkanRenderBackend::BindRenderTarget(RenderHandle colorTexture)
		{
			ResourceSlot* slot = m_impl->Lookup(colorTexture, ResourceKind::Texture);
			if (!slot)
			{
				// Lost/invalid handle: the GL/GLES backends restore the default FBO.
				BindDefaultRenderTarget();
				return;
			}
			if (slot->texture.failed)
			{
				// A recognised texture whose upload/allocation failed: invalid
				// target, not the storage-less no-op and not the default target
				m_impl->targetKind = Impl::TargetKind::Invalid;
				m_impl->targetDepth = Impl::DepthAttach::None;
				m_impl->colorTargetFailed = true;
				return;
			}
			if (!slot->texture.image || !slot->texture.view ||
				slot->texture.width == 0 || slot->texture.height == 0)
			{
				// A colour texture without storage (never uploaded) behaves like
				// an incomplete FBO: draws and clears against it are the
				// documented no-op. Keep the binding identity so a later upload
				// failure on the same resource resolves as invalid.
				m_impl->targetKind = Impl::TargetKind::Noop;
				m_impl->targetDepth = Impl::DepthAttach::None;
				m_impl->targetColorId = colorTexture.id;
				m_impl->targetColorGen = colorTexture.generation;
				m_impl->colorTargetFailed = false;
				return;
			}
			m_impl->targetKind = Impl::TargetKind::Texture;
			m_impl->targetColorId = colorTexture.id;
			m_impl->targetColorGen = colorTexture.generation;
			m_impl->colorTargetFailed = false;
			// Colour rebind detaches the depth attachment (GL/GLES contract).
			m_impl->targetDepth = Impl::DepthAttach::None;
		}

		void VulkanRenderBackend::BindDepthStencil(RenderHandle depthStencil)
		{
			ResourceSlot* slot = m_impl->Lookup(depthStencil, ResourceKind::DepthStencil);
			if (!slot || !slot->depth.image || !slot->depth.view) return;
			m_impl->targetDepth = Impl::DepthAttach::Resource;
			m_impl->targetDepthId = depthStencil.id;
			m_impl->targetDepthGen = depthStencil.generation;
		}

		void VulkanRenderBackend::BindDepthTexture(RenderHandle depthTexture)
		{
			ResourceSlot* slot = m_impl->Lookup(depthTexture, ResourceKind::DepthTexture);
			if (!slot || !slot->depth.image || !slot->depth.view) return;
			m_impl->targetDepth = Impl::DepthAttach::Resource;
			m_impl->targetDepthId = depthTexture.id;
			m_impl->targetDepthGen = depthTexture.generation;
		}

		bool VulkanRenderBackend::PostProcessDepthOfField(RenderHandle colorTexture, RenderHandle depthTexture,
														  const DepthOfFieldParams& params,
														  uint32_t width, uint32_t height)
		{
						if (m_impl->FrameBlocked("PostProcessDepthOfField")) return false;
if (!width || !height) return false;
			if (!m_impl->EnsureDevice()) return false;
			ResourceSlot* color = m_impl->Lookup(colorTexture, ResourceKind::Texture);
			ResourceSlot* depth = m_impl->Lookup(depthTexture, ResourceKind::DepthTexture);
			if (!color || !depth || !color->texture.image || !color->texture.view ||
				!depth->depth.image || !depth->depth.view)
				return false;
			if (!m_impl->EnsureRecording()) return false;

			Impl::ResolvedTarget target;
			if (!m_impl->ResolveTarget(target) || !target.valid || target.incomplete || target.invalid) return false;
			// The scene and depth sources cannot be the destination attachments.
			if (target.colorView == color->texture.view) return false;
			if (target.depthView && target.depthView == depth->depth.view) return false;

			m_impl->EndRenderPassIfActive();
			m_impl->CmdTransitionTracked(color->texture.image, VK_IMAGE_ASPECT_COLOR_BIT, color->texture.layout,
										 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, color->texture.mipLevels);
			m_impl->CmdTransitionTracked(depth->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, depth->depth.layout,
										 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 1);
			if (!m_impl->BeginRenderPassIfNeeded()) return false;

			const VkFormat depthFmt = m_impl->curHasDepth ? m_impl->depthFormat : VK_FORMAT_UNDEFINED;
			VkPipeline pipeline = m_impl->GetDofPipeline(m_impl->curColorFormat, depthFmt);
			if (!pipeline) return false;
			VkDescriptorSet set = m_impl->GetDofSet(colorTexture, depthTexture, color->texture, depth->depth);
			if (!set) return false;

			struct DofPush
			{
				float texel[2];
				float nearZ;
				float farZ;
				float focusDistance;
				float focusRange;
				float blurRadius;
			};
			static_assert(sizeof(DofPush) == 28, "DOF push constants must match the shader block");
			DofPush push{{1.0f / (float)width, 1.0f / (float)height}, params.nearZ, params.farZ,
						 params.focusDistance, params.focusRange, params.blurRadius};

			VkCommandBuffer commandBuffer = m_impl->cmd;
			vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
			vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_impl->dofPipelineLayout,
									0, 1, &set, 0, nullptr);
			vkCmdPushConstants(commandBuffer, m_impl->dofPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
							   0, sizeof(push), &push);

			VkViewport viewport{};
			viewport.x = 0.0f;
			viewport.y = m_impl->curOnSwapchain ? (float)height : 0.0f;
			viewport.width = (float)width;
			viewport.height = m_impl->curOnSwapchain ? -(float)height : (float)height;
			viewport.minDepth = 0.0f;
			viewport.maxDepth = 1.0f;
			vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
			VkRect2D scissor{};
			scissor.offset = {0, 0};
			scissor.extent = {width, height};
			vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
			vkCmdDraw(commandBuffer, 4, 1, 0, 0);
			return true;
		}

		void VulkanRenderBackend::SetViewport(int32_t x, int32_t y, uint32_t width, uint32_t height)
		{
			m_impl->vpX = x;
			m_impl->vpY = y;
			m_impl->vpW = width;
			m_impl->vpH = height;
			if (!m_impl->EnsureDevice()) return;
			if (width == 0 || height == 0) return;
			// With a swapchain the default target is the swapchain, not the offscreen image.
			if (m_impl->swapchain) return;
			if (m_impl->targetWidth >= width && m_impl->targetHeight >= height) return;
			const uint32_t needW = std::max(width, m_impl->targetWidth);
			const uint32_t needH = std::max(height, m_impl->targetHeight);
			if (!m_impl->EnsureOffscreen(needW, needH))
			{
				// A frame is in flight: apply the resize at the next BeginFrame.
				m_impl->pendingResizeWidth = std::max(m_impl->pendingResizeWidth, needW);
				m_impl->pendingResizeHeight = std::max(m_impl->pendingResizeHeight, needH);
			}
		}

		bool VulkanRenderBackend::Clear(uint32_t flags, uint32_t color, float z, uint32_t stencil)
		{
			if (m_impl->FrameBlocked("Clear")) return false;
			if (!m_impl->EnsureDevice() || !m_impl->EnsureRecording())
			{
				std::fprintf(stderr, "[VK] Clear failed: device or command buffer unavailable\n");
				return false;
			}
			if (!m_impl->BeginRenderPassIfNeeded())
			{
				// Expected during device creation (no target yet) and for a seam
				// texture without storage (documented no-op target): neither is
				// a failure. Failed allocations and invalid setups fail.
				if (m_impl->AwaitingFirstTarget() || m_impl->BoundTargetNoop()) return true;
				std::fprintf(stderr, "[VK] Clear failed: no renderable target (render pass setup)\n");
				return false;
			}

			VkClearAttachment attachments[2]{};
			uint32_t count = 0;
			if (flags & D3DCLEAR_TARGET)
			{
				attachments[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				attachments[count].colorAttachment = 0;
				attachments[count].clearValue.color.float32[0] = ((color >> 16) & 0xFF) / 255.0f;
				attachments[count].clearValue.color.float32[1] = ((color >> 8) & 0xFF) / 255.0f;
				attachments[count].clearValue.color.float32[2] = (color & 0xFF) / 255.0f;
				attachments[count].clearValue.color.float32[3] = ((color >> 24) & 0xFF) / 255.0f;
				++count;
			}
			// The depth attachment is D32_SFLOAT (no stencil aspect); a depth-only or
			// stencil-only clear with no such attachment is a no-op like GL/GLES FBOs.
			if ((flags & D3DCLEAR_ZBUFFER) && m_impl->curHasDepth)
			{
				attachments[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
				attachments[count].colorAttachment = 0;
				attachments[count].clearValue.depthStencil.depth = z;
				attachments[count].clearValue.depthStencil.stencil = (uint32_t)stencil;
				++count;
			}
			if (count == 0) return true;
			VkClearRect rect{};
			rect.rect.offset = {0, 0};
			rect.rect.extent = {m_impl->curWidth, m_impl->curHeight};
			rect.baseArrayLayer = 0;
			rect.layerCount = 1;
			vkCmdClearAttachments(m_impl->cmd, count, attachments, 1, &rect);
			return true;
		}

		bool VulkanRenderBackend::BeginFrame()
		{
			if (!m_impl->EnsureDevice())
			{
				std::fprintf(stderr, "[VK] BeginFrame failed: no device\n");
				return false;
			}
			if (m_impl->FrameBlocked("BeginFrame")) return false;
			// A previous frame may have been recorded without a Present (e.g. the
			// device's initial Clear): close it so the command buffer is free.
			if (m_impl->renderPassActive)
				m_impl->EndRenderPassIfActive();
			if (m_impl->cmdRecording)
			{
				if (vkEndCommandBuffer(m_impl->cmd) != VK_SUCCESS)
				{
					m_impl->cmdRecording = false;
					m_impl->frameFailed = true;
					std::fprintf(stderr, "[VK] BeginFrame failed: vkEndCommandBuffer (frame drain)\n");
					return false;
				}
				m_impl->cmdRecording = false;
				VkSubmitInfo submit{};
				submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
				submit.commandBufferCount = 1;
				submit.pCommandBuffers = &m_impl->cmd;
				const VkResult submitResult = vkQueueSubmit(m_impl->queue, 1, &submit, VK_NULL_HANDLE);
				const VkResult waitResult = submitResult == VK_SUCCESS ? vkQueueWaitIdle(m_impl->queue) : submitResult;
				bool drainFault = false;
				if (submitResult == VK_SUCCESS && waitResult == VK_SUCCESS && VkFault("drain_wait"))
				{
					std::fprintf(stderr, "[VK] BeginFrame drain wait failed (fault injected)\n");
					drainFault = true;
				}
				if (submitResult != VK_SUCCESS || waitResult != VK_SUCCESS || drainFault)
				{
					// A failed drain means the frame did not retire: latch the
					// failure so no frame rewinds the rings or reuses the command
					// buffer until teardown.
					m_impl->frameFailed = true;
					if (!drainFault)
						std::fprintf(stderr, "[VK] BeginFrame failed: frame drain submit=%d wait=%d\n",
								 (int)submitResult, (int)waitResult);
					return false;
				}
				// The queue is idle after the drain: this is the frame idle
				// point for the headless path too, so retired descriptor pools
				// (and other pending resources) are destroyed here. Without
				// this flush a headless session that never calls Readback
				// accumulated one retired pool per frame.
				m_impl->FlushPendingDestroy();
			}
			// The uniform and vertex rings are per-frame scratch: rewind them
			// before this frame records anything. Invariant: every path that
			// ends a frame drains the queue (Present() and Readback() both end
			// in vkQueueWaitIdle, SubmitOneTime() waits too, and a frame still
			// recorded was just submitted and waited above), so no in-flight
			// command buffer still reads the previous frame's slots.
			if (!m_impl->cmdRecording)
			{
				m_impl->uboUsed = 0;
				m_impl->vboUsed = 0;
			}
			// A deferred default-target resize (requested while a frame was being
			// recorded) is applied here, between frames.
			if (!m_impl->renderPassActive && !m_impl->cmdRecording &&
				(m_impl->pendingResizeWidth > m_impl->targetWidth ||
				 m_impl->pendingResizeHeight > m_impl->targetHeight))
			{
				const uint32_t needW = std::max(m_impl->pendingResizeWidth, m_impl->targetWidth);
				const uint32_t needH = std::max(m_impl->pendingResizeHeight, m_impl->targetHeight);
				if (m_impl->EnsureOffscreen(needW, needH))
				{
					m_impl->pendingResizeWidth = 0;
					m_impl->pendingResizeHeight = 0;
				}
			}
			// Every frame starts on the default target (backbuffer/swapchain).
			m_impl->targetKind = Impl::TargetKind::Default;
			m_impl->targetDepth = Impl::DepthAttach::Default;
			m_impl->colorTargetFailed = false;
			if (!m_impl->swapchain) return true;
			// A window resize changes the surface's current extent: recreate the
			// swapchain before acquiring, not only when acquire reports it. The
			// frame was drained above, so nothing is recording here.
			if (!m_impl->swapchainDirty && m_impl->surface && m_impl->swapExtent.width && m_impl->swapExtent.height)
			{
				VkSurfaceCapabilitiesKHR caps{};
				if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_impl->physicalDevice, m_impl->surface, &caps) == VK_SUCCESS &&
					caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.height != 0xFFFFFFFFu &&
					(caps.currentExtent.width != m_impl->swapExtent.width || caps.currentExtent.height != m_impl->swapExtent.height))
					m_impl->swapchainDirty = true;
			}
			if (m_impl->swapchainDirty && !m_impl->RecreateSwapchain())
			{
				std::fprintf(stderr, "[VK] BeginFrame failed: swapchain recreation failed\n");
				return false;
			}

			uint32_t index = 0;
			VkResult result;
			static bool s_outOfDateFaultFired = false;
			static bool s_acquireFailFaultFired = false;
			if (!s_outOfDateFaultFired &&
				(VkFault("acquire_out_of_date") || VkFault("acquire_retry_fail")))
			{
				s_outOfDateFaultFired = true;
				std::fprintf(stderr, "[VK] swapchain acquire OUT_OF_DATE (fault injected)\n");
				result = VK_ERROR_OUT_OF_DATE_KHR;
			}
			else if (!s_acquireFailFaultFired && VkFault("acquire_fail"))
			{
				// Injected acquire failure is classified by the production
				// result check below: the same path handles real errors.
				s_acquireFailFaultFired = true;
				std::fprintf(stderr, "[VK] swapchain acquire failed (fault injected)\n");
				result = VK_ERROR_DEVICE_LOST;
			}
			else
			{
				result = vkAcquireNextImageKHR(m_impl->device, m_impl->swapchain, UINT64_MAX,
											   m_impl->imageAvailable, VK_NULL_HANDLE, &index);
				static bool s_acquireRealFaultFired = false;
				if (result == VK_SUCCESS && !s_acquireRealFaultFired && VkFault("acquire_real_fail"))
				{
					// Seam on the real call path (not the pre-call hook): the
					// real vkAcquireNextImageKHR ran and its result is failed
					// through the same classifier.
					s_acquireRealFaultFired = true;
					std::fprintf(stderr, "[VK] swapchain acquire failed after the real call (fault injected)\n");
					result = VK_ERROR_DEVICE_LOST;
				}
			}
			if (result == VK_ERROR_OUT_OF_DATE_KHR)
			{
				// Recreate while nothing is being recorded: the acquire runs
				// before the command buffer is started for this frame, so
				// RecreateSwapchain() is allowed to run here.
				m_impl->swapchainDirty = true;
				if (m_impl->cmdRecording || m_impl->renderPassActive)
				{
					std::fprintf(stderr, "[VK] BeginFrame failed: swapchain out of date while recording\n");
					m_impl->frameFailed = true;
					return false;
				}
				if (!m_impl->RecreateSwapchain())
				{
					std::fprintf(stderr, "[VK] BeginFrame failed: swapchain recreation failed\n");
					return false;
				}
				result = vkAcquireNextImageKHR(m_impl->device, m_impl->swapchain, UINT64_MAX,
											   m_impl->imageAvailable, VK_NULL_HANDLE, &index);
				static bool s_retryFaultFired = false;
				if (result == VK_SUCCESS && !s_retryFaultFired && VkFault("acquire_retry_fail"))
				{
					// OUT_OF_DATE retry failure goes through the same
					// classifier and latch.
					s_retryFaultFired = true;
					std::fprintf(stderr, "[VK] swapchain reacquire failed after the real call (fault injected)\n");
					result = VK_ERROR_DEVICE_LOST;
				}
			}
			if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
			{
				// Every acquire failure (injected or real, including the
				// OUT_OF_DATE retry and DEVICE_LOST) latches the frame so no
				// further frame is submitted until teardown.
				std::fprintf(stderr, "[VK] BeginFrame failed: swapchain acquire %d\n", (int)result);
				m_impl->frameFailed = true;
				return false;
			}
			// Recording starts after a successful acquire: an out-of-date
			// reacquire never finds the command buffer in flight.
			static bool s_recordFailFired = false;
			const bool injectRecordFail = !s_recordFailFired && VkFault("record_fail");
			if (injectRecordFail) s_recordFailFired = true;
			if (injectRecordFail || !m_impl->EnsureRecording())
			{
				// The image is acquired and imageAvailable is signalled: track
				// the acquired image and consume the semaphore before failing
				// Or latch if recovery itself fails.
				m_impl->swapImageIndex = index;
				m_impl->swapAcquired = true;
				m_impl->presenting = true;
				const bool recovered = m_impl->RecoverAcquiredImage();
				if (!recovered) m_impl->frameFailed = true;
				std::fprintf(stderr, "[VK] BeginFrame failed: command buffer unavailable\n");
				return false;
			}

			m_impl->swapImageIndex = index;
			m_impl->swapAcquired = true;
			m_impl->presenting = true;
			m_impl->curColorImage = m_impl->swapImages[index];
			m_impl->curColorView = m_impl->swapViews[index];
			m_impl->curBgra = m_impl->swapFormat == VK_FORMAT_B8G8R8A8_UNORM ||
							  m_impl->swapFormat == VK_FORMAT_B8G8R8A8_SRGB;
			m_impl->curWidth = m_impl->swapExtent.width;
			m_impl->curHeight = m_impl->swapExtent.height;
			m_impl->curOnSwapchain = true;
			m_impl->curHasDepth = m_impl->swapDepthView != VK_NULL_HANDLE;
			m_impl->curColorFormat = m_impl->swapFormat;
			m_impl->curColorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			m_impl->renderPassActive = false;
			// The acquire semaphore is waited at COLOR_ATTACHMENT_OUTPUT in
			// every submission consuming imageAvailable (Present and WSI
			// Readback): the transition's source scope must include that stage
			// so the layout transition is ordered after acquisition.
			m_impl->CmdTransition(m_impl->cmd, m_impl->curColorImage, VK_IMAGE_ASPECT_COLOR_BIT,
								  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
								  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
								  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
			return true;
		}

		bool VulkanRenderBackend::Present()
		{
			if (!m_impl->EnsureDevice()) return false;
			if (m_impl->FrameBlocked("Present")) return false;
			if (!m_impl->swapchain || !m_impl->swapAcquired)
			{
				// Headless/unattached target: nothing to present is not a failure.
				if (m_impl->cmdRecording)
					m_impl->EndRenderPassIfActive();
				return true;
			}

			m_impl->EndRenderPassIfActive();
			VkImage image = m_impl->swapImages[m_impl->swapImageIndex];

			if (m_impl->cmdRecording)
			{
				m_impl->CmdTransition(m_impl->cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
									  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
									  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0,
									  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
				if (vkEndCommandBuffer(m_impl->cmd) != VK_SUCCESS)
				{
					std::fprintf(stderr, "[VK] vkEndCommandBuffer failed\n");
					m_impl->frameFailed = true;
					return false;
				}
				m_impl->cmdRecording = false;
				VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				VkSubmitInfo submit{};
				submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
				submit.waitSemaphoreCount = 1;
				submit.pWaitSemaphores = &m_impl->imageAvailable;
				submit.pWaitDstStageMask = &waitStage;
				submit.commandBufferCount = 1;
				submit.pCommandBuffers = &m_impl->cmd;
				submit.signalSemaphoreCount = 1;
				submit.pSignalSemaphores = &m_impl->renderFinished;
				if (vkQueueSubmit(m_impl->queue, 1, &submit, VK_NULL_HANDLE) != VK_SUCCESS)
				{
					std::fprintf(stderr, "[VK] vkQueueSubmit (present) failed\n");
					m_impl->frameFailed = true;
					return false;
				}
			}
			else
			{
				// Readback already submitted the frame; move the image to the
				// present layout in a one-time command buffer.
				if (!m_impl->SubmitOneTime([&](VkCommandBuffer c) {
						m_impl->CmdTransition(c, image, VK_IMAGE_ASPECT_COLOR_BIT,
											  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
											  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0,
											  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
					}))
				{
					std::fprintf(stderr, "[VK] Present failed: swapchain image transition\n");
					m_impl->swapAcquired = false;
					m_impl->presenting = false;
					m_impl->frameFailed = true;
					return false;
				}
			}

			VkPresentInfoKHR present{};
			present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
			present.waitSemaphoreCount = 1;
			present.pWaitSemaphores = &m_impl->renderFinished;
			present.swapchainCount = 1;
			present.pSwapchains = &m_impl->swapchain;
			present.pImageIndices = &m_impl->swapImageIndex;
			VkResult result = vkQueuePresentKHR(m_impl->queue, &present);
			const bool outOfDate = result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR;
			if (outOfDate)
				m_impl->swapchainDirty = true;
			VkResult waitResult = vkQueueWaitIdle(m_impl->queue);
			if (waitResult == VK_SUCCESS && VkFault("present_wait"))
			{
				std::fprintf(stderr, "[VK] Present wait failed (fault injected)\n");
				waitResult = VK_ERROR_DEVICE_LOST;
			}
			m_impl->swapAcquired = false;
			m_impl->presenting = false;
			if (waitResult != VK_SUCCESS)
			{
				// Check the wait BEFORE destroying pending resources: with the
				// queue state unknown nothing may be proven retired.
				std::fprintf(stderr, "[VK] Present wait failed: %d\n", (int)waitResult);
				m_impl->frameFailed = true;
				return false;
			}
			if (result != VK_SUCCESS && !outOfDate)
			{
				// Out-of-date/suboptimal are expected swapchain states (recreated
				// next BeginFrame); any other present result is a real failure.
				std::fprintf(stderr, "[VK] vkQueuePresentKHR failed: %d\n", (int)result);
				m_impl->frameFailed = true;
				return false;
			}
			m_impl->FlushPendingDestroy();
			return true;
		}

		bool VulkanRenderBackend::AttachSurface(void* nativeSurface, uint32_t width, uint32_t height)
		{
			if (!nativeSurface) return false;
			m_impl->surface = reinterpret_cast<VkSurfaceKHR>(nativeSurface);
			m_impl->swapWidth = width;
			m_impl->swapHeight = height;
			if (!m_impl->EnsureDevice()) return false;
			if (!m_impl->imageAvailable)
			{
				VkSemaphoreCreateInfo semInfo{};
				semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
				if (vkCreateSemaphore(m_impl->device, &semInfo, nullptr, &m_impl->imageAvailable) != VK_SUCCESS ||
					vkCreateSemaphore(m_impl->device, &semInfo, nullptr, &m_impl->renderFinished) != VK_SUCCESS)
				{
					std::fprintf(stderr, "[VK] failed to create the present semaphores\n");
					return false;
				}
			}
			return m_impl->CreateSwapchain(width, height);
		}

		void* VulkanRenderBackend::GetNativeInstance(const char* const* extensions, uint32_t count)
		{
			if (extensions && count)
			{
				for (uint32_t i = 0; i < count; ++i)
				{
					if (extensions[i])
						m_impl->instanceExtensions.push_back(extensions[i]);
				}
			}
			if (!m_impl->EnsureInstance()) return nullptr;
			return m_impl->instance;
		}

		void VulkanRenderBackend::BindStageTexture(uint32_t, RenderHandle)
		{
		}

		void VulkanRenderBackend::ApplyState(const RenderState& state)
		{
			m_impl->pendingState = state;
			m_impl->hasPendingState = true;
		}

		bool VulkanRenderBackend::Draw(const DrawCall& call)
		{
			// Mirror the desktop GL backend's stage-1 specular split: the base
			// draw runs without stage 1, then an additive glow pass renders the
			// sphere-map texture weighted by the base alpha. The texture-factor
			// alpha gates the glow pass exactly like GL's Draw().
			const ResourceSlot* sphereMap = m_impl->Lookup(call.state.textures[1], ResourceKind::Texture);
			const bool specularAdd = sphereMap && sphereMap->texture.image &&
									 call.state.stages[1].colorOp == D3DTOP_MODULATEALPHA_ADDCOLOR;
			if (!specularAdd)
				return DrawOnce(call, call.state, true);

			RenderState baseState = call.state;
			baseState.stages[1].colorOp = D3DTOP_DISABLE;
			baseState.stages[1].alphaOp = D3DTOP_DISABLE;
			const bool baseOk = DrawOnce(call, baseState, true);

			if ((call.state.textureFactor >> 24) == 0)
				return baseOk;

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
			return DrawOnce(call, glowState, false) && baseOk;
		}

		bool VulkanRenderBackend::DrawOnce(const DrawCall& call, const RenderState& inputState, bool writeAlpha)
		{
			if (m_impl->FrameBlocked("Draw")) return false;
			if (!m_impl->EnsureDevice() || !m_impl->EnsureRecording())
			{
				std::fprintf(stderr, "[VK] draw dropped: device or command buffer unavailable\n");
				return false;
			}
			if (!m_impl->BeginRenderPassIfNeeded())
			{
				// Seam texture without storage as the bound target: the draw is
				// the documented no-op, not a failure. Failed allocations
				// and invalid setups fail.
				if (m_impl->BoundTargetNoop()) return true;
				std::fprintf(stderr, "[VK] draw dropped: render pass unavailable\n");
				return false;
			}
			// The façade hands the full snapshot to Draw(); ApplyState records it.
			ApplyState(inputState);
			if (!m_impl->hasPendingState) return true;
			const RenderState& state = m_impl->pendingState;

			const DWORD fvf = call.fvf;
			const uint32_t stride = call.stride;
			const uint8_t* vb = static_cast<const uint8_t*>(call.vertexData);
			if (!vb || !stride) return false;

			const uint8_t* uploadPtr = vb;
			size_t vertexCount = 0;
			if (call.indexData)
			{
				uint32_t maxIndex = 0;
				if (call.index32)
				{
					const uint32_t* indices = static_cast<const uint32_t*>(call.indexData);
					for (uint32_t i = 0; i < call.indexCount; ++i) maxIndex = std::max(maxIndex, indices[i]);
				}
				else
				{
					const uint16_t* indices = static_cast<const uint16_t*>(call.indexData);
					for (uint32_t i = 0; i < call.indexCount; ++i) maxIndex = std::max(maxIndex, (uint32_t)indices[i]);
				}
				vertexCount = (size_t)maxIndex + 1;
			}
			else
			{
				uploadPtr = vb + (size_t)call.startVertex * stride;
				vertexCount = call.vertexCount;
			}
			if (vertexCount == 0) return true;

			// Ring capacity: grow the per-frame rings instead of dropping the draw
			// A failed grow is an honest draw failure.
			const uint32_t vertexBytes = (uint32_t)(vertexCount * stride);
			if (m_impl->vboUsed + vertexBytes > m_impl->vboCapacity)
			{
				if (!m_impl->GrowVbo(m_impl->vboUsed + vertexBytes))
					return false;
			}
			if (m_impl->uboUsed >= m_impl->uboSlots)
			{
				if (!m_impl->GrowUbo())
					return false;
			}

			// Vertex data.
			const uint32_t vboOffset = m_impl->vboUsed;
			std::memcpy(static_cast<uint8_t*>(m_impl->vboMapped) + vboOffset, uploadPtr, vertexBytes);
			m_impl->vboUsed += AlignUp(vertexBytes, 4);

			// Uniform block.
			const uint32_t uboSlot = m_impl->uboUsed++;
			FrameData frame{};
			const bool flipY = state.inRenderTarget && !m_impl->curOnSwapchain;
			const DWORD posType = fvf & D3DFVF_POSITION_MASK;
			bool isPerspective = false;
			if (posType == D3DFVF_XYZRHW)
			{
				// glOrtho(0, W, H, 0, -1000, 1000)
				const float l = 0.0f, r = (float)state.viewportWidth, b = (float)state.viewportHeight, t = 0.0f;
				const float n = -1000.0f, f = 1000.0f;
				std::memset(frame.proj, 0, sizeof(frame.proj));
				frame.proj[0] = 2.0f / (r - l);
				frame.proj[5] = 2.0f / (t - b);
				frame.proj[10] = -2.0f / (f - n);
				frame.proj[12] = -(r + l) / (r - l);
				frame.proj[13] = -(t + b) / (t - b);
				frame.proj[14] = -(f + n) / (f - n);
				frame.proj[15] = 1.0f;
				std::memset(frame.view, 0, sizeof(frame.view));
				frame.view[0] = frame.view[5] = frame.view[10] = frame.view[15] = 1.0f;
				std::memset(frame.world, 0, sizeof(frame.world));
				frame.world[0] = frame.world[5] = frame.world[10] = frame.world[15] = 1.0f;
			}
			else
			{
				std::memcpy(frame.proj, state.projection, sizeof(frame.proj));
				isPerspective = (frame.proj[15] == 0.0f);
				const bool isScreenOrtho = !isPerspective && (frame.proj[12] != 0.0f || frame.proj[13] != 0.0f);
				if (!isPerspective && isScreenOrtho)
				{
					const float l = -0.5f, r = (float)state.viewportWidth - 0.5f;
					const float b = (float)state.viewportHeight - 0.5f, t = -0.5f;
					const float n = -1000.0f, f = 1000.0f;
					std::memset(frame.proj, 0, sizeof(frame.proj));
					frame.proj[0] = 2.0f / (r - l);
					frame.proj[5] = 2.0f / (t - b);
					frame.proj[10] = -2.0f / (f - n);
					frame.proj[12] = -(r + l) / (r - l);
					frame.proj[13] = -(t + b) / (t - b);
					frame.proj[14] = -(f + n) / (f - n);
					frame.proj[15] = 1.0f;
				}
				std::memcpy(frame.view, state.view, sizeof(frame.view));
				std::memcpy(frame.world, state.world, sizeof(frame.world));
			}
			if (flipY)
			{
				frame.proj[1] = -frame.proj[1];
				frame.proj[5] = -frame.proj[5];
				frame.proj[9] = -frame.proj[9];
				frame.proj[13] = -frame.proj[13];
			}

			const RenderState::TextureStage& ss = state.stages[0];
			const RenderState::SamplerStage& sampler = state.samplers[0];
			const bool hasTransform = (ss.texTransformFlags & ~D3DTTFF_PROJECTED) != D3DTTFF_DISABLE;
			if (hasTransform)
				std::memcpy(frame.texMatrix, state.textureMatrices[0], sizeof(frame.texMatrix));
			else
			{
				std::memset(frame.texMatrix, 0, sizeof(frame.texMatrix));
				frame.texMatrix[0] = frame.texMatrix[5] = frame.texMatrix[10] = frame.texMatrix[15] = 1.0f;
			}

			std::memcpy(frame.primaryColor, call.primaryColor, sizeof(frame.primaryColor));
			frame.texFactor[0] = ((state.textureFactor >> 16) & 0xFF) / 255.0f;
			frame.texFactor[1] = ((state.textureFactor >> 8) & 0xFF) / 255.0f;
			frame.texFactor[2] = (state.textureFactor & 0xFF) / 255.0f;
			frame.texFactor[3] = ((state.textureFactor >> 24) & 0xFF) / 255.0f;

			const DWORD fogMode = (state.fogTableMode != D3DFOG_NONE) ? state.fogTableMode : state.fogVertexMode;
			const bool fogEnable = state.fogEnable && isPerspective && fogMode != D3DFOG_NONE &&
								   (fogMode != D3DFOG_LINEAR || state.fogEnd > state.fogStart);
			frame.fogColor[0] = ((state.fogColor >> 16) & 0xFF) / 255.0f;
			frame.fogColor[1] = ((state.fogColor >> 8) & 0xFF) / 255.0f;
			frame.fogColor[2] = (state.fogColor & 0xFF) / 255.0f;
			frame.fogColor[3] = ((state.fogColor >> 24) & 0xFF) / 255.0f;
			frame.fogParams[0] = state.fogStart;
			frame.fogParams[1] = state.fogEnd;
			frame.fogParams[2] = state.fogDensity;
			frame.fogParams[3] = fogEnable ? ((fogMode == D3DFOG_LINEAR) ? 1.0f : (fogMode == D3DFOG_EXP) ? 2.0f : 3.0f) : 0.0f;

			const bool hasColor = (fvf & D3DFVF_DIFFUSE) != 0;
			const uint32_t numTex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
			const bool hasTexCoord = numTex >= 1;
			frame.flags[0] = hasColor ? 1.0f : 0.0f;
			frame.flags[1] = hasTexCoord ? 1.0f : 0.0f;

			const ResourceSlot* texture = m_impl->Lookup(state.textures[0], ResourceKind::Texture);
			const bool stageDisabled = (ss.colorOp == D3DTOP_DISABLE && ss.alphaOp == D3DTOP_DISABLE);
			const bool useTexture = texture && texture->texture.image && !stageDisabled;
			frame.flags[2] = useTexture ? 1.0f : 0.0f;
			frame.flags[3] = state.alphaTestEnable ? 1.0f : 0.0f;
			frame.alpha[0] = (float)state.alphaFunc;
			frame.alpha[1] = state.alphaRef / 255.0f;
			// D3D9 RANGEFOGENABLE applies to vertex fog only.
			frame.alpha[2] = (state.rangeFogEnable && state.fogTableMode == D3DFOG_NONE) ? 1.0f : 0.0f;
			frame.colorOp[0] = (float)ss.colorOp;
			frame.colorOp[1] = (float)ss.colorArg1;
			frame.colorOp[2] = (float)ss.colorArg2;
			frame.colorOp[3] = (float)ss.alphaOp;
			frame.alphaOp[0] = (float)ss.alphaArg1;
			frame.alphaOp[1] = (float)ss.alphaArg2;
			frame.alphaOp[2] = (float)ss.colorArg0;
			frame.alphaOp[3] = 0.0f;

			// Texture stage 1 (the GL backend applies the first two stages).
			const RenderState::TextureStage& ss1 = state.stages[1];
			const RenderState::SamplerStage& sampler1 = state.samplers[1];
			const bool hasTransform1 = (ss1.texTransformFlags & ~D3DTTFF_PROJECTED) != D3DTTFF_DISABLE;
			if (hasTransform1)
				std::memcpy(frame.texMatrix1, state.textureMatrices[1], sizeof(frame.texMatrix1));
			else
			{
				std::memset(frame.texMatrix1, 0, sizeof(frame.texMatrix1));
				frame.texMatrix1[0] = frame.texMatrix1[5] = frame.texMatrix1[10] = frame.texMatrix1[15] = 1.0f;
			}
			const bool hasTexCoord1 = numTex >= 2;
			const ResourceSlot* texture1 = m_impl->Lookup(state.textures[1], ResourceKind::Texture);
			const bool stage1Disabled = (ss1.colorOp == D3DTOP_DISABLE && ss1.alphaOp == D3DTOP_DISABLE);
			const bool useTexture1 = texture1 && texture1->texture.image && !stage1Disabled;
			// Texcoord generation mode (D3DTSS_TEXCOORDINDEX high word) per stage.
			frame.stage0Params[0] = (float)((ss.texCoordIndex >> 16) & 0xFFFFu);
			frame.stage0Params[1] = (ss.texTransformFlags & D3DTTFF_PROJECTED) ? 1.0f : 0.0f;
			frame.stage0Params[2] = hasTransform ? 1.0f : 0.0f;
			frame.stage0Params[3] = hasTexCoord ? 1.0f : 0.0f;
			frame.stage1Params[0] = (float)((ss1.texCoordIndex >> 16) & 0xFFFFu);
			frame.stage1Params[1] = (ss1.texTransformFlags & D3DTTFF_PROJECTED) ? 1.0f : 0.0f;
			frame.stage1Params[2] = hasTransform1 ? 1.0f : 0.0f;
			frame.stage1Params[3] = useTexture1 ? 1.0f : 0.0f;
			frame.stage1ColorOp[0] = (float)ss1.colorOp;
			frame.stage1ColorOp[1] = (float)ss1.colorArg1;
			frame.stage1ColorOp[2] = (float)ss1.colorArg2;
			frame.stage1ColorOp[3] = (float)ss1.alphaOp;
			frame.stage1AlphaOp[0] = (float)ss1.alphaArg1;
			frame.stage1AlphaOp[1] = (float)ss1.alphaArg2;
			frame.stage1AlphaOp[2] = hasTexCoord1 ? 1.0f : 0.0f;
			frame.stage1AlphaOp[3] = (float)ss1.colorArg0;

			// Fixed-function lighting, mirroring GLRenderBackend::ApplyFixedFunctionLighting:
			// enabled only when lighting is on and the draw carries normals; colours are
			// clamped; light positions and directions are converted by the view matrix
			// (eye space), as GL does with the modelview active when glLightfv runs.
			const bool lightingOn = state.lighting != 0 && (state.fvf & D3DFVF_NORMAL) != 0 &&
							(posType != D3DFVF_XYZRHW) && !Platform_IsLightingDisabled();
			frame.lightFlags[0] = lightingOn ? 1.0f : 0.0f;
			frame.lightFlags[1] = state.specularEnable ? 1.0f : 0.0f;
			frame.lightFlags[2] = 0.0f;
			frame.lightFlags[3] = 0.0f;
			frame.globalAmbient[0] = ((state.ambient >> 16) & 0xFF) / 255.0f;
			frame.globalAmbient[1] = ((state.ambient >> 8) & 0xFF) / 255.0f;
			frame.globalAmbient[2] = (state.ambient & 0xFF) / 255.0f;
			frame.globalAmbient[3] = ((state.ambient >> 24) & 0xFF) / 255.0f;
			for (int c = 0; c < 3; ++c)
			{
				frame.matAmbient[c] = ClampColorL(state.material.ambient[c]);
				frame.matDiffuse[c] = ClampColorL(state.material.diffuse[c]);
				frame.matEmissive[c] = ClampColorL(state.material.emissive[c]);
				frame.matSpecular[c] = state.specularEnable ? ClampColorL(state.material.specular[c]) : 0.0f;
			}
			frame.matAmbient[3] = ClampColorL(state.material.ambient[3]);
			frame.matDiffuse[3] = ClampColorL(state.material.diffuse[3]);
			frame.matEmissive[3] = ClampColorL(state.material.emissive[3]);
			frame.matSpecular[3] = state.specularEnable ? ClampColorL(state.material.specular[3]) : 0.0f;
			frame.matPower[0] = std::min(std::max(state.material.power, 0.0f), 128.0f);
			frame.matPower[1] = 0.0f;
			frame.matPower[2] = 0.0f;
			frame.matPower[3] = 0.0f;
			for (uint32_t li = 0; li < kRenderMaxLights; ++li)
			{
				const RenderLight& L = state.lights[li];
				float* lp = frame.lightPos[li];
				float* ld = frame.lightDir[li];
				float* ldiff = frame.lightDiffuse[li];
				float* lamb = frame.lightAmbient[li];
				float* lspec = frame.lightSpecular[li];
				float* latt = frame.lightAtten[li];
				float* lpar = frame.lightParam[li];
				std::memset(lp, 0, 16);
				std::memset(ld, 0, 16);
				std::memset(ldiff, 0, 16);
				std::memset(lamb, 0, 16);
				std::memset(lspec, 0, 16);
				std::memset(latt, 0, 16);
				std::memset(lpar, 0, 16);
				if (!L.enabled || L.type == 0) continue;
				lpar[2] = 1.0f;
				lamb[0] = ClampColorL(L.ambient[0]);
				lamb[1] = ClampColorL(L.ambient[1]);
				lamb[2] = ClampColorL(L.ambient[2]);
				ldiff[0] = ClampColorL(L.diffuse[0]);
				ldiff[1] = ClampColorL(L.diffuse[1]);
				ldiff[2] = ClampColorL(L.diffuse[2]);
				lspec[0] = ClampColorL(L.specular[0]);
				lspec[1] = ClampColorL(L.specular[1]);
				lspec[2] = ClampColorL(L.specular[2]);
				if (L.type == D3DLIGHT_DIRECTIONAL)
				{
					// GL uploads -direction with w = 0; Mesa transforms it by the active
					// modelview (the view matrix) and normalizes.
					const float in[3] = {-L.direction[0], -L.direction[1], -L.direction[2]};
					float eye[3];
					TransformByView(state.view, in, 0.0f, eye);
					Normalize3L(eye);
					lp[0] = eye[0];
					lp[1] = eye[1];
					lp[2] = eye[2];
					lp[3] = 0.0f;
					latt[0] = 1.0f;
					continue;
				}
				float eyePos[3];
				TransformByView(state.view, L.position, 1.0f, eyePos);
				lp[0] = eyePos[0];
				lp[1] = eyePos[1];
				lp[2] = eyePos[2];
				lp[3] = 1.0f;
				float ca = L.attenuation[0];
				const float la = L.attenuation[1];
				const float qa = L.attenuation[2];
				if (ca == 0.0f && la == 0.0f && qa == 0.0f) ca = 1.0f;
				latt[0] = ca;
				latt[1] = la;
				latt[2] = qa;
				if (L.type == D3DLIGHT_SPOT)
				{
					// GL_SPOT_DIRECTION goes through the normal matrix, the inverse
					// transpose of the current modelview (orthonormal view -> the view
					// matrix itself), then is normalized.
					float eyeDir[3];
					TransformNormalByView(state.view, L.direction, eyeDir);
					Normalize3L(eyeDir);
					ld[0] = eyeDir[0];
					ld[1] = eyeDir[1];
					ld[2] = eyeDir[2];
					ld[3] = 1.0f;
					float cutoff = L.phi * 57.2957795f * 0.5f;
					if (cutoff < 0.5f) cutoff = 0.5f;
					if (cutoff > 90.0f) cutoff = 90.0f;
					lpar[0] = std::cos(cutoff * 3.14159265358979323846f / 180.0f);
					lpar[1] = L.falloff;
				}
			}
			ComputeNormalMatrix(state.view, state.world, frame.normalMat0, frame.normalMat1, frame.normalMat2);

			std::memcpy(static_cast<uint8_t*>(m_impl->uboMapped) + (size_t)uboSlot * m_impl->uboStride, &frame,
						sizeof(frame));

			// Pipeline.
			PipelineKey key{};
			key.blendEnable = state.alphaBlendEnable ? 1 : 0;
			key.srcBlend = state.srcBlend;
			key.dstBlend = state.destBlend;
			key.depthEnable = (state.zEnable && m_impl->curHasDepth) ? 1 : 0;
			key.depthWrite = (state.zWriteEnable && m_impl->curHasDepth) ? 1 : 0;
			key.depthFunc = state.zFunc;
			key.cullMode = state.cullMode;
			key.fillMode = state.fillMode;
			// Winding: the front-face definition has to follow the number of y mirrors
			// in effect. The projection mirrors y only for offscreen render targets
			// (a presented target keeps the projection as handed in, so the negative
			// viewport below can compensate), and the presenting viewport itself is a
			// mirror. Within the render pass the winding flips when exactly one of the
			// two applies; the desktop backend flips both together (projection + its
			// own front-face rule) and is the reference.
			key.flipWinding = ((flipY ? 1u : 0u) ^ (m_impl->curOnSwapchain ? 1u : 0u));
			key.topology = (uint32_t)ToVkTopology((D3DPRIMITIVETYPE)call.primitiveType);
			key.hasColor = hasColor ? 1 : 0;
			key.hasTexCoord = hasTexCoord ? 1 : 0;
			key.hasTexCoord1 = hasTexCoord1 ? 1 : 0;
			key.hasNormal = (fvf & D3DFVF_NORMAL) ? 1 : 0;
			key.posRHW = (posType == D3DFVF_XYZRHW) ? 1 : 0;
			key.targetFormat = m_impl->curOnSwapchain ? 1 : 0;
			key.colorFormat = (uint32_t)m_impl->curColorFormat;
			key.hasDepth = m_impl->curHasDepth ? 1 : 0;
			key.alphaWrite = writeAlpha ? 1 : 0;
			key.colorWriteMask = state.colorWriteEnable & 0xFu;
			if (!writeAlpha)
				key.colorWriteMask &= ~8u; // glow pass keeps destination alpha

			uint32_t colorOffset = 0;
			uint32_t texOffset = 0;
			uint32_t texOffset1 = 0;
			uint32_t normalOffset = 0;
			{
				size_t offset = (posType == D3DFVF_XYZRHW) ? 16 : 12;
				if (fvf & D3DFVF_NORMAL) { normalOffset = (uint32_t)offset; offset += 12; }
				if (fvf & D3DFVF_PSIZE) offset += 4;
				if (hasColor) { colorOffset = (uint32_t)offset; offset += 4; }
				// Per-vertex specular channel is skipped in the layout:
				// the client never selects D3DTA_SPECULAR in a texture
				// stage (the alias is pinned by the fvf_specular CTest scene).
				if (fvf & D3DFVF_SPECULAR) offset += 4;
				texOffset = (uint32_t)offset;
				texOffset1 = (uint32_t)offset + 8;
			}
			// The pipeline bakes the vertex binding stride and attribute
			// offsets (VUID input-07904), so they are part of the cache key.
			key.stride = stride;
			key.colorOffset = colorOffset;
			key.texOffset = texOffset;
			key.texOffset1 = texOffset1;
			key.normalOffset = normalOffset;

			VkPipeline pipeline = m_impl->GetPipeline(key, stride, colorOffset, texOffset, texOffset1, normalOffset);
			if (!pipeline)
			{
				std::fprintf(stderr, "[VK] draw dropped: no graphics pipeline\n");
				return false;
			}

			// Texture descriptor set.
			VkDescriptorSet set = VK_NULL_HANDLE;
			if (useTexture)
			{
				uint64_t samplerKey = 0;
				VkSampler vkSampler = m_impl->GetSampler(sampler.addressU, sampler.addressV, sampler.magFilter,
														 sampler.minFilter, state.textureHasMips[0],
														 sampler.borderColor, &samplerKey);
				const uint32_t slotIndex = state.textures[0].id;
				set = m_impl->GetTextureSet(slotIndex, state.textures[0].generation,
											texture->texture.viewEpoch, texture->texture, samplerKey, vkSampler);
			}
			else
			{
				uint64_t samplerKey = 0;
				VkSampler vkSampler = m_impl->GetSampler(D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_POINT,
														 D3DTEXF_POINT, false, 0, &samplerKey);
				set = m_impl->GetTextureSet(0xFFFFFFFEu, 0, m_impl->dummyTexture.texture.viewEpoch,
											m_impl->dummyTexture.texture, samplerKey, vkSampler);
			}
			if (!set)
			{
				std::fprintf(stderr, "[VK] draw dropped: texture descriptor set unavailable\n");
				return false;
			}

			// Stage 1 texture descriptor set (set 1).
			VkDescriptorSet set1 = VK_NULL_HANDLE;
			if (useTexture1)
			{
				uint64_t samplerKey1 = 0;
				VkSampler vkSampler1 = m_impl->GetSampler(sampler1.addressU, sampler1.addressV,
														  sampler1.magFilter, sampler1.minFilter,
														  state.textureHasMips[1], sampler1.borderColor, &samplerKey1);
				set1 = m_impl->GetTextureSet1(state.textures[1].id, state.textures[1].generation,
											  texture1->texture.viewEpoch, texture1->texture, samplerKey1,
											  vkSampler1);
			}
			else
			{
				uint64_t samplerKey1 = 0;
				VkSampler vkSampler1 = m_impl->GetSampler(D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_POINT,
														  D3DTEXF_POINT, false, 0, &samplerKey1);
				set1 = m_impl->GetTextureSet1(0xFFFFFFFEu, 0, m_impl->dummyTexture.texture.viewEpoch,
											  m_impl->dummyTexture.texture, samplerKey1, vkSampler1);
			}
			if (!set1)
			{
				std::fprintf(stderr, "[VK] draw dropped: stage-1 descriptor set unavailable\n");
				return false;
			}

			VkCommandBuffer cmd = m_impl->cmd;
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

			const uint32_t dynamicOffset = uboSlot * m_impl->uboStride;
			const VkDescriptorSet sets[2] = {set, set1};
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_impl->pipelineLayout, 0, 2, sets, 1,
									&dynamicOffset);

			// Positive-height viewport: the offscreen framebuffer is rendered
			// bottom-up (GL window orientation) so the rasterizer's top-left fill
			// rule matches the desktop GL golden; Readback() returns the raw
			// bottom-up rows, the same contract as the GL (glReadPixels) and GLES
			// backends. The swapchain image is presented top-down, so the
			// presenting path flips the fill with a negative-height viewport (same
			// framebuffer rectangle) and no projection flip is applied to it.
			// The swapchain image is presented top-down: the negative-height
			// viewport maps NDC y=+1 to the row that GL calls row vpY+vpH,
			// i.e. top-down row curHeight - vpY - vpH, so an offset viewport
			// lands on the same pixels headless and presented.
			VkViewport viewport{};
			viewport.x = (float)m_impl->vpX;
			viewport.y = m_impl->curOnSwapchain ? ((float)m_impl->curHeight - (float)m_impl->vpY)
												: (float)m_impl->vpY;
			viewport.width = (float)m_impl->vpW;
			viewport.height = m_impl->curOnSwapchain ? -(float)m_impl->vpH : (float)m_impl->vpH;
			viewport.minDepth = 0.0f;
			viewport.maxDepth = 1.0f;
			vkCmdSetViewport(cmd, 0, 1, &viewport);

			// Scissor: D3D9 always clips to the viewport; D3DRS_SCISSORTESTENABLE
			// with SetScissorRect intersects it further. Rect coordinates
			// use the viewport convention (bottom-up rows); the presenting target
			// converts to its top-down rows. The rect is clamped to the target
			// because Vulkan requires a non-negative scissor inside the render
			// area while D3D9 accepts negative / oversized rects.
			const int32_t targetW = (int32_t)m_impl->curWidth;
			const int32_t targetH = (int32_t)m_impl->curHeight;
			int32_t rx = m_impl->vpX;
			int32_t ry = m_impl->vpY;
			int32_t rw = (int32_t)m_impl->vpW;
			int32_t rh = (int32_t)m_impl->vpH;
			if (state.scissorTest)
			{
				const int32_t sx = state.scissor[0];
				const int32_t sy = state.scissor[1];
				const int32_t sw = state.scissor[2] > 0 ? state.scissor[2] : 0;
				const int32_t sh = state.scissor[3] > 0 ? state.scissor[3] : 0;
				const int32_t x0 = std::max(rx, sx);
				const int32_t y0 = std::max(ry, sy);
				const int32_t x1 = std::min(rx + rw, sx + sw);
				const int32_t y1 = std::min(ry + rh, sy + sh);
				rx = x0;
				ry = y0;
				rw = std::max(0, x1 - x0);
				rh = std::max(0, y1 - y0);
			}
			rx = std::min(std::max(rx, 0), targetW);
			ry = std::min(std::max(ry, 0), targetH);
			rw = std::min(std::max(rw, 0), targetW - rx);
			rh = std::min(std::max(rh, 0), targetH - ry);
			const int32_t scissorY = m_impl->curOnSwapchain ? (targetH - (ry + rh)) : ry;
			VkRect2D scissor{};
			scissor.offset = {rx, scissorY};
			scissor.extent = {(uint32_t)rw, (uint32_t)rh};
			vkCmdSetScissor(cmd, 0, 1, &scissor);

			const VkDeviceSize offset = vboOffset;
			vkCmdBindVertexBuffers(cmd, 0, 1, &m_impl->vbo, &offset);

			if (call.indexData)
			{
				// Indexed draws: upload the indices into the vertex buffer tail and
				// bind them as an index buffer (the seam carries both widths).
				const uint32_t indexBytes = call.indexCount * (call.index32 ? 4u : 2u);
				if (m_impl->vboUsed + indexBytes > m_impl->vboCapacity)
				{
					if (!m_impl->GrowVbo(m_impl->vboUsed + indexBytes))
						return false;
				}
				const uint32_t indexOffset = m_impl->vboUsed;
				std::memcpy(static_cast<uint8_t*>(m_impl->vboMapped) + indexOffset, call.indexData, indexBytes);
				m_impl->vboUsed += AlignUp(indexBytes, 4);
				vkCmdBindIndexBuffer(cmd, m_impl->vbo, indexOffset,
									 call.index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
				vkCmdDrawIndexed(cmd, call.indexCount, 1, 0, 0, 0);
			}
			else
			{
				vkCmdDraw(cmd, call.vertexCount, 1, 0, 0);
			}
			return true;
		}

		bool VulkanRenderBackend::Readback(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
										   uint32_t* outArgb)
		{
			if (m_impl->FrameBlocked("Readback")) return false;
			if (!outArgb || !width || !height) return false;
			if (!m_impl->EnsureDevice() || !m_impl->EnsureRecording()) return false;
			if (!m_impl->curColorImage) return false;
			if (x > m_impl->curWidth || y > m_impl->curHeight ||
				width > m_impl->curWidth - x || height > m_impl->curHeight - y)
				return false;

			m_impl->EndRenderPassIfActive();
			const VkDeviceSize bytes = (VkDeviceSize)width * height * 4;
			if (!m_impl->EnsureStagingBuffer(bytes)) return false;

			VkCommandBuffer cmd = m_impl->cmd;
			const VkImageLayout restoreLayout = m_impl->curColorLayout;
			VkPipelineStageFlags restoreStage = Impl::StageForLayout(restoreLayout);
			VkAccessFlags restoreAccess = Impl::AccessForLayout(restoreLayout);
			if (restoreLayout == VK_IMAGE_LAYOUT_UNDEFINED)
			{
				restoreStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
				restoreAccess = 0;
			}
			m_impl->CmdTransition(cmd, m_impl->curColorImage, VK_IMAGE_ASPECT_COLOR_BIT,
								  restoreLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
								  restoreAccess, VK_ACCESS_TRANSFER_READ_BIT,
								  restoreStage, VK_PIPELINE_STAGE_TRANSFER_BIT);
			VkBufferImageCopy region{};
			region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			region.imageSubresource.layerCount = 1;
			region.imageOffset = {(int32_t)x, (int32_t)y, 0};
			region.imageExtent = {width, height, 1};
			vkCmdCopyImageToBuffer(cmd, m_impl->curColorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
								   m_impl->stagingBuffer, 1, &region);
			m_impl->CmdTransition(cmd, m_impl->curColorImage, VK_IMAGE_ASPECT_COLOR_BIT,
								  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, restoreLayout,
								  VK_ACCESS_TRANSFER_READ_BIT, restoreAccess,
								  VK_PIPELINE_STAGE_TRANSFER_BIT, restoreStage);

			if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
			{
				std::fprintf(stderr, "[VK] Readback: vkEndCommandBuffer failed\n");
				m_impl->frameFailed = true;
				return false;
			}
			m_impl->cmdRecording = false;

			VkSubmitInfo submit{};
			submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
			submit.commandBufferCount = 1;
			submit.pCommandBuffers = &cmd;
			// The readback command buffer contains TRANSFER operations on the
			// acquired swapchain image in addition to colour-attachment work:
			// the acquire semaphore wait must gate both stages.
			VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
											 VK_PIPELINE_STAGE_TRANSFER_BIT;
			if (m_impl->presenting)
			{
				// The swapchain image was acquired: wait on its semaphore and
				// hand the frame to Present().
				submit.waitSemaphoreCount = 1;
				submit.pWaitSemaphores = &m_impl->imageAvailable;
				submit.pWaitDstStageMask = &waitStage;
				submit.signalSemaphoreCount = 1;
				submit.pSignalSemaphores = &m_impl->renderFinished;
			}
			std::fprintf(stderr, "[dbg] readback submit\n");
			VkResult submitResult = vkQueueSubmit(m_impl->queue, 1, &submit, VK_NULL_HANDLE);
			if (submitResult != VK_SUCCESS)
			{
				std::fprintf(stderr, "[VK] Readback: vkQueueSubmit failed: %d\n", (int)submitResult);
				m_impl->frameFailed = true;
				return false;
			}
			std::fprintf(stderr, "[dbg] readback wait\n");
			VkResult waitResult = vkQueueWaitIdle(m_impl->queue);
			std::fprintf(stderr, "[dbg] readback done\n");
			if (waitResult != VK_SUCCESS) { std::fprintf(stderr, "[VK] vkQueueWaitIdle failed: %d\n", (int)waitResult); m_impl->frameFailed = true; return false; }
			m_impl->FlushPendingDestroy();

			const uint8_t* pixels = static_cast<const uint8_t*>(m_impl->stagingMapped);
			const bool bgra = m_impl->curBgra;
			// Raw bottom-up rows, like glReadPixels (GL) and the GLES backend:
			// row 0 is the bottom of the frame. Callers that want top-down rows
			// (PNG writers, the client's WriteFrameToFile) flip them.
			// The presenting path draws through a negative-height viewport, so its
			// image stores the frame top-down; reverse the rows there.
			const bool flipRows = m_impl->curOnSwapchain;
			for (uint32_t row = 0; row < height; ++row)
			{
				const uint32_t srcRow = flipRows ? (height - 1 - row) : row;
				const uint8_t* src = pixels + (size_t)srcRow * width * 4;
				uint32_t* dst = outArgb + (size_t)row * width;
				for (uint32_t col = 0; col < width; ++col)
				{
					const uint8_t* p = src + col * 4;
					const uint8_t r = bgra ? p[2] : p[0];
					const uint8_t b = bgra ? p[0] : p[2];
					dst[col] = ((uint32_t)p[3] << 24) | ((uint32_t)r << 16) | ((uint32_t)p[1] << 8) | (uint32_t)b;
				}
			}
			return true;
		}

	} // namespace vk
} // namespace eterbase

#endif // OPENMT2_RENDERER_VK
