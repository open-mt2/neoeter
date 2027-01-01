// OpenGL ES 3 backend.
//
// The D3D9 compatibility façade above the renderer seam is unchanged: this
// file translates the same RenderState snapshot into GLES 3 calls. GLES has no
// fixed-function pipeline, so the fixed-function stage is emulated with one
// GLSL ES 3.00 program (vertex colour, texture stage 0 combine, alpha test,
// fog) plus the fixed-function state GLES still has (blend, depth, cull,
// viewport, clear).
//
// The desktop GL backend in ../gl/ stays the reference implementation; this
// backend is selected at configure time with -DNEOETER_RENDERER=GLES.

#if defined(OPENMT2_RENDERER_GLES)

#include "GLESRenderBackend.h"

#include <Neoeter/Platform/DirectXMathCompat.h>
#include <Neoeter/Platform/Base/ShaderSource.h>

#include <GLES3/gl3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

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
#ifndef GL_TEXTURE_MAX_LEVEL
#define GL_TEXTURE_MAX_LEVEL 0x813D
#endif

namespace eterbase
{
	namespace gles
	{
		namespace
		{

			constexpr uint32_t kAppliedStages = 1;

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

			void IdentityMatrix(float (&m)[16])
			{
				std::memset(m, 0, sizeof(m));
				m[0] = m[5] = m[10] = m[15] = 1.0f;
			}

			// Same matrix glOrtho(l, r, b, t, n, f) builds, column-major.
			void OrthoMatrix(float (&m)[16], double left, double right, double bottom, double top,
							 double nearZ, double farZ)
			{
				std::memset(m, 0, sizeof(m));
				m[0] = static_cast<float>(2.0 / (right - left));
				m[5] = static_cast<float>(2.0 / (top - bottom));
				m[10] = static_cast<float>(-2.0 / (farZ - nearZ));
				m[12] = static_cast<float>(-(right + left) / (right - left));
				m[13] = static_cast<float>(-(top + bottom) / (top - bottom));
				m[14] = static_cast<float>(-(farZ + nearZ) / (farZ - nearZ));
				m[15] = 1.0f;
			}

			inline float ClampColorL(float v)
			{
				return std::min(std::max(v, 0.0f), 1.0f);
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

			GLuint CompileShader(GLenum type, const char* source, const char* label)
			{
				GLuint shader = glCreateShader(type);
				glShaderSource(shader, 1, &source, nullptr);
				glCompileShader(shader);
				GLint compiled = 0;
				glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
				if (!compiled)
				{
					char log[1024] = {};
					glGetShaderInfoLog(shader, (GLsizei)sizeof(log), nullptr, log);
					std::fprintf(stderr, "[GLES] %s shader: %s\n", label, log);
					glDeleteShader(shader);
					return 0;
				}
				return shader;
			}

		} // namespace

		// GL error state is sticky: an error left by an earlier call must not
		// hide or fake the result of the operation being checked.
		void DrainGLErrors(const char* where)
		{
			for (GLenum e = glGetError(); e != GL_NO_ERROR; e = glGetError())
				std::fprintf(stderr, "[GLES] %s: discarded stale GL error 0x%04x\n", where, (unsigned)e);
		}

		bool CheckGLError(const char* where)
		{
			const GLenum err = glGetError();
			if (err == GL_NO_ERROR) return false;
			std::fprintf(stderr, "[GLES] %s failed: GL error 0x%04x\n", where, (unsigned)err);
			while (glGetError() != GL_NO_ERROR) {}
			return true;
		}

		GLESRenderBackend::~GLESRenderBackend()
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
			if (m_program)
			{
				glDeleteProgram(m_program);
				m_program = 0;
			}
			if (m_dofProgram)
			{
				glDeleteProgram(m_dofProgram);
				m_dofProgram = 0;
			}
			if (m_vao)
			{
				glDeleteVertexArrays(1, &m_vao);
				m_vao = 0;
			}
			if (m_vbo)
			{
				glDeleteBuffers(1, &m_vbo);
				m_vbo = 0;
			}
			if (m_ibo)
			{
				glDeleteBuffers(1, &m_ibo);
				m_ibo = 0;
			}
			if (m_framebuffer)
			{
				GLuint fbo = m_framebuffer;
				glDeleteFramebuffers(1, &fbo);
				m_framebuffer = 0;
			}
			if (m_sampler0 || m_sampler1)
			{
				GLuint samplers[2] = {m_sampler0, m_sampler1};
				glDeleteSamplers(2, samplers);
				m_sampler0 = m_sampler1 = 0;
			}
		}

		void GLESRenderBackend::EnsureSamplers()
		{
			if (m_sampler0 && m_sampler1) return;
			GLuint samplers[2] = {0, 0};
			glGenSamplers(2, samplers);
			if (samplers[0]) m_sampler0 = samplers[0];
			if (samplers[1]) m_sampler1 = samplers[1];
		}

		RenderCaps GLESRenderBackend::Caps() const
		{
			EnsureCaps();
			return m_caps;
		}

		void GLESRenderBackend::EnsureCaps() const
		{
			if (m_capsLoaded) return;
			m_capsLoaded = true;

			GLint maxTexture = 0;
			glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
			if (maxTexture < 0) maxTexture = 0;

			bool s3tc = false;
			bool borderClamp = false;
			bool mirrorClamp = false;
			GLint numExtensions = 0;
			glGetIntegerv(GL_NUM_EXTENSIONS, &numExtensions);
			for (GLint i = 0; i < numExtensions; ++i)
			{
				const char* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, (GLuint)i));
				if (!name) continue;
				if (std::strstr(name, "GL_EXT_texture_compression_s3tc"))
					s3tc = true;
				if (std::strstr(name, "GL_EXT_texture_border_clamp") ||
					std::strstr(name, "GL_OES_texture_border_clamp"))
					borderClamp = true;
				if (std::strstr(name, "GL_EXT_texture_mirror_clamp_to_edge") ||
					std::strstr(name, "GL_OES_texture_mirror_clamp_to_edge"))
					mirrorClamp = true;
			}
			m_borderClampSupported = borderClamp;
			m_mirrorClampSupported = mirrorClamp;

			m_caps.maxTextureSize = static_cast<uint32_t>(maxTexture);
			m_caps.dxt1 = s3tc;
			m_caps.dxt5 = s3tc;
			m_caps.twoSidedStencil = false;
			m_caps.separateAlphaBlend = false;
			// Shader-based emulation: the fixed-function stage is not the driver's.
			m_caps.fixedFunction = false;
			// OpenGL ES 3.0 has no polygon mode: D3DFILL_WIREFRAME / D3DFILL_POINT
			// cannot be expressed (logged once in ApplyState, drawn solid).
			m_caps.fillModeNonSolid = false;
		}

		bool GLESRenderBackend::EnsureProgram()
		{
			if (m_program) return true;
			if (m_programTried) return false;
			m_programTried = true;

			// Shader sources live in backends/gles/shaders and are resolved by
			// Neoeter::LoadShaderSource (see docs/shaders.md).
			std::string vertexSource;
			std::string fragmentSource;
			std::string shaderError;
			if (!Neoeter::LoadShaderSource("gles/fixed_function.vert", &vertexSource, &shaderError))
			{
				std::fprintf(stderr, "[GLES] vertex shader: %s\n", shaderError.c_str());
				return false;
			}
			if (!Neoeter::LoadShaderSource("gles/fixed_function.frag", &fragmentSource, &shaderError))
			{
				std::fprintf(stderr, "[GLES] fragment shader: %s\n", shaderError.c_str());
				return false;
			}

			GLuint vertexShader = CompileShader(GL_VERTEX_SHADER, vertexSource.c_str(), "vertex");
			if (!vertexShader) return false;
			GLuint fragmentShader = CompileShader(GL_FRAGMENT_SHADER, fragmentSource.c_str(), "fragment");
			if (!fragmentShader)
			{
				glDeleteShader(vertexShader);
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
				std::fprintf(stderr, "[GLES] program: %s\n", log);
				glDeleteProgram(program);
				return false;
			}

			m_program = program;
			m_uProj = glGetUniformLocation(program, "uProj");
			m_uView = glGetUniformLocation(program, "uView");
			m_uWorld = glGetUniformLocation(program, "uWorld");
			m_uTexMatrix = glGetUniformLocation(program, "uTexMatrix");
			m_uPrimaryColor = glGetUniformLocation(program, "uPrimaryColor");
			m_uHasColor = glGetUniformLocation(program, "uHasColor");
			m_uHasTexCoord = glGetUniformLocation(program, "uHasTexCoord");
			m_uFogEnable = glGetUniformLocation(program, "uFogEnable");
			m_uFogRange = glGetUniformLocation(program, "uFogRange");
			m_uFogMode = glGetUniformLocation(program, "uFogMode");
			m_uFogStart = glGetUniformLocation(program, "uFogStart");
			m_uFogEnd = glGetUniformLocation(program, "uFogEnd");
			m_uFogDensity = glGetUniformLocation(program, "uFogDensity");
			m_uFogColor = glGetUniformLocation(program, "uFogColor");
			m_uTexture = glGetUniformLocation(program, "uTexture");
			m_uUseTexture = glGetUniformLocation(program, "uUseTexture");
			m_uColorOp = glGetUniformLocation(program, "uColorOp");
			m_uColorArg0 = glGetUniformLocation(program, "uColorArg0");
			m_uColorArg1 = glGetUniformLocation(program, "uColorArg1");
			m_uColorArg2 = glGetUniformLocation(program, "uColorArg2");
			m_uAlphaOp = glGetUniformLocation(program, "uAlphaOp");
			m_uAlphaArg1 = glGetUniformLocation(program, "uAlphaArg1");
			m_uAlphaArg2 = glGetUniformLocation(program, "uAlphaArg2");
			m_uTexFactor = glGetUniformLocation(program, "uTexFactor");
			m_uAlphaTest = glGetUniformLocation(program, "uAlphaTest");
			m_uAlphaFunc = glGetUniformLocation(program, "uAlphaFunc");
			m_uAlphaRef = glGetUniformLocation(program, "uAlphaRef");
			m_uLighting = glGetUniformLocation(program, "uLighting");
			m_uSpecularEnable = glGetUniformLocation(program, "uSpecularEnable");
			m_uGlobalAmbient = glGetUniformLocation(program, "uGlobalAmbient");
			m_uMatAmbient = glGetUniformLocation(program, "uMatAmbient");
			m_uMatDiffuse = glGetUniformLocation(program, "uMatDiffuse");
			m_uMatEmissive = glGetUniformLocation(program, "uMatEmissive");
			m_uMatSpecular = glGetUniformLocation(program, "uMatSpecular");
			m_uMatPower = glGetUniformLocation(program, "uMatPower");
			m_uLightPos = glGetUniformLocation(program, "uLightPos[0]");
			m_uLightDir = glGetUniformLocation(program, "uLightDir[0]");
			m_uLightDiffuse = glGetUniformLocation(program, "uLightDiffuse[0]");
			m_uLightAmbient = glGetUniformLocation(program, "uLightAmbient[0]");
			m_uLightSpecular = glGetUniformLocation(program, "uLightSpecular[0]");
			m_uLightAtten = glGetUniformLocation(program, "uLightAtten[0]");
			m_uLightParam = glGetUniformLocation(program, "uLightParam[0]");
			m_uNormalMat0 = glGetUniformLocation(program, "uNormalMat0");
			m_uNormalMat1 = glGetUniformLocation(program, "uNormalMat1");
			m_uNormalMat2 = glGetUniformLocation(program, "uNormalMat2");
			m_uTexMatrix1 = glGetUniformLocation(program, "uTexMatrix1");
			m_uStage0Params = glGetUniformLocation(program, "uStage0Params");
			m_uStage1Params = glGetUniformLocation(program, "uStage1Params");
			m_uTexture1 = glGetUniformLocation(program, "uTexture1");
			m_uUseTexture1 = glGetUniformLocation(program, "uUseTexture1");
			m_uStage1ColorOp = glGetUniformLocation(program, "uStage1ColorOp");
			m_uStage1AlphaOp = glGetUniformLocation(program, "uStage1AlphaOp");
			m_uStage1ColorArg0 = glGetUniformLocation(program, "uStage1ColorArg0");

			glGenVertexArrays(1, &m_vao);
			glGenBuffers(1, &m_vbo);
			glGenBuffers(1, &m_ibo);
			return true;
		}

		GLESRenderBackend::ResourceSlot* GLESRenderBackend::Lookup(RenderHandle handle, ResourceKind kind)
		{
			if (!handle.IsValid() || handle.id > m_resources.size()) return nullptr;
			ResourceSlot& slot = m_resources[handle.id - 1];
			if (!slot.used || slot.kind != kind || slot.generation != handle.generation) return nullptr;
			return &slot;
		}

		RenderHandle GLESRenderBackend::CreateTexture()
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

		RenderHandle GLESRenderBackend::CreateDepthStencil(uint32_t width, uint32_t height)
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
			glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, (GLsizei)width, (GLsizei)height);
			glBindRenderbuffer(GL_RENDERBUFFER, 0);
			slot.glName = name;

			return RenderHandle{index + 1, slot.generation};
		}

		RenderHandle GLESRenderBackend::CreateDepthTexture(uint32_t width, uint32_t height)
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

		void GLESRenderBackend::Destroy(RenderHandle handle)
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

		bool GLESRenderBackend::UploadTextureLevel(RenderHandle texture, uint32_t level, uint32_t format,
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
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			if (level == 0)
			{
				slot->width = width;
				slot->height = height;
			}

			const GLsizei mipW = static_cast<GLsizei>(std::max(1u, width));
			const GLsizei mipH = static_cast<GLsizei>(std::max(1u, height));
			const D3DFORMAT fmt = static_cast<D3DFORMAT>(format);

			if (fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT5)
			{
				// GLES has no S3TC in core; the extension is reported by Caps().
				const GLenum internal = (fmt == D3DFMT_DXT1) ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
										: (fmt == D3DFMT_DXT3) ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
															   : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
				const int blockBytes = (fmt == D3DFMT_DXT1) ? 8 : 16;
				GLsizei size = (GLsizei)(std::max(1, (mipW + 3) / 4) * std::max(1, (mipH + 3) / 4) * blockBytes);
				if ((size_t)size > dataSize) size = (GLsizei)dataSize;
				glCompressedTexImage2D(GL_TEXTURE_2D, (GLint)level, internal, mipW, mipH, 0, size, data);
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
				glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
			}
			else if (fmt == D3DFMT_R5G6B5)
			{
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
				glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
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
				glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
			}
			else
			{
				// D3DFMT_A8R8G8B8: D3DCOLOR is BGRA in memory. GLES has no
				// GL_BGRA upload format in core, so swizzle to RGBA on the CPU.
				const size_t pixels = std::min((size_t)mipW * mipH, dataSize / 4);
				std::vector<uint8_t> rgba(pixels * 4);
				const uint8_t* src = static_cast<const uint8_t*>(data);
				for (size_t i = 0; i < pixels; ++i)
				{
					rgba[i * 4 + 0] = src[i * 4 + 2];
					rgba[i * 4 + 1] = src[i * 4 + 1];
					rgba[i * 4 + 2] = src[i * 4 + 0];
					// X8R8G8B8 alpha bits are undefined: D3D9 samples it opaque.
					rgba[i * 4 + 3] = (fmt == D3DFMT_X8R8G8B8) ? 255 : src[i * 4 + 3];
				}
				glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA, mipW, mipH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
			}
			// A rejected upload (size/format/out of memory) must not report
			// success: the facade keeps the texture dirty for a retry.
			const bool uploaded = !CheckGLError("UploadTextureLevel");
			NoteUploadResult(texture, *slot, uploaded);
			return uploaded;
		}

		bool GLESRenderBackend::FinalizeTexture(RenderHandle texture, uint32_t maxLevel)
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
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
			else
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			const bool finalized = !CheckGLError("FinalizeTexture");
			NoteUploadResult(texture, *slot, finalized);
			return finalized;
		}

		void GLESRenderBackend::EnsureFramebuffer()
		{
			if (!m_framebuffer)
				glGenFramebuffers(1, &m_framebuffer);
		}

		void GLESRenderBackend::EnsureDefaultFramebuffer()
		{
			// Default target = the framebuffer bound when the backend first ran
			// (0 on a window context, the harness FBO on headless EGL).
			if (m_defaultCaptured) return;
			m_defaultCaptured = true;
			GLint binding = 0;
			glGetIntegerv(GL_FRAMEBUFFER_BINDING, &binding);
			m_defaultFramebuffer = binding > 0 ? (uint32_t)binding : 0;
		}

		uintptr_t GLESRenderBackend::GetNativeTexture(RenderHandle texture)
		{
			ResourceSlot* slot = Lookup(texture, ResourceKind::Texture);
			return slot ? static_cast<uintptr_t>(slot->glName) : 0;
		}

		void GLESRenderBackend::BindDefaultRenderTarget()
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

		void GLESRenderBackend::BindRenderTarget(RenderHandle colorTexture)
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
				// Failed allocation: invalid target, not the no-op target and
				// not the default target. The invalid colour state persists
				// across depth binds until a successful colour rebind.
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
		// size mismatch) is a real target setup failure.
		void GLESRenderBackend::RefreshTargetValidity()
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
		bool GLESRenderBackend::EffectiveTargetFailed()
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

		void GLESRenderBackend::NoteUploadResult(RenderHandle texture, ResourceSlot& slot, bool ok)
		{
			slot.uploadFailed = !ok;
			if (!ok && m_boundColor.id == texture.id && m_boundColor.generation == texture.generation)
				m_colorTargetFailed = true;
		}

		void GLESRenderBackend::BindDepthStencil(RenderHandle depthStencil)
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

		void GLESRenderBackend::BindDepthTexture(RenderHandle depthTexture)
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

		bool GLESRenderBackend::EnsureDepthOfFieldProgram()
		{
			if (m_dofProgram) return true;
			if (m_dofProgramTried) return false;
			m_dofProgramTried = true;

			// ES 3.00 port of the desktop GL DOF pass (GLRenderBackend::
			// EnsureDepthOfFieldProgram): same linearised depth, circle of
			// confusion and 12-tap disc blur, same full-screen quad (the quad
			// is derived from gl_VertexID, so no vertex buffer is needed).
			// DOF sources live in backends/gles/shaders (docs/shaders.md).
			std::string vertexSource;
			std::string fragmentSource;
			std::string shaderError;
			if (!Neoeter::LoadShaderSource("gles/dof.vert", &vertexSource, &shaderError))
			{
				std::fprintf(stderr, "[GLES] DOF vertex shader: %s\n", shaderError.c_str());
				return false;
			}
			if (!Neoeter::LoadShaderSource("gles/dof.frag", &fragmentSource, &shaderError))
			{
				std::fprintf(stderr, "[GLES] DOF fragment shader: %s\n", shaderError.c_str());
				return false;
			}

			GLuint vertexShader = CompileShader(GL_VERTEX_SHADER, vertexSource.c_str(), "dof vertex");
			if (!vertexShader) return false;
			GLuint fragmentShader = CompileShader(GL_FRAGMENT_SHADER, fragmentSource.c_str(), "dof fragment");
			if (!fragmentShader)
			{
				glDeleteShader(vertexShader);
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
				std::fprintf(stderr, "[GLES] DOF program: %s\n", log);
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

		bool GLESRenderBackend::PostProcessDepthOfField(RenderHandle colorTexture, RenderHandle depthTexture,
																const DepthOfFieldParams& params, uint32_t width, uint32_t height)
		{
			if (EffectiveTargetFailed()) return false;
			EnsureDefaultFramebuffer();
			if (!EnsureDepthOfFieldProgram()) return false;

			const ResourceSlot* color = Lookup(colorTexture, ResourceKind::Texture);
			const ResourceSlot* depth = Lookup(depthTexture, ResourceKind::DepthTexture);
			if (!color || !depth || !color->glName || !depth->glName) return false;
			if (!width || !height) return false;

			// Restore the per-draw state the next ApplyState()/Draw() relies on.
			DrainGLErrors("PostProcessDepthOfField");
			GLint previousProgram = 0;
			glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
			GLint previousViewport[4] = {0, 0, 0, 0};
			glGetIntegerv(GL_VIEWPORT, previousViewport);
			GLboolean depthMask = GL_TRUE;
			glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
			const GLboolean depthTest = glIsEnabled(GL_DEPTH_TEST);
			const GLboolean blend = glIsEnabled(GL_BLEND);
			const GLboolean cull = glIsEnabled(GL_CULL_FACE);
			const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);

			glDisable(GL_DEPTH_TEST);
			glDepthMask(GL_FALSE);
			glDisable(GL_BLEND);
			glDisable(GL_CULL_FACE);
			glDisable(GL_SCISSOR_TEST);
			glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
			glViewport(0, 0, (GLsizei)width, (GLsizei)height);

			glUseProgram(m_dofProgram);
			// DOF configures filtering through texture-object parameters; a
			// sampler object left bound from a previous stage draw would override
			// them.
			glBindSampler(0, 0);
			glBindSampler(1, 0);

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

			glBindVertexArray(0);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			const bool dofOk = !CheckGLError("PostProcessDepthOfField");

			glUseProgram((GLuint)previousProgram);
			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_2D, 0);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, 0);
			glBindVertexArray(0);

			glViewport(previousViewport[0], previousViewport[1], previousViewport[2], previousViewport[3]);
			glDepthMask(depthMask);
			if (depthTest) glEnable(GL_DEPTH_TEST);
			if (blend) glEnable(GL_BLEND);
			if (cull) glEnable(GL_CULL_FACE);
			if (scissor) glEnable(GL_SCISSOR_TEST);
			return dofOk;
		}

		void GLESRenderBackend::SetViewport(int32_t x, int32_t y, uint32_t width, uint32_t height)
		{
			glViewport(x, y, (GLsizei)width, (GLsizei)height);
		}

		bool GLESRenderBackend::Clear(uint32_t flags, uint32_t color, float z, uint32_t stencil)
		{
			DrainGLErrors("Clear");
			EnsureDefaultFramebuffer();
			if (EffectiveTargetFailed())
				return false;
			if (m_targetNoop)
				return true;
			// Full-target clear, like D3D9's: the scissor rectangle and the
			// colour/depth write masks do not restrict it. glClear honours all
			// three and ApplyState leaves them active, so the scissor test is
			// switched off and the write masks opened for the clear; the saved
			// state is restored before returning so the draw state from the
			// last ApplyState is still in effect.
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
				glClearDepthf(z);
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

		bool GLESRenderBackend::BeginFrame()
		{
			EnsureDefaultFramebuffer();
			return true;
		}

		bool GLESRenderBackend::Present()
		{
			return true;
		}

		void GLESRenderBackend::BindStageTexture(uint32_t stage, RenderHandle texture)
		{
			if (stage >= kRenderMaxTextureStages) return;
			ResourceSlot* slot = Lookup(texture, ResourceKind::Texture);
			glActiveTexture(GL_TEXTURE0 + stage);
			if (slot && slot->glName)
				glBindTexture(GL_TEXTURE_2D, slot->glName);
			else
				glBindTexture(GL_TEXTURE_2D, 0);
			glActiveTexture(GL_TEXTURE0);
		}

		void GLESRenderBackend::ApplyState(const RenderState& state)
		{
			EnsureDefaultFramebuffer();
			EnsureCaps();
			EnsureSamplers();
			if (!EnsureProgram()) return;
			glUseProgram(m_program);

			// Sampler objects (ES 3.0 core) keep per-stage wrap/filter state even
			// when the same texture is bound to both units. Border clamp and
			// mirror-clamp modes are applied on the sampler when the extension is
			// present (texture-object parameters otherwise).
			auto applySampler = [&](uint32_t unit, const RenderState::SamplerStage& s, bool hasMips) {
				const bool borderU = s.addressU == D3DTADDRESS_BORDER;
				const bool borderV = s.addressV == D3DTADDRESS_BORDER;
				if ((borderU || borderV) && !m_borderClampSupported && !m_borderClampWarned)
				{
					m_borderClampWarned = true;
					std::fprintf(stderr,
								 "[GLES] texture border clamp unsupported; D3DTADDRESS_BORDER falls back to clamp\n");
				}
				if (s.addressU == D3DTADDRESS_MIRRORONCE && !m_mirrorClampSupported && !m_mirrorClampWarned)
				{
					m_mirrorClampWarned = true;
					std::fprintf(stderr,
								 "[GLES] mirror clamp-to-edge unsupported; D3DTADDRESS_MIRRORONCE falls back to clamp\n");
				}
				GLint wrapS = GL_REPEAT;
				if (s.addressU == D3DTADDRESS_CLAMP) wrapS = GL_CLAMP_TO_EDGE;
				else if (borderU) wrapS = m_borderClampSupported ? 0x812D : GL_CLAMP_TO_EDGE;
				else if (s.addressU == D3DTADDRESS_MIRROR) wrapS = 0x8370; // GL_MIRRORED_REPEAT
				else if (s.addressU == D3DTADDRESS_MIRRORONCE)
					wrapS = m_mirrorClampSupported ? 0x8743 /* GL_MIRROR_CLAMP_TO_EDGE_EXT */ : GL_CLAMP_TO_EDGE;
				GLint wrapT = GL_REPEAT;
				if (s.addressV == D3DTADDRESS_CLAMP) wrapT = GL_CLAMP_TO_EDGE;
				else if (borderV) wrapT = m_borderClampSupported ? 0x812D : GL_CLAMP_TO_EDGE;
				else if (s.addressV == D3DTADDRESS_MIRROR) wrapT = 0x8370; // GL_MIRRORED_REPEAT
				else if (s.addressV == D3DTADDRESS_MIRRORONCE)
					wrapT = m_mirrorClampSupported ? 0x8743 /* GL_MIRROR_CLAMP_TO_EDGE_EXT */ : GL_CLAMP_TO_EDGE;
				const GLint mag = (s.magFilter == D3DTEXF_POINT) ? GL_NEAREST : GL_LINEAR;
				GLint min;
				if (hasMips)
					min = (s.minFilter == D3DTEXF_POINT) ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR;
				else
					min = (s.minFilter == D3DTEXF_POINT) ? GL_NEAREST : GL_LINEAR;
				GLuint smp = (unit == 0) ? m_sampler0 : m_sampler1;
				if (smp)
				{
					glBindSampler(unit, smp);
					glSamplerParameteri(smp, GL_TEXTURE_WRAP_S, wrapS);
					glSamplerParameteri(smp, GL_TEXTURE_WRAP_T, wrapT);
					glSamplerParameteri(smp, GL_TEXTURE_MAG_FILTER, mag);
					glSamplerParameteri(smp, GL_TEXTURE_MIN_FILTER, min);
					if ((borderU || borderV) && m_borderClampSupported)
					{
						const DWORD c = s.borderColor;
						const GLfloat border[4] = {
							((c >> 16) & 0xFF) / 255.0f,
							((c >> 8) & 0xFF) / 255.0f,
							(c & 0xFF) / 255.0f,
							((c >> 24) & 0xFF) / 255.0f};
						glSamplerParameterfv(smp, 0x1004 /* GL_TEXTURE_BORDER_COLOR_EXT */, border);
					}
					return;
				}
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapS);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapT);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
				if ((borderU || borderV) && m_borderClampSupported)
				{
					const DWORD c = s.borderColor;
					const GLfloat border[4] = {
						((c >> 16) & 0xFF) / 255.0f,
						((c >> 8) & 0xFF) / 255.0f,
						(c & 0xFF) / 255.0f,
						((c >> 24) & 0xFF) / 255.0f};
					glTexParameterfv(GL_TEXTURE_2D, 0x1004 /* GL_TEXTURE_BORDER_COLOR_EXT */, border);
				}
			};

			const bool flipY = state.inRenderTarget;
			const DWORD posType = state.fvf & D3DFVF_POSITION_MASK;

			float proj[16];
			float view[16];
			float world[16];
			bool isPerspective = false;

			if (posType == D3DFVF_XYZRHW)
			{
				OrthoMatrix(proj, 0.0, (double)state.viewportWidth, (double)state.viewportHeight, 0.0,
							-1000.0, 1000.0);
				IdentityMatrix(view);
				IdentityMatrix(world);
			}
			else
			{
				std::memcpy(proj, state.projection, sizeof(proj));
				isPerspective = (proj[15] == 0.0f);
				const bool isScreenOrtho = !isPerspective && (proj[12] != 0.0f || proj[13] != 0.0f);
				if (!isPerspective && isScreenOrtho)
				{
					// 2D orthographic pipeline (UI with half-pixel texel offset),
					// matching the desktop GL backend.
					OrthoMatrix(proj, -0.5, (double)state.viewportWidth - 0.5,
								(double)state.viewportHeight - 0.5, -0.5, -1000.0, 1000.0);
				}
				std::memcpy(view, state.view, sizeof(view));
				std::memcpy(world, state.world, sizeof(world));
			}

			if (flipY)
			{
				// D3D render targets store row 0 at the top; flip clip-space Y.
				proj[1] = -proj[1];
				proj[5] = -proj[5];
				proj[9] = -proj[9];
				proj[13] = -proj[13];
			}

			glUniformMatrix4fv(m_uProj, 1, GL_FALSE, proj);
			glUniformMatrix4fv(m_uView, 1, GL_FALSE, view);
			glUniformMatrix4fv(m_uWorld, 1, GL_FALSE, world);

			// Depth test & write.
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

			// Alpha blending.
			if (state.alphaBlendEnable)
			{
				glEnable(GL_BLEND);
				glBlendFunc(ToGLBlend(state.srcBlend), ToGLBlend(state.destBlend));
			}
			else
			{
				glDisable(GL_BLEND);
			}

			// Culling. D3D's front face is clockwise in screen space.
			if (state.cullMode == D3DCULL_NONE)
			{
				glDisable(GL_CULL_FACE);
			}
			else
			{
				glEnable(GL_CULL_FACE);
				glFrontFace(flipY ? GL_CCW : GL_CW);
				glCullFace((state.cullMode == D3DCULL_CW) ? GL_FRONT : GL_BACK);
			}

			// Scissor (D3DRS_SCISSORTESTENABLE + SetScissorRect) and colour write
			// mask (D3DRS_COLORWRITEENABLE): same target convention as GL.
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
			glColorMask((state.colorWriteEnable & 1u) ? GL_TRUE : GL_FALSE,
						(state.colorWriteEnable & 2u) ? GL_TRUE : GL_FALSE,
						(state.colorWriteEnable & 4u) ? GL_TRUE : GL_FALSE,
						(state.colorWriteEnable & 8u) ? GL_TRUE : GL_FALSE);

			// Fill mode. OpenGL ES has no polygon mode: the state is accepted by
			// the D3D9 façade but cannot be applied, so say so once instead of
			// silently drawing solid (documented API exception; caps
			// fillModeNonSolid=false).
			if (state.fillMode != D3DFILL_SOLID && !m_fillModeWarned)
			{
				m_fillModeWarned = true;
				std::fprintf(stderr,
							 "[GLES] D3DFILL_%s unsupported (no polygon mode in OpenGL ES); drawing solid\n",
							 state.fillMode == D3DFILL_WIREFRAME ? "WIREFRAME" : "POINT");
			}

			// Alpha test.
			glUniform1i(m_uAlphaTest, state.alphaTestEnable ? 1 : 0);
			glUniform1i(m_uAlphaFunc, (GLint)state.alphaFunc);
			glUniform1f(m_uAlphaRef, (GLfloat)(state.alphaRef / 255.0f));

			// Fog: same enable condition as the desktop GL backend.
			const DWORD fogMode = (state.fogTableMode != D3DFOG_NONE) ? state.fogTableMode : state.fogVertexMode;
			const bool fogEnable = state.fogEnable && isPerspective && fogMode != D3DFOG_NONE &&
								   (fogMode != D3DFOG_LINEAR || state.fogEnd > state.fogStart);
			glUniform1i(m_uFogEnable, fogEnable ? 1 : 0);
			// D3D9 RANGEFOGENABLE: vertex fog uses the eye-space distance.
			glUniform1i(m_uFogRange, (state.rangeFogEnable && state.fogTableMode == D3DFOG_NONE) ? 1 : 0);
			if (fogEnable)
			{
				const int mode = (fogMode == D3DFOG_LINEAR) ? 0 : (fogMode == D3DFOG_EXP) ? 1 : 2;
				glUniform1i(m_uFogMode, mode);
				glUniform1f(m_uFogStart, state.fogStart);
				glUniform1f(m_uFogEnd, state.fogEnd);
				glUniform1f(m_uFogDensity, state.fogDensity);
				const float fogColor[4] = {
					((state.fogColor >> 16) & 0xFF) / 255.0f,
					((state.fogColor >> 8) & 0xFF) / 255.0f,
					(state.fogColor & 0xFF) / 255.0f,
					((state.fogColor >> 24) & 0xFF) / 255.0f};
				glUniform4fv(m_uFogColor, 1, fogColor);
			}

			// Texture factor.
			const float texFactor[4] = {
				((state.textureFactor >> 16) & 0xFF) / 255.0f,
				((state.textureFactor >> 8) & 0xFF) / 255.0f,
				(state.textureFactor & 0xFF) / 255.0f,
				((state.textureFactor >> 24) & 0xFF) / 255.0f};
			glUniform4fv(m_uTexFactor, 1, texFactor);

			// Texture stage 0.
			const RenderState::TextureStage& ss = state.stages[0];
			const RenderState::SamplerStage& sampler = state.samplers[0];
			const ResourceSlot* texture = Lookup(state.textures[0], ResourceKind::Texture);
			const bool stageDisabled = (ss.colorOp == D3DTOP_DISABLE && ss.alphaOp == D3DTOP_DISABLE);
			const bool useTexture = texture && texture->glName && !stageDisabled;

			glUniform1i(m_uUseTexture, useTexture ? 1 : 0);
			if (useTexture)
			{
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, texture->glName);
				glUniform1i(m_uTexture, 0);
				applySampler(0, sampler, state.textureHasMips[0]);

				glUniform1i(m_uColorOp, (GLint)ss.colorOp);
				glUniform1i(m_uColorArg0, (GLint)ss.colorArg0);
				glUniform1i(m_uColorArg1, (GLint)ss.colorArg1);
				glUniform1i(m_uColorArg2, (GLint)ss.colorArg2);
				glUniform1i(m_uAlphaOp, (GLint)ss.alphaOp);
				glUniform1i(m_uAlphaArg1, (GLint)ss.alphaArg1);
				glUniform1i(m_uAlphaArg2, (GLint)ss.alphaArg2);
			}

			// Texture matrix for stage 0 (identity unless the stage transforms).
			float texMatrix[16];
			const bool hasTransform = (ss.texTransformFlags & ~D3DTTFF_PROJECTED) != D3DTTFF_DISABLE;
			if (hasTransform)
				std::memcpy(texMatrix, state.textureMatrices[0], sizeof(texMatrix));
			else
				IdentityMatrix(texMatrix);
			glUniformMatrix4fv(m_uTexMatrix, 1, GL_FALSE, texMatrix);

			// Texcoord generation mode (D3DTSS_TEXCOORDINDEX high word) per stage.
			const uint32_t numTex = (state.fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
			const float stage0Params[4] = {
				(float)((ss.texCoordIndex >> 16) & 0xFFFFu),
				(ss.texTransformFlags & D3DTTFF_PROJECTED) ? 1.0f : 0.0f,
				hasTransform ? 1.0f : 0.0f,
				(numTex >= 1) ? 1.0f : 0.0f};
			glUniform4fv(m_uStage0Params, 1, stage0Params);

			// Texture stage 1 (the GL backend applies the first two stages).
			const RenderState::TextureStage& ss1 = state.stages[1];
			const RenderState::SamplerStage& sampler1 = state.samplers[1];
			const ResourceSlot* texture1 = Lookup(state.textures[1], ResourceKind::Texture);
			const bool stage1Disabled = (ss1.colorOp == D3DTOP_DISABLE && ss1.alphaOp == D3DTOP_DISABLE);
			const bool useTexture1 = texture1 && texture1->glName && !stage1Disabled;
			float texMatrix1[16];
			const bool hasTransform1 = (ss1.texTransformFlags & ~D3DTTFF_PROJECTED) != D3DTTFF_DISABLE;
			if (hasTransform1)
				std::memcpy(texMatrix1, state.textureMatrices[1], sizeof(texMatrix1));
			else
				IdentityMatrix(texMatrix1);
			glUniformMatrix4fv(m_uTexMatrix1, 1, GL_FALSE, texMatrix1);
			const float stage1Params[4] = {
				(float)((ss1.texCoordIndex >> 16) & 0xFFFFu),
				(ss1.texTransformFlags & D3DTTFF_PROJECTED) ? 1.0f : 0.0f,
				hasTransform1 ? 1.0f : 0.0f,
				(numTex >= 2) ? 1.0f : 0.0f};
			glUniform4fv(m_uStage1Params, 1, stage1Params);
			const float stage1ColorOp[4] = {(float)ss1.colorOp, (float)ss1.colorArg1, (float)ss1.colorArg2,
											(float)ss1.alphaOp};
			const float stage1AlphaOp[4] = {(float)ss1.alphaArg1, (float)ss1.alphaArg2, 0.0f, 0.0f};
			glUniform4fv(m_uStage1ColorOp, 1, stage1ColorOp);
			glUniform4fv(m_uStage1AlphaOp, 1, stage1AlphaOp);
			glUniform1i(m_uStage1ColorArg0, (GLint)ss1.colorArg0);
			glUniform1i(m_uUseTexture1, useTexture1 ? 1 : 0);
			if (useTexture1)
			{
				glActiveTexture(GL_TEXTURE1);
				glBindTexture(GL_TEXTURE_2D, texture1->glName);
				glUniform1i(m_uTexture1, 1);
				applySampler(1, sampler1, state.textureHasMips[1]);
				glActiveTexture(GL_TEXTURE0);
			}

			// Fixed-function lighting, mirroring GLRenderBackend::ApplyFixedFunctionLighting:
			// enabled only when lighting is on, the draw carries normals and the position is
			// not pre-transformed; colours are clamped; light positions and directions are
			// converted by the view matrix (eye space), as GL does with the modelview active
			// when glLightfv runs.
			const bool lightingOn = state.lighting != 0 && (state.fvf & D3DFVF_NORMAL) != 0 &&
										posType != D3DFVF_XYZRHW && !Platform_IsLightingDisabled();
			glUniform1i(m_uLighting, lightingOn ? 1 : 0);
			glUniform1i(m_uSpecularEnable, state.specularEnable ? 1 : 0);
			const float globalAmbient[4] = {
				((state.ambient >> 16) & 0xFF) / 255.0f,
				((state.ambient >> 8) & 0xFF) / 255.0f,
				(state.ambient & 0xFF) / 255.0f,
				((state.ambient >> 24) & 0xFF) / 255.0f};
			glUniform4fv(m_uGlobalAmbient, 1, globalAmbient);
			const float matAmbient[4] = {ClampColorL(state.material.ambient[0]), ClampColorL(state.material.ambient[1]),
										   ClampColorL(state.material.ambient[2]), ClampColorL(state.material.ambient[3])};
			const float matDiffuse[4] = {ClampColorL(state.material.diffuse[0]), ClampColorL(state.material.diffuse[1]),
										   ClampColorL(state.material.diffuse[2]), ClampColorL(state.material.diffuse[3])};
			const float matEmissive[4] = {ClampColorL(state.material.emissive[0]), ClampColorL(state.material.emissive[1]),
											ClampColorL(state.material.emissive[2]), ClampColorL(state.material.emissive[3])};
			const float matSpecular[4] = {
				state.specularEnable ? ClampColorL(state.material.specular[0]) : 0.0f,
				state.specularEnable ? ClampColorL(state.material.specular[1]) : 0.0f,
				state.specularEnable ? ClampColorL(state.material.specular[2]) : 0.0f,
				state.specularEnable ? ClampColorL(state.material.specular[3]) : 0.0f};
			const float matPower[4] = {std::min(std::max(state.material.power, 0.0f), 128.0f), 0.0f, 0.0f, 0.0f};
			glUniform4fv(m_uMatAmbient, 1, matAmbient);
			glUniform4fv(m_uMatDiffuse, 1, matDiffuse);
			glUniform4fv(m_uMatEmissive, 1, matEmissive);
			glUniform4fv(m_uMatSpecular, 1, matSpecular);
			glUniform4fv(m_uMatPower, 1, matPower);

			float lightPos[kRenderMaxLights][4] = {};
			float lightDir[kRenderMaxLights][4] = {};
			float lightDiffuse[kRenderMaxLights][4] = {};
			float lightAmbient[kRenderMaxLights][4] = {};
			float lightSpecular[kRenderMaxLights][4] = {};
			float lightAtten[kRenderMaxLights][4] = {};
			float lightParam[kRenderMaxLights][4] = {};
			for (uint32_t li = 0; li < kRenderMaxLights; ++li)
			{
				const RenderLight& L = state.lights[li];
				if (!L.enabled || L.type == 0) continue;
				lightParam[li][2] = 1.0f;
				lightAmbient[li][0] = ClampColorL(L.ambient[0]);
				lightAmbient[li][1] = ClampColorL(L.ambient[1]);
				lightAmbient[li][2] = ClampColorL(L.ambient[2]);
				lightDiffuse[li][0] = ClampColorL(L.diffuse[0]);
				lightDiffuse[li][1] = ClampColorL(L.diffuse[1]);
				lightDiffuse[li][2] = ClampColorL(L.diffuse[2]);
				lightSpecular[li][0] = ClampColorL(L.specular[0]);
				lightSpecular[li][1] = ClampColorL(L.specular[1]);
				lightSpecular[li][2] = ClampColorL(L.specular[2]);
				if (L.type == D3DLIGHT_DIRECTIONAL)
				{
					// GL uploads -direction with w = 0; Mesa transforms it by the active
					// modelview (the view matrix) and normalizes.
					const float in[3] = {-L.direction[0], -L.direction[1], -L.direction[2]};
					float eye[3];
					TransformByView(state.view, in, 0.0f, eye);
					Normalize3L(eye);
					lightPos[li][0] = eye[0];
					lightPos[li][1] = eye[1];
					lightPos[li][2] = eye[2];
					lightPos[li][3] = 0.0f;
					lightAtten[li][0] = 1.0f;
					continue;
				}
				float eyePos[3];
				TransformByView(state.view, L.position, 1.0f, eyePos);
				lightPos[li][0] = eyePos[0];
				lightPos[li][1] = eyePos[1];
				lightPos[li][2] = eyePos[2];
				lightPos[li][3] = 1.0f;
				float ca = L.attenuation[0];
				const float la = L.attenuation[1];
				const float qa = L.attenuation[2];
				if (ca == 0.0f && la == 0.0f && qa == 0.0f) ca = 1.0f;
				lightAtten[li][0] = ca;
				lightAtten[li][1] = la;
				lightAtten[li][2] = qa;
				if (L.type == D3DLIGHT_SPOT)
				{
					// GL_SPOT_DIRECTION goes through the normal matrix, the inverse transpose
					// of the current modelview (orthonormal view -> the view matrix itself).
					float eyeDir[3];
					TransformNormalByView(state.view, L.direction, eyeDir);
					Normalize3L(eyeDir);
					lightDir[li][0] = eyeDir[0];
					lightDir[li][1] = eyeDir[1];
					lightDir[li][2] = eyeDir[2];
					lightDir[li][3] = 1.0f;
					float cutoff = L.phi * 57.2957795f * 0.5f;
					if (cutoff < 0.5f) cutoff = 0.5f;
					if (cutoff > 90.0f) cutoff = 90.0f;
					lightParam[li][0] = std::cos(cutoff * 3.14159265358979323846f / 180.0f);
					lightParam[li][1] = L.falloff;
				}
			}
			glUniform4fv(m_uLightPos, kRenderMaxLights, &lightPos[0][0]);
			glUniform4fv(m_uLightDir, kRenderMaxLights, &lightDir[0][0]);
			glUniform4fv(m_uLightDiffuse, kRenderMaxLights, &lightDiffuse[0][0]);
			glUniform4fv(m_uLightAmbient, kRenderMaxLights, &lightAmbient[0][0]);
			glUniform4fv(m_uLightSpecular, kRenderMaxLights, &lightSpecular[0][0]);
			glUniform4fv(m_uLightAtten, kRenderMaxLights, &lightAtten[0][0]);
			glUniform4fv(m_uLightParam, kRenderMaxLights, &lightParam[0][0]);
			float nm0[4], nm1[4], nm2[4];
			ComputeNormalMatrix(state.view, state.world, nm0, nm1, nm2);
			glUniform4fv(m_uNormalMat0, 1, nm0);
			glUniform4fv(m_uNormalMat1, 1, nm1);
			glUniform4fv(m_uNormalMat2, 1, nm2);

			(void)kAppliedStages;
		}

		bool GLESRenderBackend::Draw(const DrawCall& call)
		{
			// Mirror the desktop GL backend's stage-1 specular split: base draw
			// without stage 1, then an additive glow pass weighted by the base
			// alpha (destination alpha masked off), gated by texture-factor alpha.
			const ResourceSlot* sphereMap = Lookup(call.state.textures[1], ResourceKind::Texture);
			const bool specularAdd = sphereMap && sphereMap->glName &&
									 call.state.stages[1].colorOp == D3DTOP_MODULATEALPHA_ADDCOLOR;
			if (!specularAdd)
				return DrawOnce(call, call.state, true);

			RenderState baseState = call.state;
			baseState.stages[1].colorOp = D3DTOP_DISABLE;
			baseState.stages[1].alphaOp = D3DTOP_DISABLE;
			bool ok = DrawOnce(call, baseState, true);

			if ((call.state.textureFactor >> 24) == 0)
				return ok;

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
			return DrawOnce(call, glowState, false) && ok;
		}

		bool GLESRenderBackend::DrawOnce(const DrawCall& call, const RenderState& state, bool writeAlpha)
		{
			if (EffectiveTargetFailed())
				return false;
			if (m_targetNoop)
				return true;
			DrainGLErrors("DrawOnce");
			if (!EnsureProgram())
			{
				// Shader link failure: the draw is dropped, report it honestly.
				if (!m_programErrorLogged)
				{
					m_programErrorLogged = true;
					std::fprintf(stderr, "[GLES] draw skipped: fixed-function program unavailable\n");
				}
				return false;
			}
			ApplyState(state);
			if (!writeAlpha)
			{
				// Glow pass: destination alpha stays untouched while the
				// state's RGB write mask applies.
				glColorMask((state.colorWriteEnable & 1u) ? GL_TRUE : GL_FALSE,
							(state.colorWriteEnable & 2u) ? GL_TRUE : GL_FALSE,
							(state.colorWriteEnable & 4u) ? GL_TRUE : GL_FALSE, GL_FALSE);
			}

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
					for (uint32_t i = 0; i < call.indexCount; ++i)
						maxIndex = std::max(maxIndex, indices[i]);
				}
				else
				{
					const uint16_t* indices = static_cast<const uint16_t*>(call.indexData);
					for (uint32_t i = 0; i < call.indexCount; ++i)
						maxIndex = std::max(maxIndex, (uint32_t)indices[i]);
				}
				vertexCount = (size_t)maxIndex + 1;
			}
			else
			{
				uploadPtr = vb + (size_t)call.startVertex * stride;
				vertexCount = call.vertexCount;
			}
			if (vertexCount == 0) return true;

			glBindVertexArray(m_vao);
			glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
			glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(vertexCount * stride), uploadPtr, GL_STREAM_DRAW);

			const DWORD posType = fvf & D3DFVF_POSITION_MASK;
			size_t offset = 0;

			glEnableVertexAttribArray(0);
			glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, (GLsizei)stride, (const void*)offset);
			offset += (posType == D3DFVF_XYZRHW) ? 16 : 12;

			size_t normalOffset = 0;
			const bool hasNormal = (fvf & D3DFVF_NORMAL) != 0;
			if (hasNormal)
			{
				normalOffset = offset;
				offset += 12;
				glEnableVertexAttribArray(3);
				glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, (GLsizei)stride, (const void*)normalOffset);
			}
			else
			{
				glDisableVertexAttribArray(3);
				glVertexAttrib3f(3, 0.0f, 0.0f, 1.0f);
			}
			if (fvf & D3DFVF_PSIZE) offset += 4;

			const bool hasColor = (fvf & D3DFVF_DIFFUSE) != 0;
			if (hasColor)
			{
				glEnableVertexAttribArray(1);
				glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)stride, (const void*)offset);
				offset += 4;
			}
			else
			{
				glDisableVertexAttribArray(1);
				glVertexAttrib4f(1, 1.0f, 1.0f, 1.0f, 1.0f);
			}

			// Per-vertex specular channel is skipped in the layout:
			// the client never selects D3DTA_SPECULAR in a texture stage
			// (the alias is pinned by the fvf_specular CTest scene).
			if (fvf & D3DFVF_SPECULAR) offset += 4;

			const uint32_t numTex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
			const bool hasTexCoord = numTex >= 1;
			if (hasTexCoord)
			{
				glEnableVertexAttribArray(2);
				glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, (GLsizei)stride, (const void*)offset);
			}
			else
			{
				glDisableVertexAttribArray(2);
				glVertexAttrib2f(2, 0.0f, 0.0f);
			}

			// Second texture coordinate set (stage 1).
			if (numTex >= 2)
			{
				glEnableVertexAttribArray(4);
				glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, (GLsizei)stride,
									  (const void*)(offset + 8));
			}
			else
			{
				glDisableVertexAttribArray(4);
				glVertexAttrib2f(4, 0.0f, 0.0f);
			}

			glUniform1i(m_uHasColor, hasColor ? 1 : 0);
			glUniform4fv(m_uPrimaryColor, 1, call.primaryColor);
			glUniform1i(m_uHasTexCoord, hasTexCoord ? 1 : 0);

			const GLenum mode = ToGLPrimitive((D3DPRIMITIVETYPE)call.primitiveType);
			if (call.indexData)
			{
				glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ibo);
				glBufferData(GL_ELEMENT_ARRAY_BUFFER,
							 (GLsizeiptr)(call.indexCount * (call.index32 ? 4 : 2)), call.indexData,
							 GL_STREAM_DRAW);
				glDrawElements(mode, (GLsizei)call.indexCount,
							   call.index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, nullptr);
				glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
			}
			else
			{
				glDrawArrays(mode, 0, (GLsizei)call.vertexCount);
			}

			glBindVertexArray(0);
			glBindBuffer(GL_ARRAY_BUFFER, 0);
			if (!writeAlpha)
				glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
			// A failed draw (rejected buffer allocation, link/driver error)
			// must not report success.
			return !CheckGLError("DrawOnce");
		}

		bool GLESRenderBackend::Readback(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
										 uint32_t* outArgb)
		{
			if (!outArgb || !width || !height) return false;
			glPixelStorei(GL_PACK_ALIGNMENT, 1);
			std::vector<uint8_t> rgba((size_t)width * height * 4);
			glReadPixels((GLint)x, (GLint)y, (GLsizei)width, (GLsizei)height, GL_RGBA, GL_UNSIGNED_BYTE,
						 rgba.data());
			if (glGetError() != GL_NO_ERROR) return false;
			for (size_t i = 0; i < (size_t)width * height; ++i)
			{
				outArgb[i] = ((uint32_t)rgba[i * 4 + 3] << 24) | ((uint32_t)rgba[i * 4 + 0] << 16) |
							 ((uint32_t)rgba[i * 4 + 1] << 8) | (uint32_t)rgba[i * 4 + 2];
			}
			return true;
		}

	} // namespace gles
} // namespace eterbase

#endif // OPENMT2_RENDERER_GLES
