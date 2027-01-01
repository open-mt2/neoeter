// ============================================================================
// test_render_golden.cpp - headless renderer goldens
// ============================================================================
// Pins a set of small, scripted scenes rendered through the real client
// renderer: CGraphicDevice (device startup + state manager) on top of the
// Direct3D 9 compatibility façade, which draws with the fixed-function GL
// pipeline. The target is an EGL surfaceless FBO, so no X server, window or
// GPU is involved.
//
// Each scene is captured with glReadPixels, saved as PNG, and compared against
// the committed golden with a perceptual tolerance. Missing goldens, size
// changes and structural differences fail the test.
//
// Usage:
//   test_render_golden [--update] [--output DIR] [--golden DIR]
//                      [--tolerance N] [--min-similarity PCT] [--list]
//
// --update rewrites tests/golden/render/*.png; review the images and refresh
// golden/render/manifest.sha256 afterwards.

#include <Neoeter/Render/StdAfx.h>

#include <Neoeter/Platform/RenderBackend.h>
#include <Neoeter/Render/Camera.h>
#include <Neoeter/Render/GrpDevice.h>
#include <Neoeter/Render/StateManager.h>

#if defined(OPENMT2_RENDERER_VK)
#include <support/OffscreenVK.h>
#elif defined(OPENMT2_RENDERER_GLES)
#include <GLES3/gl3.h>
#include <support/OffscreenGL.h>
#else
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES 1
#endif
#include <GL/gl.h>
#include <GL/glext.h>
#include <support/OffscreenGL.h>
#endif
#include <support/Png.h>
#include <support/TestAssert.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifndef RENDER_GOLDEN_DIR
#define RENDER_GOLDEN_DIR "tests/golden/render"
#endif
#ifndef RENDER_DEFAULT_OUTPUT_DIR
#define RENDER_DEFAULT_OUTPUT_DIR "render-output"
#endif

namespace
{

#if defined(OPENMT2_RENDERER_VK)
	constexpr const char* kRendererTag = "VK";
#elif defined(OPENMT2_RENDERER_GLES)
	constexpr const char* kRendererTag = "GLES";
#else
	constexpr const char* kRendererTag = "GL";
#endif

	constexpr int kWidth = 160;
	constexpr int kHeight = 120;
	constexpr uint32_t kBackground = 0xFF101820;
	constexpr float kFogStart = 3.0f;
	constexpr float kFogEnd = 12.0f;

	struct Vertex
	{
			float x;
			float y;
			float z;
			uint32_t color;
			float u;
			float v;
	};

	constexpr uint32_t kFvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;

	struct VertexRHW
	{
			float x;
			float y;
			float z;
			float rhw;
			uint32_t color;
			float u;
			float v;
	};

	constexpr uint32_t kFvfRHW = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

	// Parity fixtures: per-vertex specular, two texture coordinate sets.
	struct VertexSpec
	{
			float x;
			float y;
			float z;
			uint32_t color;
			uint32_t specular;
			float u;
			float v;
	};

	constexpr uint32_t kFvfSpec = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_SPECULAR | D3DFVF_TEX1;

	struct VertexTwoTex
	{
			float x;
			float y;
			float z;
			uint32_t color;
			float u;
			float v;
			float u1;
			float v1;
	};

	constexpr uint32_t kFvfTwoTex = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX2;

	struct VertexNormal
	{
			float x;
			float y;
			float z;
			float nx;
			float ny;
			float nz;
			uint32_t color;
			float u;
			float v;
	};

	constexpr uint32_t kFvfNormal = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX1;

	struct Renderer : public CGraphicBase
	{
			LPDIRECT3DDEVICE9 Device() const { return ms_lpd3dDevice; }

			void FullViewport()
			{
				D3DVIEWPORT9 viewport = {0, 0, kWidth, kHeight, 0.0f, 1.0f};
				Device()->SetViewport(&viewport);
			}

			void IdentityWorldView()
			{
				D3DXMATRIX identity;
				D3DXMatrixIdentity(&identity);
				STATEMANAGER.SetTransform(D3DTS_WORLD, &identity);
				STATEMANAGER.SetTransform(D3DTS_VIEW, &identity);
			}

			void IdentityTransforms()
			{
				D3DXMATRIX identity;
				D3DXMatrixIdentity(&identity);
				STATEMANAGER.SetTransform(D3DTS_WORLD, &identity);
				STATEMANAGER.SetTransform(D3DTS_VIEW, &identity);
				STATEMANAGER.SetTransform(D3DTS_PROJECTION, &identity);
			}

			void Draw(D3DPRIMITIVETYPE primitive, uint32_t primitiveCount,
					  const std::vector<Vertex>& vertices)
			{
				Device()->SetFVF(kFvf);
				STATEMANAGER.DrawPrimitiveUP(primitive, primitiveCount, vertices.data(),
											 static_cast<uint32_t>(sizeof(Vertex)));
			}

			void DrawRHW(D3DPRIMITIVETYPE primitive, uint32_t primitiveCount,
						 const std::vector<VertexRHW>& vertices)
			{
				Device()->SetFVF(kFvfRHW);
				STATEMANAGER.DrawPrimitiveUP(primitive, primitiveCount, vertices.data(),
											 static_cast<uint32_t>(sizeof(VertexRHW)));
			}

			void DrawFvf(uint32_t fvf, D3DPRIMITIVETYPE primitive, uint32_t primitiveCount,
						 const void* vertices, uint32_t stride)
			{
				Device()->SetFVF(fvf);
				STATEMANAGER.DrawPrimitiveUP(primitive, primitiveCount, vertices, stride);
			}
	};

	// Probe helpers for the parity fixtures. The runners print every mismatch and
	// mark the scene failed without aborting, so one bad op does not hide the
	// remaining probes.
	bool ProbePixel(const render::Image& image, const char* label, int x, int y,
					float er, float eg, float eb, float ea, int tolerance = 2)
	{
		if (x < 0 || y < 0 || x >= image.width || y >= image.height)
		{
			std::fprintf(stderr, "[FAIL] probe %s: sample (%d,%d) outside image\n", label, x, y);
			return false;
		}
		const uint8_t* p = &image.rgba[((size_t)y * image.width + x) * 4];
		const float want[4] = {er * 255.0f, eg * 255.0f, eb * 255.0f, ea * 255.0f};
		bool ok = true;
		for (int c = 0; c < 4; ++c)
		{
			const int w = (int)std::lround(want[c]);
			const int got = (int)p[c];
			if (std::abs(got - w) > tolerance)
				ok = false;
		}
		if (!ok)
		{
			std::fprintf(stderr,
						 "[FAIL] probe %s at (%d,%d): got=(%u,%u,%u,%u) want=(%.2f,%.2f,%.2f,%.2f) tol=%d\n",
						 label, x, y, p[0], p[1], p[2], p[3], want[0], want[1], want[2], want[3],
						 tolerance);
		}
		return ok;
	}

	bool ProbePixelBytes(const render::Image& image, const char* label, int x, int y,
						 int r, int g, int b, int a, int tolerance = 2)
	{
		return ProbePixel(image, label, x, y, r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f,
						  tolerance);
	}

	// Raster probes: count pixels matching an RGB colour, or differing
	// from one, inside a rectangle. Used by the fill/point/line/clip fixtures
	// where the exact edge pixel pattern is driver-defined but coverage is not.
	int CountPixelsNear(const render::Image& image, int x0, int y0, int x1, int y1,
						int r, int g, int b, int tolerance)
	{
		int count = 0;
		for (int y = std::max(0, y0); y < std::min(image.height, y1); ++y)
			for (int x = std::max(0, x0); x < std::min(image.width, x1); ++x)
			{
				const uint8_t* p = &image.rgba[((size_t)y * image.width + x) * 4];
				if (std::abs((int)p[0] - r) <= tolerance &&
					std::abs((int)p[1] - g) <= tolerance &&
					std::abs((int)p[2] - b) <= tolerance)
					++count;
			}
		return count;
	}

	int CountPixelsDifferent(const render::Image& image, int x0, int y0, int x1, int y1,
							 int r, int g, int b, int tolerance)
	{
		int count = 0;
		for (int y = std::max(0, y0); y < std::min(image.height, y1); ++y)
			for (int x = std::max(0, x0); x < std::min(image.width, x1); ++x)
			{
				const uint8_t* p = &image.rgba[((size_t)y * image.width + x) * 4];
				if (std::abs((int)p[0] - r) > tolerance ||
					std::abs((int)p[1] - g) > tolerance ||
					std::abs((int)p[2] - b) > tolerance)
					++count;
			}
		return count;
	}

	// ---------------------------------------------------------------------------
	// Deterministic state and geometry helpers
	// ---------------------------------------------------------------------------

	void ResetState(Renderer& renderer)
	{
		STATEMANAGER.SetDefaultState();
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_TEXTUREFACTOR, 0xFFFFFFFF);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetTexture(0, nullptr);
		renderer.FullViewport();
		STATEMANAGER.BeginScene();
		renderer.IdentityTransforms();
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground,
								 1.0f, 0);
	}

	void Ortho(Renderer& renderer)
	{
		renderer.SetOrtho2D(static_cast<float>(kWidth), static_cast<float>(kHeight), 1.0f);
		renderer.IdentityWorldView();
	}

	uint32_t FloatBits(float value)
	{
		uint32_t bits = 0;
		static_assert(sizeof(bits) == sizeof(value), "float is not 32 bit");
		std::memcpy(&bits, &value, sizeof(bits));
		return bits;
	}

	void Perspective(Renderer& renderer, float eyeX, float eyeY, float eyeZ)
	{
		renderer.SetEyeCamera(eyeX, eyeY, eyeZ, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f);
		renderer.SetPerspective(60.0f, static_cast<float>(kWidth) / kHeight, 0.5f, 100.0f);
	}

	std::vector<Vertex> Quad(float left, float top, float right, float bottom, float z,
							 uint32_t color, float u0 = 0.0f, float v0 = 0.0f,
							 float u1 = 1.0f, float v1 = 1.0f)
	{
		return {
			{left, top, z, color, u0, v0},
			{right, top, z, color, u1, v0},
			{right, bottom, z, color, u1, v1},
			{left, top, z, color, u0, v0},
			{right, bottom, z, color, u1, v1},
			{left, bottom, z, color, u0, v1},
		};
	}

	std::vector<Vertex> TexturedQuad(float left, float top, float right, float bottom, float z,
									 uint32_t color, float uMax, float vMax)
	{
		return Quad(left, top, right, bottom, z, color, 0.0f, 0.0f, uMax, vMax);
	}

	LPDIRECT3DTEXTURE9 CreateTexture(LPDIRECT3DDEVICE9 device, int width, int height,
									 const std::vector<uint32_t>& pixels)
	{
		LPDIRECT3DTEXTURE9 texture = nullptr;
		if (FAILED(D3DXCreateTexture(device, width, height, 1, 0, D3DFMT_A8R8G8B8,
									 D3DPOOL_MANAGED, &texture)))
			return nullptr;

		D3DLOCKED_RECT locked = {};
		if (FAILED(texture->LockRect(0, &locked, nullptr, 0)))
		{
			texture->Release();
			return nullptr;
		}

		for (int y = 0; y < height; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(locked.pBits) +
														static_cast<std::size_t>(y) * locked.Pitch);
			for (int x = 0; x < width; ++x)
				row[x] = pixels[static_cast<std::size_t>(y) * width + x];
		}

		texture->UnlockRect(0);
		return texture;
	}

	LPDIRECT3DTEXTURE9 MakeCheckerTexture(LPDIRECT3DDEVICE9 device, int size, int cell, uint32_t even, uint32_t odd)
	{
		std::vector<uint32_t> pixels(static_cast<std::size_t>(size) * size);
		for (int y = 0; y < size; ++y)
			for (int x = 0; x < size; ++x)
				pixels[static_cast<std::size_t>(y) * size + x] =
					(((x / cell) + (y / cell)) & 1) ? odd : even;
		return CreateTexture(device, size, size, pixels);
	}

	LPDIRECT3DTEXTURE9 MakeAlphaCheckerTexture(LPDIRECT3DDEVICE9 device, int size, int cell)
	{
		std::vector<uint32_t> pixels(static_cast<std::size_t>(size) * size);
		for (int y = 0; y < size; ++y)
		{
			for (int x = 0; x < size; ++x)
			{
				const bool opaque = (((x / cell) + (y / cell)) & 1) == 0;
				pixels[static_cast<std::size_t>(y) * size + x] =
					opaque ? D3DCOLOR_ARGB(255, 250, 190, 40) : D3DCOLOR_ARGB(0, 30, 60, 200);
			}
		}
		return CreateTexture(device, size, size, pixels);
	}

	void BindTexture(LPDIRECT3DTEXTURE9 texture)
	{
		STATEMANAGER.SetTexture(0, texture);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	}

	void UnbindTexture(LPDIRECT3DTEXTURE9 texture)
	{
		STATEMANAGER.SetTexture(0, nullptr);
		if (texture)
			texture->Release();
	}

	// ---------------------------------------------------------------------------
	// Scenes
	// ---------------------------------------------------------------------------

	void SceneClear(Renderer&)
	{
		// Deliberately empty: pins the clear colour and the empty target.
	}

	void SceneOrthoTriangle(Renderer& renderer)
	{
		Ortho(renderer);
		std::vector<Vertex> vertices = {
			{80.0f, 10.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 60, 60), 0.0f, 0.0f},
			{150.0f, 110.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 90), 0.0f, 0.0f},
			{10.0f, 110.0f, -0.5f, D3DCOLOR_ARGB(255, 70, 90, 230), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 1, vertices);
	}

	void SceneOrthoBlend(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
		STATEMANAGER.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);

		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(25.0f, 25.0f, 115.0f, 95.0f, -0.5f,
						   D3DCOLOR_ARGB(255, 40, 80, 220)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(70.0f, 45.0f, 140.0f, 110.0f, -0.5f,
						   D3DCOLOR_ARGB(140, 230, 60, 50)));
	}

	void SceneCheckerNearest(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeCheckerTexture(
			renderer.Device(), 8, 2, D3DCOLOR_ARGB(255, 235, 235, 235), D3DCOLOR_ARGB(255, 40, 40, 40));
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	void SceneTextureModulate(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeCheckerTexture(
			renderer.Device(), 8, 1, D3DCOLOR_ARGB(255, 240, 120, 40), D3DCOLOR_ARGB(255, 40, 120, 240));
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 128, 255, 128), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	void SceneTextureWrap(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeCheckerTexture(
			renderer.Device(), 8, 2, D3DCOLOR_ARGB(255, 250, 250, 250), D3DCOLOR_ARGB(255, 30, 90, 200));
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(10.0f, 15.0f, 150.0f, 105.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 4.0f, 3.0f));
		UnbindTexture(texture);
	}

	void SceneDepthTest(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);

		// Near quad first, far quad second. Depth testing must keep the near
		// quad; a broken depth buffer lets the far red quad overwrite it.
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(-1.5f, -1.5f, 1.5f, 1.5f, -2.0f,
						   D3DCOLOR_ARGB(255, 60, 210, 100)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(-4.0f, -4.0f, 4.0f, 4.0f, -5.0f,
						   D3DCOLOR_ARGB(255, 220, 60, 50)));
	}

	void ScenePerspectiveCube(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.2f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);

		D3DXMATRIX world;
		D3DXMatrixRotationYawPitchRoll(&world, D3DXToRadian(32.0f), D3DXToRadian(21.0f), 0.0f);
		STATEMANAGER.SetTransform(D3DTS_WORLD, &world);

		const float s = 0.7f;
		const float corners[8][3] = {
			{-s, -s, -s},
			{s, -s, -s},
			{s, s, -s},
			{-s, s, -s},
			{-s, -s, s},
			{s, -s, s},
			{s, s, s},
			{-s, s, s},
		};
		const int faces[6][4] = {
			{0, 3, 2, 1}, // back
			{4, 5, 6, 7}, // front
			{0, 1, 5, 4}, // bottom
			{3, 7, 6, 2}, // top
			{0, 4, 7, 3}, // left
			{1, 2, 6, 5}, // right
		};
		const uint32_t faceColors[6] = {
			D3DCOLOR_ARGB(255, 210, 70, 70),
			D3DCOLOR_ARGB(255, 70, 200, 90),
			D3DCOLOR_ARGB(255, 70, 90, 210),
			D3DCOLOR_ARGB(255, 230, 200, 60),
			D3DCOLOR_ARGB(255, 190, 70, 210),
			D3DCOLOR_ARGB(255, 70, 200, 210),
		};

		std::vector<Vertex> vertices;
		vertices.reserve(36);
		for (int face = 0; face < 6; ++face)
		{
			const int* indices = faces[face];
			const uint32_t color = faceColors[face];
			const int order[6] = {0, 1, 2, 0, 2, 3};
			for (int i = 0; i < 6; ++i)
			{
				const float* p = corners[indices[order[i]]];
				vertices.push_back({p[0], p[1], p[2], color, 0.0f, 0.0f});
			}
		}
		renderer.Draw(D3DPT_TRIANGLELIST, 12, vertices);
	}

	void SceneCullBackface(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_CW);

		// Clockwise in screen space: culled by D3DCULL_CW.
		std::vector<Vertex> culled = {
			{0.0f, 0.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 50, 220), 0.0f, 0.0f},
			{static_cast<float>(kWidth), 0.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 50, 220), 0.0f, 0.0f},
			{0.0f, static_cast<float>(kHeight), -0.5f, D3DCOLOR_ARGB(255, 220, 50, 220), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 1, culled);

		// Counter-clockwise: survives.
		std::vector<Vertex> visible = {
			{40.0f, 90.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 230), 0.0f, 0.0f},
			{120.0f, 90.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 230), 0.0f, 0.0f},
			{80.0f, 30.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 230), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 1, visible);
	}

	void SceneFogLinear(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_FOGCOLOR, D3DCOLOR_ARGB(255, 235, 240, 255));
		STATEMANAGER.SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR);
		STATEMANAGER.SetRenderState(D3DRS_FOGSTART, FloatBits(kFogStart));
		STATEMANAGER.SetRenderState(D3DRS_FOGEND, FloatBits(kFogEnd));

		std::vector<Vertex> vertices = {
			{-4.0f, -3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{4.0f, -3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{4.0f, 3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-4.0f, -3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{4.0f, 3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-4.0f, 3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-9.0f, -9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{9.0f, -9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{9.0f, 9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-9.0f, -9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{9.0f, 9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-9.0f, 9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 4, vertices);
	}

	void SceneViewport(Renderer& renderer)
	{
		Ortho(renderer);
		D3DVIEWPORT9 viewport = {40, 30, 80, 60, 0.0f, 1.0f};
		renderer.Device()->SetViewport(&viewport);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(0.0f, 0.0f, static_cast<float>(kWidth),
						   static_cast<float>(kHeight), -0.5f,
						   D3DCOLOR_ARGB(255, 220, 140, 60)));
	}

	void SceneAlphaTest(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeAlphaCheckerTexture(renderer.Device(), 8, 4);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, 128);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	void SceneXyzRhw(Renderer& renderer)
	{
		// Pre-transformed screen-space quad: XYZRHW bypasses the transforms.
		const uint32_t color = D3DCOLOR_ARGB(255, 230, 120, 40);
		std::vector<VertexRHW> vertices = {
			{20.0f, 20.0f, -0.5f, 1.0f, color, 0.0f, 0.0f},
			{140.0f, 20.0f, -0.5f, 1.0f, color, 1.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, 1.0f, color, 1.0f, 1.0f},
			{20.0f, 20.0f, -0.5f, 1.0f, color, 0.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, 1.0f, color, 1.0f, 1.0f},
			{20.0f, 100.0f, -0.5f, 1.0f, color, 0.0f, 1.0f},
		};
		renderer.DrawRHW(D3DPT_TRIANGLELIST, 2, vertices);
	}

	void SceneFogExp(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_FOGCOLOR, D3DCOLOR_ARGB(255, 235, 240, 255));
		STATEMANAGER.SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_EXP);
		STATEMANAGER.SetRenderState(D3DRS_FOGDENSITY, FloatBits(0.08f));

		std::vector<Vertex> vertices = {
			{-4.0f, -3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{4.0f, -3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{4.0f, 3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-4.0f, -3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{4.0f, 3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-4.0f, 3.0f, -3.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-9.0f, -9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{9.0f, -9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{9.0f, 9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-9.0f, -9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{9.0f, 9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
			{-9.0f, 9.0f, -14.0f, D3DCOLOR_ARGB(255, 30, 50, 160), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 4, vertices);
	}

	void SceneBlendAdd(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
		STATEMANAGER.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);

		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(25.0f, 25.0f, 115.0f, 95.0f, -0.5f,
						   D3DCOLOR_ARGB(255, 40, 80, 220)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(70.0f, 45.0f, 140.0f, 110.0f, -0.5f,
						   D3DCOLOR_ARGB(140, 230, 60, 50)));
	}

	void SceneCullCcw(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);

		// Counter-clockwise in screen space: culled by D3DCULL_CCW.
		std::vector<Vertex> culled = {
			{40.0f, 90.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 50, 220), 0.0f, 0.0f},
			{120.0f, 90.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 50, 220), 0.0f, 0.0f},
			{80.0f, 30.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 50, 220), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 1, culled);

		// Clockwise: survives.
		std::vector<Vertex> visible = {
			{20.0f, 20.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 230), 0.0f, 0.0f},
			{100.0f, 20.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 230), 0.0f, 0.0f},
			{20.0f, 80.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 230), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 1, visible);
	}

	void SceneDepthGreater(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_GREATER);

		// Clear depth to 0 so D3DCMP_GREATER accepts the first quad; the farther
		// quad then passes and overwrites the nearer one.
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 0.0f, 0);

		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(-1.5f, -1.5f, 1.5f, 1.5f, -2.0f,
						   D3DCOLOR_ARGB(255, 60, 210, 100)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(-4.0f, -4.0f, 4.0f, 4.0f, -5.0f,
						   D3DCOLOR_ARGB(255, 220, 60, 50)));
	}

	void SceneTextureClamp(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeCheckerTexture(
			renderer.Device(), 8, 2, D3DCOLOR_ARGB(255, 250, 250, 250), D3DCOLOR_ARGB(255, 30, 90, 200));
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(10.0f, 15.0f, 150.0f, 105.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 2.0f, 2.0f));
		UnbindTexture(texture);
	}

	void SceneAlphaTestLess(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeAlphaCheckerTexture(renderer.Device(), 8, 4);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_LESS);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, 128);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	void SceneTextureLinear(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeCheckerTexture(
			renderer.Device(), 8, 2, D3DCOLOR_ARGB(255, 235, 235, 235), D3DCOLOR_ARGB(255, 40, 40, 40));
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	LPDIRECT3DTEXTURE9 CreateTextureRaw(LPDIRECT3DDEVICE9 device, int width, int height, uint32_t levels,
										uint32_t format, const void* data, size_t dataSize)
	{
		LPDIRECT3DTEXTURE9 texture = nullptr;
		if (FAILED(D3DXCreateTexture(device, width, height, levels, 0, (D3DFORMAT)format,
									 D3DPOOL_MANAGED, &texture)))
			return nullptr;
		D3DLOCKED_RECT locked = {};
		if (FAILED(texture->LockRect(0, &locked, nullptr, 0)))
		{
			texture->Release();
			return nullptr;
		}
		const bool blockFormat = format == D3DFMT_DXT1 || format == D3DFMT_DXT3 || format == D3DFMT_DXT5;
		if (blockFormat)
		{
			const size_t blockBytes = (format == D3DFMT_DXT1) ? 8 : 16;
			const size_t rows = (size_t)std::max(1, (height + 3) / 4);
			const size_t bytes = rows * (size_t)locked.Pitch;
			std::memcpy(locked.pBits, data, std::min(dataSize, bytes));
		}
		else
		{
			const uint8_t* src = static_cast<const uint8_t*>(data);
			for (int y = 0; y < height; ++y)
				std::memcpy(static_cast<uint8_t*>(locked.pBits) + (size_t)y * locked.Pitch,
							src + (size_t)y * locked.Pitch, (size_t)locked.Pitch);
		}
		texture->UnlockRect(0);
		return texture;
	}

	void SceneTexture16Bit(Renderer& renderer)
	{
		Ortho(renderer);
		// A4R4G4B4 checker: white / red, 2-pixel cells.
		std::vector<uint16_t> pixels(8 * 8);
		for (int y = 0; y < 8; ++y)
			for (int x = 0; x < 8; ++x)
				pixels[(size_t)y * 8 + x] = (((x / 2) + (y / 2)) & 1) ? 0xFF00u : 0xFFFFu;
		LPDIRECT3DTEXTURE9 texture = CreateTextureRaw(renderer.Device(), 8, 8, 1, D3DFMT_A4R4G4B4,
													  pixels.data(), pixels.size() * 2);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	void SceneTextureDxt1(Renderer& renderer)
	{
		Ortho(renderer);
		// 8x8 DXT1: 2x2 blocks of 4x4, alternating red/blue and green/white.
		std::vector<uint8_t> blocks;
		for (int by = 0; by < 2; ++by)
		{
			for (int bx = 0; bx < 2; ++bx)
			{
				const uint16_t c0 = ((bx + by) & 1) ? 0xF800u : 0x001Fu;
				const uint16_t c1 = ((bx + by) & 1) ? 0x07E0u : 0xFFFFu;
				blocks.push_back((uint8_t)(c0 & 0xFF));
				blocks.push_back((uint8_t)(c0 >> 8));
				blocks.push_back((uint8_t)(c1 & 0xFF));
				blocks.push_back((uint8_t)(c1 >> 8));
				blocks.push_back(0x55);
				blocks.push_back(0xAA);
				blocks.push_back(0x55);
				blocks.push_back(0xAA);
			}
		}
		LPDIRECT3DTEXTURE9 texture = CreateTextureRaw(renderer.Device(), 8, 8, 1, D3DFMT_DXT1,
													  blocks.data(), blocks.size());
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	// Mipmap chain sampling (distinct solid mips, forced minification),
	// lower-mip overwrite (same-size update), chain recreation after a draw,
	// sampler cache key collisions/order, per-stage samplers on one texture,
	// and a no-mips texture with LINEAR min filter + MIPFILTER NONE.
	LPDIRECT3DTEXTURE9 MakeSolidMipTexture(LPDIRECT3DDEVICE9 device, int size, int levels,
										  const std::vector<uint32_t>& colors)
	{
		LPDIRECT3DTEXTURE9 texture = nullptr;
		if (FAILED(D3DXCreateTexture(device, size, size, levels, 0, D3DFMT_A8R8G8B8,
									 D3DPOOL_MANAGED, &texture)))
			return nullptr;
		for (int level = 0; level < levels; ++level)
		{
			const int dim = std::max(1, size >> level);
			D3DLOCKED_RECT locked = {};
			if (FAILED(texture->LockRect(level, &locked, nullptr, 0)))
			{
				texture->Release();
				return nullptr;
			}
			for (int y = 0; y < dim; ++y)
			{
				uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(locked.pBits) +
															 (size_t)y * locked.Pitch);
				for (int x = 0; x < dim; ++x)
					row[x] = colors[(size_t)level % colors.size()];
			}
			texture->UnlockRect(level);
		}
		return texture;
	}

	void SceneTextureMipChain(Renderer& renderer)
	{
		Ortho(renderer);
		const std::vector<uint32_t> colors = {
			D3DCOLOR_ARGB(255, 255, 0, 0),   // level 0 red
			D3DCOLOR_ARGB(255, 0, 255, 0),   // level 1 green
			D3DCOLOR_ARGB(255, 0, 0, 255),   // level 2 blue
			D3DCOLOR_ARGB(255, 255, 255, 0), // level 3 yellow
			D3DCOLOR_ARGB(255, 0, 255, 255), // level 4 cyan
			D3DCOLOR_ARGB(255, 255, 0, 255)}; // level 5 magenta
		LPDIRECT3DTEXTURE9 texture = MakeSolidMipTexture(renderer.Device(), 32, 6, colors);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
		// 16x16 quad: 2x minification -> LOD 1 (green)
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(100.0f, 20.0f, 116.0f, 36.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		// 8x8 quad: 4x minification -> LOD 2 (blue)
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 28.0f, 28.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		// 4x4 quad: 8x minification -> LOD 3 (yellow)
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(60.0f, 20.0f, 64.0f, 24.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		// 2x2 quad: 16x minification -> LOD 4 (cyan)
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(130.0f, 20.0f, 132.0f, 22.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	bool VerifyTextureMipChain(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "mipchain/lod1_green", 108, 28, 0, 255, 0, 255, 2);
		ok &= ProbePixelBytes(image, "mipchain/lod2_blue", 24, 24, 0, 0, 255, 255, 2);
		ok &= ProbePixelBytes(image, "mipchain/lod3_yellow", 62, 22, 255, 255, 0, 255, 2);
		ok &= ProbePixelBytes(image, "mipchain/lod4_cyan", 131, 21, 0, 255, 255, 255, 2);
		return ok;
	}

	void SceneTextureMipUpdate(Renderer& renderer)
	{
		Ortho(renderer);
		const std::vector<uint32_t> colors = {
			D3DCOLOR_ARGB(255, 255, 0, 0), D3DCOLOR_ARGB(255, 0, 255, 0),
			D3DCOLOR_ARGB(255, 0, 0, 255), D3DCOLOR_ARGB(255, 255, 255, 0),
			D3DCOLOR_ARGB(255, 0, 255, 255)};
		LPDIRECT3DTEXTURE9 texture = MakeSolidMipTexture(renderer.Device(), 16, 5, colors);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
		// 4x4 quad: 16/4 = 4x minification -> LOD 2 (blue)
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 24.0f, 24.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		// Overwrite mip level 2 with magenta and re-unlock the same chain size.
		D3DLOCKED_RECT locked = {};
		TEST_ASSERT(SUCCEEDED(texture->LockRect(2, &locked, nullptr, 0)));
		for (int y = 0; y < 4; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(locked.pBits) +
														 (size_t)y * locked.Pitch);
			for (int x = 0; x < 4; ++x)
				row[x] = D3DCOLOR_ARGB(255, 255, 0, 255);
		}
		texture->UnlockRect(2);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(60.0f, 20.0f, 64.0f, 24.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	bool VerifyTextureMipUpdate(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "mipupdate/first_blue", 22, 22, 0, 0, 255, 255, 2);
		ok &= ProbePixelBytes(image, "mipupdate/updated_magenta", 62, 22, 255, 0, 255, 255, 2);
		return ok;
	}

	void SceneTextureRefinalize(Renderer& renderer)
	{
		Ortho(renderer);
		std::vector<uint32_t> red(8 * 8, D3DCOLOR_ARGB(255, 255, 0, 0));
		LPDIRECT3DTEXTURE9 texture = CreateTexture(renderer.Device(), 8, 8, red);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
		// No mip chain yet: magnified 16x16 quad samples level 0 (red).
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 36.0f, 36.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		// Add mip level 1 (green): the backend must recreate the image/view and
		// invalidate any cached descriptor set from the first draw.
		D3DLOCKED_RECT locked = {};
		TEST_ASSERT(SUCCEEDED(texture->LockRect(1, &locked, nullptr, 0)));
		for (int y = 0; y < 4; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint32_t*>(locked.pBits) +
														 (size_t)y * (locked.Pitch / 4));
			for (int x = 0; x < 4; ++x)
				row[x] = D3DCOLOR_ARGB(255, 0, 255, 0);
		}
		texture->UnlockRect(1);
		// 4x4 quad: 8/4 = 2x minification -> LOD 1 (green)
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(60.0f, 20.0f, 64.0f, 24.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		// 2x2 quad: 8/2 = 4x minification, clamped to max level 1 (green)
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(80.0f, 20.0f, 82.0f, 22.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	bool VerifyTextureRefinalize(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "refinalize/no_mips_red", 28, 28, 255, 0, 0, 255, 2);
		ok &= ProbePixelBytes(image, "refinalize/new_chain_green", 62, 22, 0, 255, 0, 255, 2);
		ok &= ProbePixelBytes(image, "refinalize/clamped_mip_green", 81, 21, 0, 255, 0, 255, 2);
		return ok;
	}

	LPDIRECT3DTEXTURE9 MakeChecker4(LPDIRECT3DDEVICE9 device)
	{
		std::vector<uint32_t> pixels(4 * 4);
		for (int y = 0; y < 4; ++y)
			for (int x = 0; x < 4; ++x)
				pixels[(size_t)y * 4 + x] = (((x / 2) + (y / 2)) & 1)
					? D3DCOLOR_ARGB(255, 20, 20, 20) : D3DCOLOR_ARGB(255, 240, 240, 240);
		return CreateTexture(device, 4, 4, pixels);
	}

	void DrawSamplerStateQuad(Renderer& renderer, LPDIRECT3DTEXTURE9 texture, float left, float top,
							  uint32_t filter)
	{
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, filter);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, filter);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(left, 10.0f, left + 40.0f, 50.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
	}

	// Sampler cache key: POINT vs ANISOTROPIC filters collided in the old
	// 1-bit filter mask; drawing the two quads in either creation order must
	// keep their own sampler state.
	void SceneTextureSamplerCache(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeChecker4(renderer.Device());
		TEST_ASSERT(texture != nullptr);
		DrawSamplerStateQuad(renderer, texture, 10.0f, 10.0f, D3DTEXF_POINT);
		DrawSamplerStateQuad(renderer, texture, 90.0f, 10.0f, D3DTEXF_ANISOTROPIC);
		UnbindTexture(texture);
	}

	void SceneTextureSamplerOrder(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeChecker4(renderer.Device());
		TEST_ASSERT(texture != nullptr);
		DrawSamplerStateQuad(renderer, texture, 90.0f, 10.0f, D3DTEXF_ANISOTROPIC);
		DrawSamplerStateQuad(renderer, texture, 10.0f, 10.0f, D3DTEXF_POINT);
		UnbindTexture(texture);
	}

	bool VerifyTextureSamplerCache(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "sampler_cache/point_white", 30, 30, 20, 20, 20, 255, 2);
		ok &= ProbePixelBytes(image, "sampler_cache/linear_grey", 110, 30, 130, 130, 130, 255, 4);
		ok &= ProbePixelBytes(image, "sampler_order/point_white", 30, 30, 20, 20, 20, 255, 2);
		ok &= ProbePixelBytes(image, "sampler_order/linear_grey", 110, 30, 130, 130, 130, 255, 4);
		return ok;
	}

	// One texture bound to both stages with different sampler state
	// (stage 0 CLAMP/POINT, stage 1 WRAP/LINEAR). The GL/GLES texture-object
	// sampler state made the last stage overwrite the first; sampler objects
	// give each stage its own state like VK's descriptor samplers.
	void SceneTextureStageSamplers(Renderer& renderer)
	{
		Ortho(renderer);
		std::vector<uint32_t> pixels(4 * 4);
		const uint32_t cols[4] = {
			D3DCOLOR_ARGB(255, 120, 20, 20), D3DCOLOR_ARGB(255, 20, 120, 20),
			D3DCOLOR_ARGB(255, 20, 20, 120), D3DCOLOR_ARGB(255, 120, 120, 20)};
		for (int y = 0; y < 4; ++y)
			for (int x = 0; x < 4; ++x)
				pixels[(size_t)y * 4 + x] = cols[x];
		LPDIRECT3DTEXTURE9 texture = CreateTexture(renderer.Device(), 4, 4, pixels);
		TEST_ASSERT(texture != nullptr);
		STATEMANAGER.SetTexture(0, texture);
		STATEMANAGER.SetTexture(1, texture);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_ADD);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(1, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
		STATEMANAGER.SetSamplerState(1, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
		STATEMANAGER.SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		STATEMANAGER.SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);

		const uint32_t color = D3DCOLOR_ARGB(255, 255, 255, 255);
		std::vector<VertexTwoTex> vertices = {
			{10.0f, 20.0f, -0.5f, color, 0.0f, 0.0f, 0.0f, 0.0f},
			{110.0f, 20.0f, -0.5f, color, 1.5f, 0.0f, 1.5f, 0.0f},
			{110.0f, 100.0f, -0.5f, color, 1.5f, 1.0f, 1.5f, 1.0f},
			{10.0f, 20.0f, -0.5f, color, 0.0f, 0.0f, 0.0f, 0.0f},
			{110.0f, 100.0f, -0.5f, color, 1.5f, 1.0f, 1.5f, 1.0f},
			{10.0f, 100.0f, -0.5f, color, 0.0f, 1.0f, 0.0f, 1.0f}};
		renderer.DrawFvf(kFvfTwoTex, D3DPT_TRIANGLELIST, 2, vertices.data(),
						 (uint32_t)sizeof(VertexTwoTex));
		STATEMANAGER.SetTexture(1, nullptr);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
		UnbindTexture(texture);
	}

	bool VerifyTextureStageSamplers(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "stage_samplers/wrapped_sum", 93, 60, 189, 191, 40, 255, 5);
		ok &= ProbePixelBytes(image, "stage_samplers/interior_sum", 27, 60, 85, 195, 40, 255, 5);
		return ok;
	}

	void SceneTextureMipFilterNoMips(Renderer& renderer)
	{
		Ortho(renderer);
		std::vector<uint32_t> pixels(8 * 8);
		for (int y = 0; y < 8; ++y)
			for (int x = 0; x < 8; ++x)
				pixels[(size_t)y * 8 + x] = (((x / 2) + (y / 2)) & 1)
					? D3DCOLOR_ARGB(255, 20, 20, 20) : D3DCOLOR_ARGB(255, 240, 240, 240);
		LPDIRECT3DTEXTURE9 texture = CreateTexture(renderer.Device(), 8, 8, pixels);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 26.0f, 26.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	bool VerifyTextureMipFilterNoMips(const render::Image& image)
	{
		bool ok = true;
		// 8x8 checker minified to 6x6: MIPFILTER NONE + no mips => level 0
		// bilinear only. Exact values calibrated on the GL reference.
		ok &= ProbePixelBytes(image, "mipfilter_nomips/p1", 22, 22, 240, 240, 240, 255, 2);
		return ok;
	}

	// D3DTADDRESS_MIRROR vs MIRRORONCE on the same stripe texture.
	// Left quad uses MIRROR (u=1.75 mirrors back to 0.25 -> column 0), right
	// quad uses MIRRORONCE (u=1.75 clamps to the edge -> column 3).
	void SceneTextureMirror(Renderer& renderer)
	{
		Ortho(renderer);
		const uint32_t cols[4] = {
			D3DCOLOR_ARGB(255, 120, 20, 20), D3DCOLOR_ARGB(255, 20, 120, 20),
			D3DCOLOR_ARGB(255, 20, 20, 120), D3DCOLOR_ARGB(255, 120, 120, 20)};
		std::vector<uint32_t> pixels(4 * 4);
		for (int y = 0; y < 4; ++y)
			for (int x = 0; x < 4; ++x)
				pixels[(size_t)y * 4 + x] = cols[x];
		LPDIRECT3DTEXTURE9 texture = CreateTexture(renderer.Device(), 4, 4, pixels);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_MIRROR);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_MIRROR);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(0.0f, 10.0f, 76.0f, 80.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 2.5f, 1.0f));
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_MIRRORONCE);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_MIRRORONCE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(84.0f, 10.0f, 160.0f, 80.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 2.5f, 1.0f));
		UnbindTexture(texture);
	}

	bool VerifyTextureMirror(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "mirror/wrap_back_col0", 60, 40, 120, 20, 20, 255, 2);
		ok &= ProbePixelBytes(image, "mirroronce/clamped_col3", 137, 40, 120, 120, 20, 255, 2);
		ok &= ProbePixelBytes(image, "mirror/interior_col1", 9, 40, 20, 120, 20, 255, 2);
		ok &= ProbePixelBytes(image, "mirroronce/interior_col1", 93, 40, 20, 120, 20, 255, 2);
		return ok;
	}

	// D3DFMT_X8R8G8B8 has undefined alpha bits; D3D9 samples it opaque.
	// The alpha byte is 0 in the source; drawing with SRCALPHA blending over
	// white must still produce the opaque texel colour.
	void SceneTextureX8R8G8B8(Renderer& renderer)
	{
		Ortho(renderer);
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET,
								 D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 0);
		const uint32_t pixel = D3DCOLOR_ARGB(0, 40, 200, 90);
		std::vector<uint32_t> pixels(4 * 4, pixel);
		LPDIRECT3DTEXTURE9 texture = CreateTextureRaw(renderer.Device(), 4, 4, 1, D3DFMT_X8R8G8B8,
													   pixels.data(), pixels.size() * 4);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
		STATEMANAGER.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 60.0f, 60.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		UnbindTexture(texture);
	}

	bool VerifyTextureX8R8G8B8(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "x8r8g8b8/opaque_alpha", 40, 40, 40, 200, 90, 255, 2);
		return ok;
	}

	// DXT1/DXT3/DXT5 decode parity. Synthetic blocks pin the endpoint
	// expansion, the 4-colour rounding (Mesa uses 8-bit fixed weights), the
	// 3-colour punch-through case, DXT3 explicit alpha and DXT5 alpha ramps in
	// both modes.
	void SceneTextureDxt345(Renderer& renderer)
	{
		Ortho(renderer);
		// --- DXT1 16x16, four 4x4 blocks ---
		// block0: 4-colour rounding (c0=FFFF, c1=F7DE)
		// block1: 3-colour + transparent (c0=07E0 <= c1=F800)
		// block2: 4-colour (c0=CE79, c1=3186)
		// block3: 4-colour (c0=F800, c1=07E0)
		std::vector<uint8_t> dxt1;
		auto putDxt1 = [&](uint16_t c0, uint16_t c1, uint8_t bits0, uint8_t bits1,
						   uint8_t bits2, uint8_t bits3) {
			dxt1.push_back((uint8_t)(c0 & 0xFF)); dxt1.push_back((uint8_t)(c0 >> 8));
			dxt1.push_back((uint8_t)(c1 & 0xFF)); dxt1.push_back((uint8_t)(c1 >> 8));
			dxt1.push_back(bits0); dxt1.push_back(bits1); dxt1.push_back(bits2); dxt1.push_back(bits3);
		};
		putDxt1(0xFFFF, 0xF7DE, 0xE4, 0xE4, 0xE4, 0xE4);
		putDxt1(0x07E0, 0xF800, 0xE4, 0xE4, 0xE4, 0xE4);
		putDxt1(0xCE79, 0x3186, 0xE4, 0xE4, 0xE4, 0xE4);
		putDxt1(0xF800, 0x07E0, 0xE4, 0xE4, 0xE4, 0xE4);
		LPDIRECT3DTEXTURE9 tex1 = CreateTextureRaw(renderer.Device(), 8, 8, 1, D3DFMT_DXT1,
												   dxt1.data(), dxt1.size());
		TEST_ASSERT(tex1 != nullptr);
		BindTexture(tex1);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(2.0f, 10.0f, 52.0f, 60.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255),
								   1.0f, 1.0f));
		UnbindTexture(tex1);

		// --- DXT3 8x8: nibble alpha ramp 0..15 and reversed ---
		std::vector<uint8_t> dxt3;
		auto putDxt3 = [&](bool reverse) {
			for (int i = 0; i < 8; ++i)
			{
				const int lo = reverse ? (15 - i * 2) : (i * 2);
				const int hi = reverse ? (14 - i * 2) : (i * 2 + 1);
				dxt3.push_back((uint8_t)((lo & 0xF) | ((hi & 0xF) << 4)));
			}
			const uint16_t c0 = 0xF800, c1 = 0x0000;
			const uint8_t colour[8] = {(uint8_t)(c0 & 0xFF), (uint8_t)(c0 >> 8),
				(uint8_t)(c1 & 0xFF), (uint8_t)(c1 >> 8), 0xE4, 0xE4, 0xE4, 0xE4};
			dxt3.insert(dxt3.end(), colour, colour + 8);
		};
		putDxt3(false);
		putDxt3(true);
		putDxt3(true);
		putDxt3(false);
		LPDIRECT3DTEXTURE9 tex3 = CreateTextureRaw(renderer.Device(), 8, 8, 1, D3DFMT_DXT3,
												   dxt3.data(), dxt3.size());
		TEST_ASSERT(tex3 != nullptr);
		BindTexture(tex3);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(56.0f, 10.0f, 106.0f, 60.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255),
								   1.0f, 1.0f));
		UnbindTexture(tex3);

		// --- DXT5 8x8: alpha ramp in both modes ---
		std::vector<uint8_t> dxt5;
		auto putDxt5 = [&](uint8_t a0, uint8_t a1) {
			dxt5.push_back(a0); dxt5.push_back(a1);
			uint64_t bits = 0;
			for (int i = 0; i < 16; ++i)
				bits |= (uint64_t)(i & 7) << (3 * i);
			for (int i = 0; i < 6; ++i)
				dxt5.push_back((uint8_t)((bits >> (8 * i)) & 0xFF));
			const uint16_t c0 = 0x07E0, c1 = 0x0000;
			const uint8_t colour[8] = {(uint8_t)(c0 & 0xFF), (uint8_t)(c0 >> 8),
				(uint8_t)(c1 & 0xFF), (uint8_t)(c1 >> 8), 0x00, 0x00, 0x00, 0x00};
			dxt5.insert(dxt5.end(), colour, colour + 8);
		};
		putDxt5(200, 10);
		putDxt5(10, 200);
		putDxt5(10, 200);
		putDxt5(200, 10);
		LPDIRECT3DTEXTURE9 tex5 = CreateTextureRaw(renderer.Device(), 8, 8, 1, D3DFMT_DXT5,
												   dxt5.data(), dxt5.size());
		TEST_ASSERT(tex5 != nullptr);
		BindTexture(tex5);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(110.0f, 10.0f, 160.0f, 60.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255),
								   1.0f, 1.0f));
		UnbindTexture(tex5);
	}

	bool VerifyTextureDxt345(const render::Image& image)
	{
		bool ok = true;
		// DXT1 block0 (4-colour rounding): white / 247,251,247 / 252,253,252 / 249,252,249
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b0_p0", 4, 12, 255, 255, 255, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b0_p1", 10, 12, 247, 251, 247, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b0_p2", 17, 12, 252, 253, 252, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b0_p3", 23, 12, 249, 252, 249, 255, 0);
		// DXT1 block1 (3-colour + transparent): green / red / 128,128,0 / 0,0,0,0
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b1_p0", 29, 12, 0, 255, 0, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b1_p1", 35, 12, 255, 0, 0, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b1_p2", 42, 12, 128, 128, 0, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b1_p3", 48, 12, 0, 0, 0, 0, 0);
		// DXT1 block2: 206,207,206 / 49,48,49 / 153,154,153 / 101,101,101
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b2_p0", 4, 37, 206, 207, 206, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b2_p1", 10, 37, 49, 48, 49, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b2_p2", 17, 37, 153, 154, 153, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt1_b2_p3", 23, 37, 101, 101, 101, 255, 0);
		// DXT3 alpha nibbles across row0: 0,17,34,51 (colour palette 0..3:
		// red, black, 170,0,0, 85,0,0) then reversed block 255,238,...
		ok &= ProbePixelBytes(image, "dxt345/dxt3_a0", 59, 13, 255, 0, 0, 0, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt3_a1", 65, 13, 0, 0, 0, 17, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt3_a2", 71, 13, 170, 0, 0, 34, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt3_a3", 77, 13, 85, 0, 0, 51, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt3_b0", 84, 13, 255, 0, 0, 255, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt3_b1", 90, 13, 0, 0, 0, 238, 0);
		// DXT5 block0 (a0=200 > a1=10): palette 200,10,173,146,119,92,64,38
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_0", 113, 13, 0, 255, 0, 200, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_1", 119, 13, 0, 255, 0, 10, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_2", 125, 13, 0, 255, 0, 173, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_3", 131, 13, 0, 255, 0, 146, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_4", 113, 19, 0, 255, 0, 119, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_5", 119, 19, 0, 255, 0, 92, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_6", 125, 19, 0, 255, 0, 64, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b0_7", 131, 19, 0, 255, 0, 38, 0);
		// DXT5 block1 (a0=10 <= a1=200): 10,200,47,85,123,161,0,255
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_0", 138, 13, 0, 255, 0, 10, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_1", 144, 13, 0, 255, 0, 200, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_2", 150, 13, 0, 255, 0, 47, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_3", 156, 13, 0, 255, 0, 85, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_4", 138, 19, 0, 255, 0, 123, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_5", 144, 19, 0, 255, 0, 161, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_6", 150, 19, 0, 255, 0, 0, 0);
		ok &= ProbePixelBytes(image, "dxt345/dxt5_b1_7", 156, 19, 0, 255, 0, 255, 0);
		return ok;
	}

	// D3DTADDRESS_BORDER with the border colour (white and an ARGB
	// colour) outside the [0,1] texture coordinate range. The texture is a
	// solid interior colour so any clamp-to-edge fallback is visible.
	void SceneTextureBorder(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = MakeCheckerTexture(
			renderer.Device(), 8, 8, D3DCOLOR_ARGB(255, 60, 180, 90),
			D3DCOLOR_ARGB(255, 60, 180, 90));
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_BORDER);

		// UV range outside [0,1] on all sides; the -0.55..1.55 range keeps
		// pixel centres off the exact u=0/1 and v=0/1 tie lines.
		// Left quad: opaque white border.
		STATEMANAGER.SetSamplerState(0, D3DSAMP_BORDERCOLOR, 0xFFFFFFFF);
		std::vector<Vertex> left = Quad(0.0f, 0.0f, 76.0f, 120.0f, -0.5f,
			D3DCOLOR_ARGB(255, 255, 255, 255), -0.55f, -0.55f, 1.55f, 1.55f);
		renderer.Draw(D3DPT_TRIANGLELIST, 2, left);

		// Right quad: 0x80204060 (A=0x80, R=0x20, G=0x40, B=0x60).
		STATEMANAGER.SetSamplerState(0, D3DSAMP_BORDERCOLOR, 0x80204060);
		std::vector<Vertex> right = Quad(84.0f, 0.0f, 160.0f, 120.0f, -0.5f,
			D3DCOLOR_ARGB(255, 255, 255, 255), -0.55f, -0.55f, 1.55f, 1.55f);
		renderer.Draw(D3DPT_TRIANGLELIST, 2, right);
		UnbindTexture(texture);
	}

	bool VerifyTextureBorder(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "texture_border/left_border", 8, 60, 255, 255, 255, 255, 2);
		ok &= ProbePixelBytes(image, "texture_border/left_top", 38, 8, 255, 255, 255, 255, 2);
		ok &= ProbePixelBytes(image, "texture_border/left_inside", 38, 60, 60, 180, 90, 255, 2);
		ok &= ProbePixelBytes(image, "texture_border/right_border", 92, 60, 0x20, 0x40, 0x60, 0x80, 2);
		ok &= ProbePixelBytes(image, "texture_border/right_bottom", 122, 112, 0x20, 0x40, 0x60, 0x80, 2);
		ok &= ProbePixelBytes(image, "texture_border/right_inside", 122, 60, 60, 180, 90, 255, 2);
		return ok;
	}

	void SceneTextureMip(Renderer& renderer)
	{
		Ortho(renderer);
		// 16x16 texture with 5 mip levels, drawn minified so the sampler picks
		// lower levels (LINEAR min + LINEAR mip).
		LPDIRECT3DTEXTURE9 texture = nullptr;
		TEST_ASSERT(SUCCEEDED(D3DXCreateTexture(renderer.Device(), 16, 16, 5, 0, D3DFMT_A8R8G8B8,
												D3DPOOL_MANAGED, &texture)));
		for (int level = 0; level < 5; ++level)
		{
			const int size = std::max(1, 16 >> level);
			D3DLOCKED_RECT locked = {};
			TEST_ASSERT(SUCCEEDED(texture->LockRect(level, &locked, nullptr, 0)));
			for (int y = 0; y < size; ++y)
			{
				uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(locked.pBits) +
															(size_t)y * locked.Pitch);
				for (int x = 0; x < size; ++x)
				{
					const int cell = std::max(1, size / 4);
					const bool even = (((x / cell) + (y / cell)) & 1) == 0;
					row[x] = even ? D3DCOLOR_ARGB(255, 240, 240, 240) : D3DCOLOR_ARGB(255, 40, 90, 200);
				}
			}
			texture->UnlockRect(level);
		}
		BindTexture(texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		UnbindTexture(texture);
	}

	void SceneIncrementalState(Renderer& renderer)
	{
		Ortho(renderer);
		// Four draws in one frame, each with a different state: opaque, alpha
		// blend, alpha test, additive blend.
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(10.0f, 10.0f, 70.0f, 60.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 200, 90)));
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
		STATEMANAGER.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(50.0f, 30.0f, 110.0f, 80.0f, -0.5f, D3DCOLOR_ARGB(140, 220, 60, 50)));
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, 128);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(90.0f, 50.0f, 150.0f, 100.0f, -0.5f, D3DCOLOR_ARGB(200, 80, 120, 240)));
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
		STATEMANAGER.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(20.0f, 70.0f, 80.0f, 115.0f, -0.5f, D3DCOLOR_ARGB(90, 200, 200, 40)));
	}

	void SceneIncrementalOverdraw(Renderer& renderer)
	{
		Ortho(renderer);
		// Two frames without a clear in between: the second frame draws on top
		// of the first, so the target must persist across BeginScene/EndScene.
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
		STATEMANAGER.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(20.0f, 20.0f, 100.0f, 90.0f, -0.5f, D3DCOLOR_ARGB(200, 40, 120, 220)));
		STATEMANAGER.EndScene();
		STATEMANAGER.BeginScene();
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(60.0f, 40.0f, 140.0f, 110.0f, -0.5f, D3DCOLOR_ARGB(160, 230, 80, 60)));
	}

	// --- Parity fixtures -------------------------------------------------

	std::vector<VertexSpec> QuadSpec(float left, float top, float right, float bottom, float z,
									 uint32_t color, uint32_t specular, float u0, float v0,
									 float u1, float v1)
	{
		return {
			{left, top, z, color, specular, u0, v0},
			{right, top, z, color, specular, u1, v0},
			{right, bottom, z, color, specular, u1, v1},
			{left, top, z, color, specular, u0, v0},
			{right, bottom, z, color, specular, u1, v1},
			{left, bottom, z, color, specular, u0, v1},
		};
	}

	std::vector<VertexTwoTex> QuadTwoTex(float left, float top, float right, float bottom, float z,
										 uint32_t color)
	{
		return {
			{left, top, z, color, 0.0f, 0.0f, 0.0f, 0.0f},
			{right, top, z, color, 1.0f, 0.0f, 1.0f, 0.0f},
			{right, bottom, z, color, 1.0f, 1.0f, 1.0f, 1.0f},
			{left, top, z, color, 0.0f, 0.0f, 0.0f, 0.0f},
			{right, bottom, z, color, 1.0f, 1.0f, 1.0f, 1.0f},
			{left, bottom, z, color, 0.0f, 1.0f, 0.0f, 1.0f},
		};
	}

	std::vector<VertexNormal> QuadNormal(float left, float top, float right, float bottom, float z,
										 uint32_t color)
	{
		return {
			{left, top, z, 0.0f, 0.0f, 1.0f, color, 0.0f, 0.0f},
			{right, top, z, 0.0f, 0.0f, 1.0f, color, 1.0f, 0.0f},
			{right, bottom, z, 0.0f, 0.0f, 1.0f, color, 1.0f, 1.0f},
			{left, top, z, 0.0f, 0.0f, 1.0f, color, 0.0f, 0.0f},
			{right, bottom, z, 0.0f, 0.0f, 1.0f, color, 1.0f, 1.0f},
			{left, bottom, z, 0.0f, 0.0f, 1.0f, color, 0.0f, 1.0f},
		};
	}

	// Pins the documented D3DTA_SPECULAR alias (primary/diffuse colour)
	// and the D3DFVF_SPECULAR vertex-layout skip. The client never selects
	// D3DTA_SPECULAR in a texture stage (grep in client/ and neoeter/), so the
	// specular channel is carried for layout only and the alias is the pinned
	// contract.
	void SceneFvfSpecular(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_COLORVERTEX, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, FALSE);

		LPDIRECT3DTEXTURE9 dummy = CreateTexture(renderer.Device(), 4, 4,
			std::vector<uint32_t>(16, D3DCOLOR_ARGB(255, 10, 10, 10)));
		LPDIRECT3DTEXTURE9 solid = CreateTexture(renderer.Device(), 4, 4,
			std::vector<uint32_t>(16, D3DCOLOR_ARGB(255, 30, 200, 90)));
		TEST_ASSERT(dummy != nullptr && solid != nullptr);

		// Left: stage0 SELECTARG1 D3DTA_SPECULAR with a texture bound so the
		// backend stage path (not the facade CPU fold) evaluates the argument.
		STATEMANAGER.SetTexture(0, dummy);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_SPECULAR);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_SPECULAR);
		std::vector<VertexSpec> left = QuadSpec(20.0f, 20.0f, 70.0f, 100.0f, -0.5f,
			D3DCOLOR_ARGB(255, 200, 100, 50), D3DCOLOR_ARGB(255, 10, 20, 30), 0.0f, 0.0f, 1.0f, 1.0f);
		renderer.DrawFvf(kFvfSpec, D3DPT_TRIANGLELIST, 2, left.data(), sizeof(VertexSpec));

		// Right: MODULATE texture x diffuse with TEX1 after the 4-byte specular
		// channel; catches an FVF stride/offset mismatch.
		STATEMANAGER.SetTexture(0, solid);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		std::vector<VertexSpec> right = QuadSpec(90.0f, 20.0f, 140.0f, 100.0f, -0.5f,
			D3DCOLOR_ARGB(255, 255, 255, 255), D3DCOLOR_ARGB(255, 40, 50, 60), 0.0f, 0.0f, 1.0f, 1.0f);
		renderer.DrawFvf(kFvfSpec, D3DPT_TRIANGLELIST, 2, right.data(), sizeof(VertexSpec));

		UnbindTexture(solid);
		STATEMANAGER.SetTexture(0, nullptr);
		dummy->Release();
	}

	bool VerifyFvfSpecular(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "fvf_specular/alias_primary", 45, 60, 200, 100, 50, 255);
		ok &= ProbePixelBytes(image, "fvf_specular/texcoord_after_specular", 115, 60, 30, 200, 90, 255);
		return ok;
	}

	// Stage-1 MODULATEALPHA_ADDCOLOR two-pass specular split. Left quad
	// textureFactor alpha 128 (<0/255> base alpha) adds glow * 0.5; right quad
	// textureFactor alpha 0 gates the glow pass off.
	void SceneSpecularAddColor(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.0f);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);

		LPDIRECT3DTEXTURE9 base = CreateTexture(renderer.Device(), 4, 4,
			std::vector<uint32_t>(16, D3DCOLOR_ARGB(255, 80, 40, 20)));
		LPDIRECT3DTEXTURE9 glow = CreateTexture(renderer.Device(), 4, 4,
			std::vector<uint32_t>(16, D3DCOLOR_ARGB(255, 200, 180, 40)));
		TEST_ASSERT(base != nullptr && glow != nullptr);

		STATEMANAGER.SetTexture(0, base);
		STATEMANAGER.SetTexture(1, glow);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATEALPHA_ADDCOLOR);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR);

		std::vector<VertexNormal> left = QuadNormal(-1.5f, -1.2f, -0.15f, 1.2f, -1.0f,
			D3DCOLOR_ARGB(255, 255, 255, 255));
		STATEMANAGER.SetRenderState(D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(128, 255, 255, 255));
		renderer.DrawFvf(kFvfNormal, D3DPT_TRIANGLELIST, 2, left.data(), sizeof(VertexNormal));

		std::vector<VertexNormal> right = QuadNormal(0.15f, -1.2f, 1.5f, 1.2f, -1.0f,
			D3DCOLOR_ARGB(255, 255, 255, 255));
		STATEMANAGER.SetRenderState(D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(0, 255, 255, 255));
		renderer.DrawFvf(kFvfNormal, D3DPT_TRIANGLELIST, 2, right.data(), sizeof(VertexNormal));

		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
		STATEMANAGER.SetTexture(0, nullptr);
		STATEMANAGER.SetTexture(1, nullptr);
		base->Release();
		glow->Release();
	}

	bool VerifySpecularAddColor(const render::Image& image)
	{
		bool ok = true;
		const float a = 128.0f / 255.0f;
		const float er = (80.0f + 200.0f * a) / 255.0f;
		const float eg = (40.0f + 180.0f * a) / 255.0f;
		const float eb = (20.0f + 40.0f * a) / 255.0f;
		ok &= ProbePixel(image, "specular_addcolor/tfactor_alpha_128", 60, 60, er, eg, eb,
						 128.0f / 255.0f, 3);
		ok &= ProbePixelBytes(image, "specular_addcolor/tfactor_alpha_0", 101, 60, 80, 40, 20, 0, 3);
		return ok;
	}

	// Stage-1 alpha combine table vs GL SetStageAlphaCombine. Rows use
	// vertex alpha 64/128/191; columns are D3DTOP 1..10. Op 3 keeps arg1's
	// COMPLEMENT modifier on arg2's source (GL's operand mapping contract).
	void SceneStage1AlphaChain(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 tex0 = CreateTexture(renderer.Device(), 4, 4,
			std::vector<uint32_t>(16, D3DCOLOR_ARGB(200, 64, 128, 192)));
		LPDIRECT3DTEXTURE9 tex1 = CreateTexture(renderer.Device(), 4, 4,
			std::vector<uint32_t>(16, D3DCOLOR_ARGB(90, 255, 128, 0)));
		TEST_ASSERT(tex0 != nullptr && tex1 != nullptr);

		STATEMANAGER.SetTexture(0, tex0);
		STATEMANAGER.SetTexture(1, tex1);
		for (int s = 0; s < 2; ++s)
		{
			STATEMANAGER.SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
			STATEMANAGER.SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		}
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);

		const uint32_t alphas[3] = {64, 128, 191};
		for (uint32_t op = 1; op <= 10; ++op)
		{
			STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAOP, op);
			STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAARG1,
				(op == 3) ? (D3DTA_DIFFUSE | D3DTA_COMPLEMENT) : D3DTA_TEXTURE);
			STATEMANAGER.SetTextureStageState(1, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);

			std::vector<VertexTwoTex> vertices;
			for (int row = 0; row < 3; ++row)
			{
				const int col = (int)op - 1;
				const float x0 = 3.0f + col * 15.0f;
				const float y0 = 8.0f + row * 36.0f;
				const uint32_t color = D3DCOLOR_ARGB((int)alphas[row], 255, 255, 255);
				auto quad = QuadTwoTex(x0, y0, x0 + 12.0f, y0 + 32.0f, -0.5f, color);
				vertices.insert(vertices.end(), quad.begin(), quad.end());
			}
			renderer.DrawFvf(kFvfTwoTex, D3DPT_TRIANGLELIST, 6, vertices.data(), sizeof(VertexTwoTex));
		}

		STATEMANAGER.SetTexture(0, nullptr);
		STATEMANAGER.SetTexture(1, nullptr);
		tex0->Release();
		tex1->Release();
	}

	bool VerifyStage1AlphaChain(const render::Image& image)
	{
		bool ok = true;
		const float tex0a = 200.0f / 255.0f;
		const float tex1a = 90.0f / 255.0f;
		const uint32_t alphas[3] = {64, 128, 191};
		for (uint32_t op = 1; op <= 10; ++op)
		{
			const int col = (int)op - 1;
			for (int row = 0; row < 3; ++row)
			{
				const float va = alphas[row] / 255.0f;
				float out = 0.0f;
				switch (op)
				{
					case 1: out = tex0a; break;                    // DISABLE: previous
					case 2: out = tex1a; break;                    // SELECTARG1 texture
					case 3: out = 1.0f - va; break;                // GL: arg1 modifier on arg2 source
					case 4: case 5: case 6: case 9: out = tex1a * va; break;
					case 7: case 8: out = tex1a + va; break;       // GL_ADD (no signed bias)
					case 10: out = tex1a - va; break;
					default: out = tex1a * va; break;
				}
				out = std::min(std::max(out, 0.0f), 1.0f);
				const int x = 3 + col * 15 + 6;
				const int y = 8 + row * 36 + 16;
				char label[64];
				std::snprintf(label, sizeof(label), "stage1_alpha/op%u/va%u", op, alphas[row]);
				ok &= ProbePixel(image, label, x, y, 1.0f, 128.0f / 255.0f, 0.0f, out);
			}
		}
		return ok;
	}

	// Full D3DTOP colour table (ops 1..21, 25, 26) with fixed
	// texel/diffuse/textureFactor values, one quad per op; probes assert the
	// D3D formula at each quad centre.
	void SceneTexOpMatrix(Renderer& renderer)
	{
		Ortho(renderer);
		LPDIRECT3DTEXTURE9 texture = CreateTexture(renderer.Device(), 4, 4,
			std::vector<uint32_t>(16, D3DCOLOR_ARGB(153, 204, 102, 51)));
		TEST_ASSERT(texture != nullptr);

		STATEMANAGER.SetTexture(0, texture);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetRenderState(D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(255, 51, 102, 204));
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG0, D3DTA_TFACTOR);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);

		const uint32_t ops[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19,
								20, 21, 25, 26};
		for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i)
		{
			const int col = (int)i % 6;
			const int row = (int)i / 6;
			const float x0 = 2.0f + col * 26.0f;
			const float y0 = 3.0f + row * 29.0f;
			STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, ops[i]);
			renderer.Draw(D3DPT_TRIANGLELIST, 2,
				Quad(x0, y0, x0 + 22.0f, y0 + 25.0f, -0.5f,
					 D3DCOLOR_ARGB(128, 77, 153, 230), 0.0f, 0.0f, 1.0f, 1.0f));
		}

		STATEMANAGER.SetTexture(0, nullptr);
		texture->Release();
	}

	bool VerifyTexOpMatrix(const render::Image& image)
	{
		bool ok = true;
		const uint32_t ops[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19,
								20, 21, 25, 26};
		const float s0[3] = {204.0f / 255.0f, 102.0f / 255.0f, 51.0f / 255.0f};
		const float s1[3] = {77.0f / 255.0f, 153.0f / 255.0f, 230.0f / 255.0f};
		const float tf[3] = {51.0f / 255.0f, 102.0f / 255.0f, 204.0f / 255.0f};
		const float texA = 153.0f / 255.0f;
		const float difA = 128.0f / 255.0f;
		const float tfA = 1.0f;
		for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i)
		{
			float out[3] = {0.0f, 0.0f, 0.0f};
			for (int c = 0; c < 3; ++c)
			{
				const float a = s0[c], b = s1[c], t = tf[c];
				float v = 0.0f;
				switch (ops[i])
				{
					case 1: v = b; break;                     // DISABLE: primary (stage 0)
					case 2: v = a; break;
					case 3: v = b; break;
					case 4: v = a * b; break;
					case 5: v = a * b * 2.0f; break;
					case 6: v = a * b * 4.0f; break;
					case 7: v = a + b; break;
					case 8: v = a + b - 0.5f; break;
					case 9: v = (a + b - 0.5f) * 2.0f; break;
					case 10: v = a - b; break;
					case 11: v = a + b * (1.0f - a); break;
					case 12: v = a * difA + b * (1.0f - difA); break;
					case 13: v = a * texA + b * (1.0f - texA); break;
					case 14: v = a * tfA + b * (1.0f - tfA); break;
					case 15: v = a + b * (1.0f - texA); break;
					case 16: v = a * difA + b * (1.0f - difA); break;
					case 17: v = a; break;
					case 18: v = a + texA * b; break;
					case 19: v = a * b + texA; break;
					case 20: v = a + (1.0f - texA) * b; break;
					case 21: v = (1.0f - a) * b + texA; break;
					case 25: v = t + a * b; break;
					case 26: v = t * a + (1.0f - t) * b; break;
					default: v = a * b; break;
				}
				out[c] = std::min(std::max(v, 0.0f), 1.0f);
			}
			const int col = (int)i % 6;
			const int row = (int)i / 6;
			const int x = 2 + col * 26 + 11;
			const int y = 3 + row * 29 + 12;
			char label[64];
			std::snprintf(label, sizeof(label), "texop_matrix/op%u", ops[i]);
			ok &= ProbePixel(image, label, x, y, out[0], out[1], out[2], texA, 3);
		}
		return ok;
	}

	// ---------------------------------------------------------------------------
	// Render targets, depth of field, target lifecycle
	// ---------------------------------------------------------------------------

	void OrthoSize(Renderer& renderer, float width, float height)
	{
		renderer.SetOrtho2D(width, height, 1.0f);
		renderer.IdentityWorldView();
	}

	void SetViewportRect(Renderer& renderer, DWORD x, DWORD y, DWORD width, DWORD height)
	{
		D3DVIEWPORT9 viewport = {x, y, width, height, 0.0f, 1.0f};
		renderer.Device()->SetViewport(&viewport);
	}

	bool CreateRenderTarget(LPDIRECT3DDEVICE9 device, int width, int height,
							LPDIRECT3DTEXTURE9* texture, LPDIRECT3DSURFACE9* surface)
	{
		if (FAILED(device->CreateTexture((UINT)width, (UINT)height, 1, D3DUSAGE_RENDERTARGET,
										 D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, texture, nullptr)))
			return false;
		if (FAILED((*texture)->GetSurfaceLevel(0, surface)))
		{
			(*texture)->Release();
			*texture = nullptr;
			return false;
		}
		return true;
	}

	LPDIRECT3DTEXTURE9 MakeCheckerTextureRect(LPDIRECT3DDEVICE9 device, int width, int height, int cell,
											   uint32_t even, uint32_t odd)
	{
		std::vector<uint32_t> pixels((size_t)width * height);
		for (int y = 0; y < height; ++y)
			for (int x = 0; x < width; ++x)
				pixels[(size_t)y * width + x] = (((x / cell) + (y / cell)) & 1) ? odd : even;
		return CreateTexture(device, width, height, pixels);
	}

	void BindSampled(LPDIRECT3DTEXTURE9 texture)
	{
		STATEMANAGER.SetTexture(0, texture);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	}

	void DrawSampledQuad(Renderer& renderer, LPDIRECT3DTEXTURE9 texture,
						 float left, float top, float right, float bottom)
	{
		BindSampled(texture);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(left, top, right, bottom, -0.5f,
								   D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
	}

	double RegionHorizontalContrast(const render::Image& image, int x0, int y0, int width, int height)
	{
		double sum = 0.0;
		long count = 0;
		for (int y = y0; y < y0 + height && y < image.height; ++y)
		{
			for (int x = x0; x + 1 < x0 + width && x + 1 < image.width; ++x)
			{
				const uint8_t* a = &image.rgba[((size_t)y * image.width + x) * 4];
				const uint8_t* b = a + 4;
				sum += std::abs((int)a[0] - (int)b[0]) + std::abs((int)a[1] - (int)b[1]) +
					   std::abs((int)a[2] - (int)b[2]);
				count += 3;
			}
		}
		return count > 0 ? sum / (double)count : 0.0;
	}

	int RegionChannelSpread(const render::Image& image, int x0, int y0, int width, int height)
	{
		int lo[3] = {255, 255, 255};
		int hi[3] = {0, 0, 0};
		for (int y = y0; y < y0 + height && y < image.height; ++y)
		{
			for (int x = x0; x < x0 + width && x < image.width; ++x)
			{
				const uint8_t* p = &image.rgba[((size_t)y * image.width + x) * 4];
				for (int c = 0; c < 3; ++c)
				{
					lo[c] = std::min(lo[c], (int)p[c]);
					hi[c] = std::max(hi[c], (int)p[c]);
				}
			}
		}
		int spread = 0;
		for (int c = 0; c < 3; ++c)
			spread = std::max(spread, hi[c] - lo[c]);
		return spread;
	}

	void DrainRendererErrors()
	{
#if !defined(OPENMT2_RENDERER_VK)
		while (glGetError() != GL_NO_ERROR) {}
#endif
	}

	// Two differently sized colour targets alternating with the backbuffer,
	// a depth-only surface and a sampleable depth texture, depth occlusion, colour
	// rebind detaching depth, viewport/state restoration.
	void SceneRttTargets(Renderer& renderer)
	{
		LPDIRECT3DDEVICE9 device = renderer.Device();
		LPDIRECT3DTEXTURE9 rtA = nullptr;
		LPDIRECT3DTEXTURE9 rtB = nullptr;
		LPDIRECT3DSURFACE9 surfA = nullptr;
		LPDIRECT3DSURFACE9 surfB = nullptr;
		LPDIRECT3DSURFACE9 depthA = nullptr;
		LPDIRECT3DTEXTURE9 depthB = nullptr;
		TEST_ASSERT(CreateRenderTarget(device, 80, 60, &rtA, &surfA));
		TEST_ASSERT(CreateRenderTarget(device, 60, 72, &rtB, &surfB));
		TEST_ASSERT(SUCCEEDED(device->CreateDepthStencilSurface(80, 60, D3DFMT_D24S8,
				D3DMULTISAMPLE_NONE, 0, TRUE, &depthA, nullptr)));
		TEST_ASSERT(SUCCEEDED(device->CreateDepthTexture(60, 72, &depthB)));

		// Target A (80x60): depth-only surface, far/near/late depth occlusion.
		device->SetRenderTarget(0, surfA);
		device->SetDepthStencilSurface(depthA);
		SetViewportRect(renderer, 0, 0, 80, 60);
		OrthoSize(renderer, 80.0f, 60.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		STATEMANAGER.SetTexture(0, nullptr);
		device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
					  D3DCOLOR_ARGB(255, 16, 32, 48), 1.0f, 0);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(10.0f, 10.0f, 70.0f, 50.0f, -0.8f, D3DCOLOR_ARGB(255, 40, 80, 200)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(20.0f, 20.0f, 50.0f, 40.0f, -0.2f, D3DCOLOR_ARGB(255, 220, 50, 40)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(20.0f, 20.0f, 50.0f, 40.0f, -0.9f, D3DCOLOR_ARGB(255, 60, 220, 60)));

		// Target B (60x72): sampleable depth texture, its own size and clear colour.
		device->SetRenderTarget(0, surfB);
		device->SetDepthTexture(depthB);
		SetViewportRect(renderer, 0, 0, 60, 72);
		OrthoSize(renderer, 60.0f, 72.0f);
		device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
					  D3DCOLOR_ARGB(255, 32, 24, 20), 1.0f, 0);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(4.0f, 4.0f, 56.0f, 68.0f, -0.7f, D3DCOLOR_ARGB(255, 30, 180, 60)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(8.0f, 8.0f, 40.0f, 48.0f, -0.3f, D3DCOLOR_ARGB(255, 230, 210, 30)));

		// Colour rebind of A detaches the depth attachment: the z=0.5 quad passes
		// over the red near quad (depth 0.2) only when depth was detached.
		device->SetRenderTarget(0, surfA);
		SetViewportRect(renderer, 0, 0, 80, 60);
		OrthoSize(renderer, 80.0f, 60.0f);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(20.0f, 20.0f, 35.0f, 30.0f, -0.5f, D3DCOLOR_ARGB(255, 200, 40, 200)));

		// Backbuffer: composite both targets 1:1 and add a HUD marker afterwards.
		device->SetRenderTarget(0, nullptr);
		device->SetDepthStencilSurface(nullptr);
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		OrthoSize(renderer, static_cast<float>(kWidth), static_cast<float>(kHeight));
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		device->Clear(0, nullptr, D3DCLEAR_TARGET, kBackground, 1.0f, 0);
		DrawSampledQuad(renderer, rtA, 0.0f, 0.0f, 80.0f, 60.0f);
		DrawSampledQuad(renderer, rtB, 80.0f, 12.0f, 140.0f, 84.0f);
		STATEMANAGER.SetTexture(0, nullptr);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(150.0f, 100.0f, 160.0f, 110.0f, -0.5f, D3DCOLOR_ARGB(255, 10, 200, 10)));

		surfA->Release();
		rtA->Release();
		surfB->Release();
		rtB->Release();
		depthA->Release();
		depthB->Release();
	}

	bool VerifyRttTargets(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "rtt_targets/a_far_blue", 12, 12, 40, 80, 200, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/a_near_red", 45, 30, 220, 50, 40, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/a_rebind_no_depth", 25, 25, 200, 40, 200, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/a_clear_colour", 5, 55, 16, 32, 48, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/b_near_yellow", 100, 32, 230, 210, 30, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/b_far_green", 130, 72, 30, 180, 60, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/b_clear_colour", 82, 14, 32, 24, 20, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/backbuffer_outside", 10, 70, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/backbuffer_corner", 150, 10, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_targets/hud_after_rt", 155, 105, 10, 200, 10, 255, 3);
		return ok;
	}

	// Complete/incomplete/lost handles, depth-only clear, wrong-kind
	// handle fallback, colour rebind detaching depth, clear on default target.
	void SceneRttHandles(Renderer& renderer)
	{
		LPDIRECT3DDEVICE9 device = renderer.Device();
		LPDIRECT3DTEXTURE9 rtC = nullptr;
		LPDIRECT3DSURFACE9 surfC = nullptr;
		LPDIRECT3DSURFACE9 depthC = nullptr;
		LPDIRECT3DTEXTURE9 depthTex = nullptr;
		LPDIRECT3DSURFACE9 surfDT = nullptr;
		TEST_ASSERT(CreateRenderTarget(device, 48, 40, &rtC, &surfC));
		TEST_ASSERT(SUCCEEDED(device->CreateDepthStencilSurface(48, 40, D3DFMT_D24S8,
				D3DMULTISAMPLE_NONE, 0, TRUE, &depthC, nullptr)));
		TEST_ASSERT(SUCCEEDED(device->CreateDepthTexture(48, 40, &depthTex)));
		TEST_ASSERT(SUCCEEDED(depthTex->GetSurfaceLevel(0, &surfDT)));

		device->SetRenderTarget(0, surfC);
		device->SetDepthStencilSurface(depthC);
		SetViewportRect(renderer, 0, 0, 48, 40);
		OrthoSize(renderer, 48.0f, 40.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		STATEMANAGER.SetTexture(0, nullptr);
		device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
					  D3DCOLOR_ARGB(255, 48, 48, 48), 1.0f, 0);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(8.0f, 8.0f, 40.0f, 32.0f, -0.2f, D3DCOLOR_ARGB(255, 200, 60, 50)));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(8.0f, 8.0f, 40.0f, 32.0f, -0.8f, D3DCOLOR_ARGB(255, 40, 200, 60)));
		// Depth-only clear: the z=0.8 blue quad now passes over the cleared depth.
		device->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(8.0f, 8.0f, 40.0f, 32.0f, -0.8f, D3DCOLOR_ARGB(255, 50, 90, 230)));
		// Occlusion on restored depth: the z=0.9 green quad is rejected inside
		// the blue region and lands on the cleared-border depth only.
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(28.0f, 24.0f, 44.0f, 36.0f, -0.9f, D3DCOLOR_ARGB(255, 40, 200, 60)));

		// Incomplete handle at the seam: a texture that was never uploaded has no
		// storage; draws and clears against it must be no-ops like an incomplete FBO.
		IRenderBackend& backend = Platform_GetRenderBackend();
		const RenderHandle empty = backend.CreateTexture();
		backend.BindRenderTarget(empty);
		device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000, 1.0f, 0);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(0.0f, 0.0f, 48.0f, 40.0f, -0.5f, D3DCOLOR_ARGB(255, 40, 200, 60)));
		DrainRendererErrors();
		backend.Destroy(empty);
		backend.BindDefaultRenderTarget();

		// Colour rebind of C detaches depth: the z=0.95 yellow quad passes over
		// the z=0.8 blue region only without a depth attachment.
		device->SetRenderTarget(0, surfC);
		SetViewportRect(renderer, 0, 0, 48, 40);
		OrthoSize(renderer, 48.0f, 40.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(4.0f, 4.0f, 16.0f, 16.0f, -0.95f, D3DCOLOR_ARGB(255, 230, 210, 30)));

		// Wrong-kind handle (a depth texture used as colour target): falls back to
		// the default target, so the following clear lands on the backbuffer.
		device->SetRenderTarget(0, surfDT);
		device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF404040, 1.0f, 0);
		device->SetRenderTarget(0, nullptr);

		// Lost handle at the seam: invalid slot/generation falls back to default.
		backend.BindRenderTarget(RenderHandle{999, 1});
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		OrthoSize(renderer, static_cast<float>(kWidth), static_cast<float>(kHeight));
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		STATEMANAGER.SetTexture(0, nullptr);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(100.0f, 60.0f, 140.0f, 90.0f, -0.5f, D3DCOLOR_ARGB(255, 180, 90, 220)));
		backend.BindDefaultRenderTarget();

		DrawSampledQuad(renderer, rtC, 0.0f, 0.0f, 48.0f, 40.0f);
		STATEMANAGER.SetTexture(0, nullptr);

		surfDT->Release();
		depthTex->Release();
		surfC->Release();
		rtC->Release();
		depthC->Release();
	}

	bool VerifyRttHandles(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "rtt_handles/depth_clear_blue", 24, 20, 50, 90, 230, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_handles/depth_occlusion", 36, 30, 50, 90, 230, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_handles/depth_border", 42, 30, 40, 200, 60, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_handles/incomplete_noop", 2, 2, 48, 48, 48, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_handles/rebind_no_depth", 10, 10, 230, 210, 30, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_handles/wrong_kind_clear", 64, 64, 64, 64, 64, 255, 3);
		ok &= ProbePixelBytes(image, "rtt_handles/lost_handle_fallback", 120, 75, 180, 90, 220, 255, 3);
		return ok;
	}

	// Clear before the viewport matches the target, depth-only clear, clear
	// ignoring the viewport on the backbuffer, viewport/state restoration.
	void SceneClearBeforeViewport(Renderer& renderer)
	{
		LPDIRECT3DDEVICE9 device = renderer.Device();
		LPDIRECT3DTEXTURE9 rtD = nullptr;
		LPDIRECT3DSURFACE9 surfD = nullptr;
		LPDIRECT3DSURFACE9 depthD = nullptr;
		TEST_ASSERT(CreateRenderTarget(device, 64, 48, &rtD, &surfD));
		TEST_ASSERT(SUCCEEDED(device->CreateDepthStencilSurface(64, 48, D3DFMT_D24S8,
				D3DMULTISAMPLE_NONE, 0, TRUE, &depthD, nullptr)));

		// The viewport is still the 160x120 backbuffer one while target D is bound:
		// the clear must cover the whole 64x48 target anyway.
		device->SetRenderTarget(0, surfD);
		device->SetDepthStencilSurface(depthD);
		device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
					  D3DCOLOR_ARGB(255, 17, 34, 51), 1.0f, 7);
		SetViewportRect(renderer, 0, 0, 64, 48);
		OrthoSize(renderer, 64.0f, 48.0f);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		STATEMANAGER.SetTexture(0, nullptr);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(8.0f, 8.0f, 56.0f, 40.0f, -0.2f, D3DCOLOR_ARGB(255, 200, 60, 50)));
		device->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(8.0f, 8.0f, 56.0f, 40.0f, -0.8f, D3DCOLOR_ARGB(255, 50, 90, 220)));

		// Clear the backbuffer while the viewport is still 64x48: the clear must
		// cover the whole 160x120 backbuffer, independent of the viewport.
		device->SetRenderTarget(0, nullptr);
		device->SetDepthStencilSurface(nullptr);
		device->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 68, 85, 102), 1.0f, 0);
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		OrthoSize(renderer, static_cast<float>(kWidth), static_cast<float>(kHeight));
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(70.0f, 50.0f, 90.0f, 70.0f, -0.5f, D3DCOLOR_ARGB(255, 200, 120, 40)));
		DrawSampledQuad(renderer, rtD, 0.0f, 0.0f, 64.0f, 48.0f);
		STATEMANAGER.SetTexture(0, nullptr);

		surfD->Release();
		rtD->Release();
		depthD->Release();
	}

	bool VerifyClearBeforeViewport(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "clear_before_viewport/depth_clear_blue", 30, 24, 50, 90, 220, 255, 3);
		ok &= ProbePixelBytes(image, "clear_before_viewport/target_clear_corner", 60, 44, 17, 34, 51, 255, 3);
		ok &= ProbePixelBytes(image, "clear_before_viewport/full_clear_top", 140, 20, 68, 85, 102, 255, 3);
		ok &= ProbePixelBytes(image, "clear_before_viewport/full_clear_bottom", 120, 100, 68, 85, 102, 255, 3);
		ok &= ProbePixelBytes(image, "clear_before_viewport/marker", 80, 60, 200, 120, 40, 255, 3);
		return ok;
	}

	// Depth of field over a perspective scene: the near focus plane stays
	// sharp, the far background is blurred by the 12-tap disc, HUD stays crisp.
	void SceneDofQuad(Renderer& renderer)
	{
		LPDIRECT3DDEVICE9 device = renderer.Device();
		LPDIRECT3DTEXTURE9 rtS = nullptr;
		LPDIRECT3DSURFACE9 surfS = nullptr;
		LPDIRECT3DTEXTURE9 depthS = nullptr;
		TEST_ASSERT(CreateRenderTarget(device, kWidth, kHeight, &rtS, &surfS));
		TEST_ASSERT(SUCCEEDED(device->CreateDepthTexture(kWidth, kHeight, &depthS)));
		LPDIRECT3DTEXTURE9 farTex = MakeCheckerTextureRect(device, kWidth, kHeight, 1,
				D3DCOLOR_ARGB(255, 255, 255, 255), D3DCOLOR_ARGB(255, 0, 0, 0));
		LPDIRECT3DTEXTURE9 nearTex = MakeCheckerTextureRect(device, 80, kHeight, 1,
				D3DCOLOR_ARGB(255, 250, 240, 200), D3DCOLOR_ARGB(255, 20, 30, 60));
		TEST_ASSERT(farTex != nullptr && nearTex != nullptr);

		device->SetRenderTarget(0, surfS);
		device->SetDepthTexture(depthS);
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000, 1.0f, 0);

		// Eye at (0,0,3) looking at the origin, 60 degrees vertical FOV,
		// near 0.5 far 100: viewZ 30 for the far quad (world z=-27) and viewZ 5
		// for the near quad (world z=-2).
		Perspective(renderer, 0.0f, 0.0f, 3.0f);
		const float tanHalf = std::tan(30.0f * 3.14159265358979323846f / 180.0f);
		const float halfH30 = tanHalf * 30.0f;
		const float halfW30 = halfH30 * (float)kWidth / (float)kHeight;
		const float halfH5 = tanHalf * 5.0f;
		const float halfW5 = halfH5 * (float)kWidth / (float)kHeight;
		const uint32_t white = D3DCOLOR_ARGB(255, 255, 255, 255);

		BindSampled(farTex);
		{
			std::vector<Vertex> v = {
				{-halfW30, halfH30, -27.0f, white, 0.0f, 0.0f},
				{halfW30, halfH30, -27.0f, white, 1.0f, 0.0f},
				{halfW30, -halfH30, -27.0f, white, 1.0f, 1.0f},
				{-halfW30, halfH30, -27.0f, white, 0.0f, 0.0f},
				{halfW30, -halfH30, -27.0f, white, 1.0f, 1.0f},
				{-halfW30, -halfH30, -27.0f, white, 0.0f, 1.0f},
			};
			renderer.Draw(D3DPT_TRIANGLELIST, 2, v);
		}
		BindSampled(nearTex);
		{
			std::vector<Vertex> v = {
				{-halfW5, halfH5, -2.0f, white, 0.0f, 0.0f},
				{0.0f, halfH5, -2.0f, white, 1.0f, 0.0f},
				{0.0f, -halfH5, -2.0f, white, 1.0f, 1.0f},
				{-halfW5, halfH5, -2.0f, white, 0.0f, 0.0f},
				{0.0f, -halfH5, -2.0f, white, 1.0f, 1.0f},
				{-halfW5, -halfH5, -2.0f, white, 0.0f, 1.0f},
			};
			renderer.Draw(D3DPT_TRIANGLELIST, 2, v);
		}
		STATEMANAGER.SetTexture(0, nullptr);

		device->SetRenderTarget(0, nullptr);
		device->SetDepthStencilSurface(nullptr);
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);

		DepthOfFieldParams params;
		params.nearZ = 0.5f;
		params.farZ = 100.0f;
		params.focusDistance = 5.0f;
		params.focusRange = 2.0f;
		params.blurRadius = 4.0f;
		TEST_ASSERT(SUCCEEDED(device->PostProcessDepthOfField(rtS, depthS, params)));

		// HUD drawn after the composite must stay sharp and untouched.
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		OrthoSize(renderer, static_cast<float>(kWidth), static_cast<float>(kHeight));
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(136.0f, 4.0f, 156.0f, 16.0f, -0.5f, D3DCOLOR_ARGB(255, 250, 240, 30)));

		surfS->Release();
		rtS->Release();
		depthS->Release();
		farTex->Release();
		nearTex->Release();
	}

	bool VerifyDofQuad(const render::Image& image)
	{
		bool ok = true;
		const double nearContrast = RegionHorizontalContrast(image, 6, 40, 60, 40);
		const double farContrast = RegionHorizontalContrast(image, 92, 40, 56, 40);
		const int nearSpread = RegionChannelSpread(image, 6, 40, 60, 40);
		const int farSpread = RegionChannelSpread(image, 92, 40, 56, 40);
		std::printf("[info] dof_quad contrast near=%.1f far=%.1f spread near=%d far=%d\n",
					nearContrast, farContrast, nearSpread, farSpread);
		ok &= nearContrast >= 100.0;
		ok &= farContrast <= 70.0;
		ok &= nearSpread >= 150;
		ok &= farSpread <= 120;
		ok &= ProbePixelBytes(image, "dof_quad/near_sharp_texel", 74, 60, 250, 240, 200, 255, 4);
		ok &= ProbePixelBytes(image, "dof_quad/hud_after_composite", 146, 10, 250, 240, 30, 255, 3);
		return ok;
	}

	// Depth of field over a linear depth gradient: focus band sharp, the far
	// side fully blurred.
	void SceneDofGradient(Renderer& renderer)
	{
		LPDIRECT3DDEVICE9 device = renderer.Device();
		LPDIRECT3DTEXTURE9 rtS = nullptr;
		LPDIRECT3DSURFACE9 surfS = nullptr;
		LPDIRECT3DTEXTURE9 depthS = nullptr;
		TEST_ASSERT(CreateRenderTarget(device, kWidth, kHeight, &rtS, &surfS));
		TEST_ASSERT(SUCCEEDED(device->CreateDepthTexture(kWidth, kHeight, &depthS)));
		LPDIRECT3DTEXTURE9 checker = MakeCheckerTextureRect(device, kWidth, kHeight, 1,
				D3DCOLOR_ARGB(255, 255, 255, 255), D3DCOLOR_ARGB(255, 0, 0, 0));
		TEST_ASSERT(checker != nullptr);

		device->SetRenderTarget(0, surfS);
		device->SetDepthTexture(depthS);
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000, 1.0f, 0);

		// Centered orthographic projection with z mapped directly to depth [0,1]:
		// the tilted quad writes a linear depth gradient from 0.30 (left) to 0.95
		// (right) while the checker texture maps 1:1 onto the 160x120 target.
		renderer.SetOrtho3D(static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, -1.0f);
		renderer.IdentityWorldView();
		const uint32_t white = D3DCOLOR_ARGB(255, 255, 255, 255);
		BindSampled(checker);
		{
			std::vector<Vertex> v = {
				{-80.0f, 60.0f, 0.30f, white, 0.0f, 0.0f},
				{80.0f, 60.0f, 0.95f, white, 1.0f, 0.0f},
				{80.0f, -60.0f, 0.95f, white, 1.0f, 1.0f},
				{-80.0f, 60.0f, 0.30f, white, 0.0f, 0.0f},
				{80.0f, -60.0f, 0.95f, white, 1.0f, 1.0f},
				{-80.0f, -60.0f, 0.30f, white, 0.0f, 1.0f},
			};
			renderer.Draw(D3DPT_TRIANGLELIST, 2, v);
		}
		STATEMANAGER.SetTexture(0, nullptr);

		device->SetRenderTarget(0, nullptr);
		device->SetDepthStencilSurface(nullptr);
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);

		DepthOfFieldParams params;
		params.nearZ = 0.5f;
		params.farZ = 100.0f;
		params.focusDistance = 1.24f;
		params.focusRange = 0.5f;
		params.blurRadius = 4.0f;
		TEST_ASSERT(SUCCEEDED(device->PostProcessDepthOfField(rtS, depthS, params)));

		surfS->Release();
		rtS->Release();
		depthS->Release();
		checker->Release();
	}

	bool VerifyDofGradient(const render::Image& image)
	{
		bool ok = true;
		const double leftContrast = RegionHorizontalContrast(image, 12, 45, 28, 30);
		const double midContrast = RegionHorizontalContrast(image, 65, 45, 30, 30);
		const double rightContrast = RegionHorizontalContrast(image, 128, 45, 28, 30);
		const int leftSpread = RegionChannelSpread(image, 12, 45, 28, 30);
		const int rightSpread = RegionChannelSpread(image, 128, 45, 28, 30);
		std::printf("[info] dof_gradient contrast left=%.1f mid=%.1f right=%.1f spread left=%d right=%d\n",
					leftContrast, midContrast, rightContrast, leftSpread, rightSpread);
		ok &= leftContrast >= 80.0;
		ok &= midContrast >= 80.0;
		ok &= rightContrast <= 70.0;
		ok &= leftSpread >= 150;
		ok &= rightSpread <= 120;
		ok &= ProbePixelBytes(image, "dof_gradient/focus_texel", 20, 60, 255, 255, 255, 255, 4);
		return ok;
	}

	// ---------------------------------------------------------------------------
	// Fill mode (wireframe / point) and point / line primitives
	// ---------------------------------------------------------------------------

	// D3DRS_FILLMODE = WIREFRAME on a triangle, then SOLID for the small
	// triangle below it: wireframe must draw edges only, solid must still fill
	// (fill mode is restored, not latched).
	void SceneFillWireframe(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_FILLMODE, D3DFILL_WIREFRAME);
		std::vector<Vertex> tri = {
			{30.0f, 20.0f, -0.5f, D3DCOLOR_ARGB(255, 240, 200, 60), 0.0f, 0.0f},
			{130.0f, 20.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 120), 0.0f, 0.0f},
			{80.0f, 100.0f, -0.5f, D3DCOLOR_ARGB(255, 80, 120, 240), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 1, tri);
		STATEMANAGER.SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
		renderer.Draw(D3DPT_TRIANGLELIST, 1, {
			{80.0f, 104.0f, -0.5f, D3DCOLOR_ARGB(255, 200, 40, 40), 0.0f, 0.0f},
			{120.0f, 104.0f, -0.5f, D3DCOLOR_ARGB(255, 200, 40, 40), 0.0f, 0.0f},
			{100.0f, 118.0f, -0.5f, D3DCOLOR_ARGB(255, 200, 40, 40), 0.0f, 0.0f},
		});
	}

	bool VerifyFillWireframe(const render::Image& image)
	{
		bool ok = true;
		// Triangle interior (around the centroid) stays background.
		const int bgInterior = CountPixelsDifferent(image, 70, 45, 90, 65,
													(int)((kBackground >> 16) & 0xFF),
													(int)((kBackground >> 8) & 0xFF),
													(int)(kBackground & 0xFF), 6);
		// Edges are drawn: the top edge spans x=30..130 at y=20.
		const int topEdge = CountPixelsDifferent(image, 32, 19, 128, 22,
												 (int)((kBackground >> 16) & 0xFF),
												 (int)((kBackground >> 8) & 0xFF),
												 (int)(kBackground & 0xFF), 6);
		// The SOLID triangle below is still filled (red at its centre).
		const int solid = CountPixelsNear(image, 95, 108, 106, 114, 200, 40, 40, 6);
		std::printf("[info] fill_wireframe interior=%d top_edge=%d solid=%d\n", bgInterior, topEdge, solid);
		if (std::strcmp(kRendererTag, "GLES") == 0)
		{
			// Documented API limit: OpenGL ES has no polygon mode, the state is
			// logged and drawn solid. The 20x20 interior rect is fully filled.
			ok &= bgInterior == 400;
		}
		else
		{
			ok &= bgInterior == 0;
			ok &= topEdge >= 60;
		}
		ok &= solid >= 20;
		return ok;
	}

	// D3DRS_FILLMODE = POINT: polygon fill rasterizes the triangle vertices as
	// single-pixel points; the interior stays background.
	void SceneFillPoint(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_FILLMODE, D3DFILL_POINT);
		std::vector<Vertex> tri = {
			{30.0f, 30.0f, -0.5f, D3DCOLOR_ARGB(255, 250, 80, 80), 0.0f, 0.0f},
			{130.0f, 30.0f, -0.5f, D3DCOLOR_ARGB(255, 80, 250, 80), 0.0f, 0.0f},
			{80.0f, 100.0f, -0.5f, D3DCOLOR_ARGB(255, 80, 80, 250), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_TRIANGLELIST, 1, tri);
		STATEMANAGER.SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
	}

	bool VerifyFillPoint(const render::Image& image)
	{
		bool ok = true;
		const int interior = CountPixelsDifferent(image, 60, 50, 100, 70,
												  (int)((kBackground >> 16) & 0xFF),
												  (int)((kBackground >> 8) & 0xFF),
												  (int)(kBackground & 0xFF), 6);
		const int total = CountPixelsDifferent(image, 0, 0, kWidth, kHeight,
											   (int)((kBackground >> 16) & 0xFF),
											   (int)((kBackground >> 8) & 0xFF),
											   (int)(kBackground & 0xFF), 6);
		std::printf("[info] fill_point interior=%d total=%d\n", interior, total);
		if (std::strcmp(kRendererTag, "GLES") == 0)
		{
			// Documented API limit: no polygon mode, drawn solid (full triangle
			// interior + edges = 3450 pixels).
			ok &= interior == 800;
			ok &= total > 1000;
		}
		else
		{
			ok &= interior == 0;
			ok &= total >= 3 && total <= 16;
		}
		return ok;
	}

	// D3DPT_POINTLIST: each vertex is a one-pixel point (gl_PointSize 1).
	void ScenePointList(Renderer& renderer)
	{
		Ortho(renderer);
		std::vector<Vertex> points = {
			{20.0f, 20.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 60, 60), 0.0f, 0.0f},
			{80.0f, 60.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 255, 60), 0.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 60, 255), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_POINTLIST, 3, points);
	}

	bool VerifyPointList(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "pointlist/red", 20, 20, 255, 60, 60, 255, 8);
		ok &= ProbePixelBytes(image, "pointlist/green", 80, 60, 60, 255, 60, 255, 8);
		ok &= ProbePixelBytes(image, "pointlist/blue", 140, 100, 60, 60, 255, 255, 8);
		const int total = CountPixelsDifferent(image, 0, 0, kWidth, kHeight,
											   (int)((kBackground >> 16) & 0xFF),
											   (int)((kBackground >> 8) & 0xFF),
											   (int)(kBackground & 0xFF), 6);
		std::printf("[info] point_list drawn=%d\n", total);
		ok &= total == 3;
		return ok;
	}

	// D3DPT_LINELIST: two diagonal lines, vertex colours interpolated.
	void SceneLineList(Renderer& renderer)
	{
		Ortho(renderer);
		std::vector<Vertex> lines = {
			{20.0f, 20.0f, -0.5f, D3DCOLOR_ARGB(255, 240, 200, 60), 0.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 220, 120), 0.0f, 0.0f},
			{140.0f, 20.0f, -0.5f, D3DCOLOR_ARGB(255, 80, 120, 240), 0.0f, 0.0f},
			{20.0f, 100.0f, -0.5f, D3DCOLOR_ARGB(255, 200, 80, 200), 0.0f, 0.0f},
		};
		renderer.Draw(D3DPT_LINELIST, 2, lines);
	}

	bool VerifyLineList(const render::Image& image)
	{
		bool ok = true;
		const int bgR = (int)((kBackground >> 16) & 0xFF);
		const int bgG = (int)((kBackground >> 8) & 0xFF);
		const int bgB = (int)(kBackground & 0xFF);
		const int drawn = CountPixelsDifferent(image, 0, 0, kWidth, kHeight, bgR, bgG, bgB, 6);
		// Line coverage is implementation-defined by +/-1 pixel (GL diamond-exit
		// vs Vulkan non-strict parallelogram lines), so probe small windows
		// around the expected lines rather than single pixels.
		auto windowHas = [&](int x0, int y0, int x1, int y1, int minR, int minG, int minB) {
			for (int y = y0; y <= y1; ++y)
				for (int x = x0; x <= x1; ++x)
				{
					const uint8_t* p = &image.rgba[((size_t)y * image.width + x) * 4];
					if (p[0] >= minR && p[1] >= minG && p[2] >= minB)
						return true;
				}
			return false;
		};
		const bool midA = windowHas(57, 44, 63, 49, 120, 140, 0);   // line A mid: ~(180,206,80)
		const bool midB = windowHas(97, 44, 103, 49, 0, 0, 150);    // line B mid: ~(120,107,226)
		const bool startA = CountPixelsDifferent(image, 18, 18, 24, 24, bgR, bgG, bgB, 6) > 0;
		const bool startB = CountPixelsDifferent(image, 136, 18, 143, 24, bgR, bgG, bgB, 6) > 0;
		std::printf("[info] line_list drawn=%d midA=%d midB=%d startA=%d startB=%d\n",
					drawn, (int)midA, (int)midB, (int)startA, (int)startB);
		ok &= drawn >= 200 && drawn <= 500;
		ok &= midA && midB && startA && startB;
		return ok;
	}

	// ---------------------------------------------------------------------------
	// Clear rect semantics, RangeFog, scissor, COLORWRITEENABLE,
	// offset/clipped viewport, alpha threshold, near/far clip, stencil limits
	// ---------------------------------------------------------------------------

	// D3D9 Clear with RectCount=1 and a rect: the façade ignores Count/pRects
	// and the target clears completely (documented exception; no client passes
	// rects). Pin that the clear covers the whole target.
	void SceneClearRect(Renderer& renderer)
	{
		Ortho(renderer);
		RECT rect = {40, 30, 120, 90};
		renderer.Device()->Clear(1, &rect, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
								 D3DCOLOR_ARGB(255, 200, 60, 30), 1.0f, 0);
	}

	bool VerifyClearRect(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "clear_rect/outside_rect", 5, 5, 200, 60, 30, 255, 2);
		ok &= ProbePixelBytes(image, "clear_rect/inside_rect", 80, 60, 200, 60, 30, 255, 2);
		ok &= ProbePixelBytes(image, "clear_rect/corner", 155, 115, 200, 60, 30, 255, 2);
		return ok;
	}

	// D3DRS_RANGEFOGENABLE: with vertex fog the fog distance is the eye-space
	// radial distance (left quad) instead of |z| (right quad). Both quads sit
	// at mirrored x so a z-only fog would render them identically; the range
	// quad must be foggier toward its outer edge.
	void SceneFogRange(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.0f);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_FOGCOLOR, D3DCOLOR_ARGB(255, 235, 240, 255));
		STATEMANAGER.SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR);
		STATEMANAGER.SetRenderState(D3DRS_FOGSTART, FloatBits(kFogStart));
		STATEMANAGER.SetRenderState(D3DRS_FOGEND, FloatBits(kFogEnd));
		const uint32_t c = D3DCOLOR_ARGB(255, 30, 50, 160);

		STATEMANAGER.SetRenderState(D3DRS_RANGEFOGENABLE, TRUE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2, {
			{-4.2f, -2.2f, -3.0f, c, 0.0f, 0.0f}, {-0.4f, -2.2f, -3.0f, c, 0.0f, 0.0f},
			{-0.4f,  2.2f, -3.0f, c, 0.0f, 0.0f}, {-4.2f, -2.2f, -3.0f, c, 0.0f, 0.0f},
			{-0.4f,  2.2f, -3.0f, c, 0.0f, 0.0f}, {-4.2f,  2.2f, -3.0f, c, 0.0f, 0.0f},
		});
		STATEMANAGER.SetRenderState(D3DRS_RANGEFOGENABLE, FALSE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2, {
			{0.4f, -2.2f, -3.0f, c, 0.0f, 0.0f}, {4.2f, -2.2f, -3.0f, c, 0.0f, 0.0f},
			{4.2f,  2.2f, -3.0f, c, 0.0f, 0.0f}, {0.4f, -2.2f, -3.0f, c, 0.0f, 0.0f},
			{4.2f,  2.2f, -3.0f, c, 0.0f, 0.0f}, {0.4f,  2.2f, -3.0f, c, 0.0f, 0.0f},
		});
	}

	bool VerifyFogRange(const render::Image& image)
	{
		bool ok = true;
		bool most = false;
		// Look for the outer-left (range) and outer-right (z) quad pixels on the
		// middle row and require the range side to be foggier (brighter).
		int leftMax = 0, rightMax = 0;
		for (int x = 0; x < kWidth / 2; ++x)
			for (int y = 40; y < 80; ++y)
			{
				const uint8_t* p = &image.rgba[((size_t)y * image.width + x) * 4];
				if (p[2] > 120) // quad-ish blue channel
					leftMax = std::max(leftMax, (int)p[0]);
			}
		for (int x = kWidth / 2; x < kWidth; ++x)
			for (int y = 40; y < 80; ++y)
			{
				const uint8_t* p = &image.rgba[((size_t)y * image.width + x) * 4];
				if (p[2] > 120)
					rightMax = std::max(rightMax, (int)p[0]);
			}
		std::printf("[info] fog_range outer red: range=%d z=%d\n", leftMax, rightMax);
		most = leftMax >= rightMax + 10;
		ok &= most;
		return ok;
	}

	// D3DRS_SCISSORTESTENABLE + SetScissorRect: the full-screen quad is clipped
	// to the scissor rect; a second draw after disabling scissor is unclipped.
	void SceneScissorRect(Renderer& renderer)
	{
		Ortho(renderer);
		RECT rect = {20, 30, 80, 70}; // x0=20, y0=30, x1=80, y1=70
		TEST_ASSERT(renderer.Device()->SetScissorRect(&rect) == S_OK);
		STATEMANAGER.SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(0.0f, 0.0f, 160.0f, 120.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 180, 40)));
		STATEMANAGER.SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(100.0f, 90.0f, 150.0f, 115.0f, -0.5f, D3DCOLOR_ARGB(255, 60, 200, 220)));
	}

	bool VerifyScissorRect(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "scissor/inside", 50, 50, 220, 180, 40, 255, 2);
		ok &= ProbePixelBytes(image, "scissor/left_out", 10, 50, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "scissor/top_out", 50, 10, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "scissor/right_out", 100, 50, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "scissor/bottom_out", 50, 100, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "scissor/after_restore", 120, 104, 60, 200, 220, 255, 2);
		return ok;
	}

	// D3DRS_COLORWRITEENABLE: channel mask per draw (R=1,G=2,B=4,A=8).
	void SceneColorWriteMask(Renderer& renderer)
	{
		Ortho(renderer);
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 0, 0, 0), 1.0f, 0);
		STATEMANAGER.SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(10.0f, 10.0f, 70.0f, 50.0f, -0.5f, D3DCOLOR_ARGB(255, 200, 120, 40)));
		STATEMANAGER.SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(90.0f, 10.0f, 150.0f, 50.0f, -0.5f, D3DCOLOR_ARGB(255, 90, 240, 200)));
		STATEMANAGER.SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(10.0f, 70.0f, 70.0f, 110.0f, -0.5f, D3DCOLOR_ARGB(255, 40, 60, 80)));
	}

	bool VerifyColorWriteMask(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "colorwrite/gb_only", 40, 30, 0, 120, 40, 255, 2);
		ok &= ProbePixelBytes(image, "colorwrite/red_only", 120, 30, 90, 0, 0, 255, 2);
		ok &= ProbePixelBytes(image, "colorwrite/restored", 40, 90, 40, 60, 80, 255, 2);
		return ok;
	}

	// Asymmetric offset viewport: the seam follows GL's bottom-left
	// viewport convention on every backend, so D3DVIEWPORT9 y=10, height=40
	// covers buffer rows 10..49 (image rows 70..109 top-down).
	void SceneViewportOffset(Renderer& renderer)
	{
		Ortho(renderer);
		D3DVIEWPORT9 viewport = {0, 10, 160, 40, 0.0f, 1.0f};
		TEST_ASSERT(renderer.Device()->SetViewport(&viewport) == S_OK);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(0.0f, 0.0f, 160.0f, 120.0f, -0.5f, D3DCOLOR_ARGB(255, 210, 90, 150)));
	}

	bool VerifyViewportOffset(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "viewport_offset/inside", 80, 85, 210, 90, 150, 255, 3);
		ok &= ProbePixelBytes(image, "viewport_offset/above", 80, 69, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "viewport_offset/below", 80, 112, 16, 24, 32, 255, 3);
		return ok;
	}

	// Edge viewport: a rect that extends past the target is clipped to the
	// framebuffer; no negative offset is expressible in D3DVIEWPORT9 (DWORD).
	void SceneViewportClip(Renderer& renderer)
	{
		Ortho(renderer);
		D3DVIEWPORT9 viewport = {70, 60, 90, 60, 0.0f, 1.0f};
		TEST_ASSERT(renderer.Device()->SetViewport(&viewport) == S_OK);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(0.0f, 0.0f, 90.0f, 60.0f, -0.5f, D3DCOLOR_ARGB(255, 70, 190, 100)));
		renderer.FullViewport();
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(20.0f, 60.0f, 60.0f, 110.0f, -0.5f, D3DCOLOR_ARGB(255, 220, 120, 40)));
	}

	bool VerifyViewportClip(const render::Image& image)
	{
		bool ok = true;
		// Viewport rows 60..119 (bottom-up) are image rows 0..59; columns
		// 70..159 are clipped at the 160-pixel target edge.
		ok &= ProbePixelBytes(image, "viewport_clip/clipped_col", 100, 30, 70, 190, 100, 255, 3);
		ok &= ProbePixelBytes(image, "viewport_clip/left_out", 30, 30, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "viewport_clip/restored", 40, 85, 220, 120, 40, 255, 3);
		ok &= ProbePixelBytes(image, "viewport_clip/right_out", 150, 90, 16, 24, 32, 255, 3);
		return ok;
	}

	// Alpha test quantisation boundary: texture alpha 128 against ARGREF 128
	// (EQUAL passes, GREATER fails) and 129 (EQUAL fails).
	void SceneAlphaRefEqual(Renderer& renderer)
	{
		Ortho(renderer);
		std::vector<uint32_t> pixels(16, D3DCOLOR_ARGB(128, 200, 50, 50));
		LPDIRECT3DTEXTURE9 texture = CreateTexture(renderer.Device(), 4, 4, pixels);
		TEST_ASSERT(texture != nullptr);
		BindTexture(texture);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);

		STATEMANAGER.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_EQUAL);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, 128);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(10.0f, 10.0f, 50.0f, 50.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, 129);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(60.0f, 10.0f, 100.0f, 50.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		STATEMANAGER.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, 128);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(110.0f, 10.0f, 150.0f, 50.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, 127);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  TexturedQuad(110.0f, 60.0f, 150.0f, 100.0f, -0.5f, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 1.0f));
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		UnbindTexture(texture);
	}

	bool VerifyAlphaRefEqual(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "alpha_ref/equal_128_passes", 30, 30, 200, 50, 50, 128, 3);
		ok &= ProbePixelBytes(image, "alpha_ref/equal_129_fails", 80, 30, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "alpha_ref/greater_128_fails", 130, 30, 16, 24, 32, 255, 3);
		ok &= ProbePixelBytes(image, "alpha_ref/greater_127_passes", 130, 80, 200, 50, 50, 128, 3);
		return ok;
	}

	// Near/far clip: a quad crossing the near plane is clipped there, a quad
	// beyond the far plane is discarded.
	void SceneClipNearFar(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 3.0f); // near 0.5, far 100
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
		// Near-crossing triangle: z=2.6 (0.4 from the eye, before the near
		// plane) to z=0.0 (3.0 from the eye, visible).
		renderer.Draw(D3DPT_TRIANGLELIST, 1, {
			{-2.0f, -2.0f, 2.6f, D3DCOLOR_ARGB(255, 240, 80, 80), 0.0f, 0.0f},
			{ 2.0f, -2.0f, 2.6f, D3DCOLOR_ARGB(255, 240, 80, 80), 0.0f, 0.0f},
			{ 0.0f,  2.0f, 0.0f, D3DCOLOR_ARGB(255, 240, 80, 80), 0.0f, 0.0f},
		});
		// Far quad: 123 units from the eye, past the far plane (100).
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(-40.0f, -40.0f, 40.0f, 40.0f, -120.0f, D3DCOLOR_ARGB(255, 60, 200, 90)));
	}

	bool VerifyClipNearFar(const render::Image& image)
	{
		bool ok = true;
		const int nearPixels = CountPixelsNear(image, 0, 0, kWidth, kHeight, 240, 80, 80, 24);
		const int farPixels = CountPixelsNear(image, 0, 0, kWidth, kHeight, 60, 200, 90, 24);
		std::printf("[info] clip_nearfar near_pixels=%d far_pixels=%d\n", nearPixels, farPixels);
		ok &= nearPixels > 500;
		ok &= farPixels == 0;
		return ok;
	}

	// Stencil test state is outside the seam and no backend has stencil
	// storage: D3DRS_STENCILENABLE with STENCILFUNC NEVER must not discard the
	// draw (documented exception pinned so a future stencil seam turns it red).
	void SceneStencilIgnored(Renderer& renderer)
	{
		Ortho(renderer);
		STATEMANAGER.SetRenderState(D3DRS_STENCILENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NEVER);
		STATEMANAGER.SetRenderState(D3DRS_STENCILREF, 1);
		STATEMANAGER.SetRenderState(D3DRS_STENCILMASK, 0xFF);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(30.0f, 30.0f, 130.0f, 90.0f, -0.5f, D3DCOLOR_ARGB(255, 120, 200, 90)));
		STATEMANAGER.SetRenderState(D3DRS_STENCILENABLE, FALSE);
	}

	bool VerifyStencilIgnored(const render::Image& image)
	{
		bool ok = true;
		ok &= ProbePixelBytes(image, "stencil/ignored_draw_present", 80, 60, 120, 200, 90, 255, 3);
		return ok;
	}

	// ---------------------------------------------------------------------------
	// GL fixed-function light cache across world changes and FBO
	// switches
	// ---------------------------------------------------------------------------
	// The GL backend caches the applied fixed-function lighting (lights,
	// material, global ambient, specular enable) keyed on the view matrix.
	// D3D9 lights are world-space and transformed by the view at set time, so a
	// world matrix change must not change the shading (cache stays valid), and
	// a render-target pass in between (FBO switch, different lighting state)
	// must not disturb the cached state on return. Draw A (identity world),
	// B (world translated, same lights) and C (after the FBO round trip) must
	// shade identically.
	void SceneLightCacheFbo(Renderer& renderer)
	{
		Perspective(renderer, 0.0f, 0.0f, 6.0f);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SPECULARENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_AMBIENT, 0xFF202020);

		D3DLIGHT9 light;
		std::memset(&light, 0, sizeof(light));
		light.Type = D3DLIGHT_DIRECTIONAL;
		light.Diffuse.r = 1.0f;
		light.Diffuse.g = 0.8f;
		light.Diffuse.b = 0.6f;
		light.Diffuse.a = 1.0f;
		light.Ambient.r = 0.1f;
		light.Ambient.g = 0.1f;
		light.Ambient.b = 0.1f;
		light.Direction.x = 0.3f;
		light.Direction.y = 0.4f;
		light.Direction.z = -0.866f;
		TEST_ASSERT(renderer.Device()->SetLight(0, &light) == S_OK);
		TEST_ASSERT(renderer.Device()->LightEnable(0, TRUE) == S_OK);

		D3DMATERIAL9 material;
		std::memset(&material, 0, sizeof(material));
		material.Diffuse.r = 0.9f;
		material.Diffuse.g = 0.5f;
		material.Diffuse.b = 0.3f;
		material.Diffuse.a = 1.0f;
		material.Ambient.r = 0.3f;
		material.Ambient.g = 0.4f;
		material.Ambient.b = 0.6f;
		material.Ambient.a = 1.0f;
		material.Emissive.r = 0.05f;
		material.Emissive.g = 0.05f;
		material.Emissive.b = 0.1f;
		TEST_ASSERT(renderer.Device()->SetMaterial(&material) == S_OK);

		std::vector<VertexNormal> quad = {
			{-1.0f,  1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFF, 0.0f, 0.0f},
			{ 1.0f,  1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFF, 1.0f, 0.0f},
			{ 1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFF, 1.0f, 1.0f},
			{-1.0f,  1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFF, 0.0f, 0.0f},
			{ 1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFF, 1.0f, 1.0f},
			{-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFF, 0.0f, 1.0f},
		};

		D3DXMATRIX identity;
		D3DXMatrixIdentity(&identity);
		STATEMANAGER.SetTransform(D3DTS_WORLD, &identity);
		renderer.DrawFvf(kFvfNormal, D3DPT_TRIANGLELIST, 2, quad.data(), (uint32_t)sizeof(VertexNormal));

		D3DXMATRIX world = identity;
		world._41 = 1.7f;
		STATEMANAGER.SetTransform(D3DTS_WORLD, &world);
		renderer.DrawFvf(kFvfNormal, D3DPT_TRIANGLELIST, 2, quad.data(), (uint32_t)sizeof(VertexNormal));

		LPDIRECT3DTEXTURE9 rt = nullptr;
		LPDIRECT3DSURFACE9 surface = nullptr;
		TEST_ASSERT(CreateRenderTarget(renderer.Device(), 32, 32, &rt, &surface));
		renderer.Device()->SetRenderTarget(0, surface);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, FALSE);
		STATEMANAGER.SetTransform(D3DTS_WORLD, &identity);
		SetViewportRect(renderer, 0, 0, 32, 32);
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 10, 10, 10), 1.0f, 0);
		renderer.Draw(D3DPT_TRIANGLELIST, 2,
					  Quad(0.0f, 0.0f, 32.0f, 32.0f, -0.5f, D3DCOLOR_ARGB(255, 40, 200, 120)));
		renderer.Device()->SetRenderTarget(0, nullptr);
		renderer.Device()->SetDepthStencilSurface(nullptr);
		SetViewportRect(renderer, 0, 0, kWidth, kHeight);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, TRUE);
		STATEMANAGER.SetTransform(D3DTS_WORLD, &identity);
		renderer.DrawFvf(kFvfNormal, D3DPT_TRIANGLELIST, 2, quad.data(), (uint32_t)sizeof(VertexNormal));

		surface->Release();
		rt->Release();
	}

	bool VerifyLightCacheFbo(const render::Image& image)
	{
		bool ok = true;
		// A/C quad centre (80,60) and B quad centre (~109,60) must shade
		// identically; the shading must be lit (not the white vertex colour).
		const uint8_t* a = &image.rgba[((size_t)60 * image.width + 80) * 4];
		const uint8_t* b = &image.rgba[((size_t)60 * image.width + 109) * 4];
		std::printf("[info] light_cache_fbo a=(%u,%u,%u) b=(%u,%u,%u)\n", a[0], a[1], a[2], b[0], b[1], b[2]);
		ok &= a[0] > 40 && a[0] < 250; // lit, not background and not white
		for (int c = 0; c < 3; ++c)
			if (std::abs((int)a[c] - (int)b[c]) > 2)
				ok = false;
		return ok;
	}

	// ---------------------------------------------------------------------------
	// Many draws per frame (vertex/uniform ring bookkeeping)
	// ---------------------------------------------------------------------------
	// 10x10 grid of 16x12 cells, one pass: 100 draws in one frame, each with its
	// own vertex-ring slice and uniform slot. Pins that a densely drawn frame
	// keeps every draw (no dropped cells, no exhaustion) on all three backends.
	// NOTE: the Vulkan per-frame rings grow past the initial 8192 uniform slots,
	// but the lavapipe software ICD used by this harness hangs inside
	// vkQueueWaitIdle above ~126 draws in a single command buffer (measured:
	// 125 OK, 127 hang, with the earlier binary too), so the growth path is
	// covered by the record-only CTest render_capacity instead.
	void SceneManyDraws(Renderer& renderer)
	{
		Ortho(renderer);
		int failures = 0;
		const int rows = 10;
		const int cols = 10;
		const uint32_t color = D3DCOLOR_ARGB(255, 60, 200, 100);
		for (int cy = 0; cy < rows; ++cy)
			for (int cx = 0; cx < cols; ++cx)
			{
				// Start one pixel outside the target so the half-pixel ortho rule
				// cannot clip the first row/column of cells.
				const float x = cx * 16.0f - 1.0f;
				const float y = cy * 12.0f - 1.0f;
				renderer.Device()->SetFVF(kFvf);
				const std::vector<Vertex> quad =
					Quad(x, y, x + 18.0f, y + 14.0f, -0.5f, color);
				if (STATEMANAGER.DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, quad.data(),
												(uint32_t)sizeof(Vertex)) != S_OK)
					++failures;
			}
		TEST_ASSERT_MSG(failures == 0, "every draw of the dense frame must return S_OK");
	}

	bool VerifyManyDraws(const render::Image& image)
	{
		bool ok = true;
		const int covered = CountPixelsNear(image, 0, 0, kWidth, kHeight, 60, 200, 100, 2);
		std::printf("[info] many_draws covered_pixels=%d\n", covered);
		ok &= covered == kWidth * kHeight;
		ok &= ProbePixelBytes(image, "many_draws/cell_centre", 8, 6, 60, 200, 100, 255, 2);
		ok &= ProbePixelBytes(image, "many_draws/corner_cell", 152, 114, 60, 200, 100, 255, 2);
		return ok;
	}

	struct Scene
	{
			const char* name;
			void (*draw)(Renderer&);
			bool (*verify)(const render::Image&) = nullptr;
			// Documented API limit: when the running backend tag matches, the
			// backend cannot express the state (e.g. ES 3.0 has no polygon
			// mode). The scene still runs and verify() pins the documented
			// fallback; only the golden comparison is skipped, with a printed
			// [EXC] line.
			const char* apiLimit = nullptr;
	};

	const Scene kScenes[] = {
		{"clear", SceneClear},
		{"ortho_triangle", SceneOrthoTriangle},
		{"ortho_blend", SceneOrthoBlend},
		{"checker_nearest", SceneCheckerNearest},
		{"texture_modulate", SceneTextureModulate},
		{"texture_wrap", SceneTextureWrap},
		{"depth_test", SceneDepthTest},
		{"perspective_cube", ScenePerspectiveCube},
		{"cull_backface", SceneCullBackface},
		{"fog_linear", SceneFogLinear},
		{"viewport", SceneViewport},
		{"alpha_test", SceneAlphaTest},
		{"xyzrhw_quad", SceneXyzRhw},
		{"fog_exp", SceneFogExp},
		{"blend_add", SceneBlendAdd},
		{"cull_ccw", SceneCullCcw},
		{"depth_greater", SceneDepthGreater},
		{"texture_clamp", SceneTextureClamp},
		{"alpha_test_less", SceneAlphaTestLess},
		{"texture_linear", SceneTextureLinear},
		{"texture_16bit", SceneTexture16Bit},
		{"texture_dxt1", SceneTextureDxt1},
		{"texture_dxt345", SceneTextureDxt345, VerifyTextureDxt345},
		{"texture_mipchain", SceneTextureMipChain, VerifyTextureMipChain},
		{"texture_mipupdate", SceneTextureMipUpdate, VerifyTextureMipUpdate},
		{"texture_refinalize", SceneTextureRefinalize, VerifyTextureRefinalize},
		{"texture_sampler_cache", SceneTextureSamplerCache, VerifyTextureSamplerCache},
		{"texture_sampler_order", SceneTextureSamplerOrder, VerifyTextureSamplerCache},
		{"texture_stage_samplers", SceneTextureStageSamplers, VerifyTextureStageSamplers},
		{"texture_mipfilter_nomips", SceneTextureMipFilterNoMips, VerifyTextureMipFilterNoMips},
		{"texture_mirror", SceneTextureMirror, VerifyTextureMirror},
		{"texture_x8r8g8b8", SceneTextureX8R8G8B8, VerifyTextureX8R8G8B8},
		{"texture_border", SceneTextureBorder, VerifyTextureBorder},
		{"texture_mip", SceneTextureMip},
		{"incremental_state", SceneIncrementalState},
		{"incremental_overdraw", SceneIncrementalOverdraw},
		{"fvf_specular", SceneFvfSpecular, VerifyFvfSpecular},
		{"specular_addcolor", SceneSpecularAddColor, VerifySpecularAddColor},
		{"stage1_alpha_chain", SceneStage1AlphaChain, VerifyStage1AlphaChain},
		{"texop_matrix", SceneTexOpMatrix, VerifyTexOpMatrix},
		{"rtt_targets", SceneRttTargets, VerifyRttTargets},
		{"rtt_handles", SceneRttHandles, VerifyRttHandles},
		{"clear_before_viewport", SceneClearBeforeViewport, VerifyClearBeforeViewport},
		{"dof_quad", SceneDofQuad, VerifyDofQuad},
		{"dof_gradient", SceneDofGradient, VerifyDofGradient},
		{"fill_wireframe", SceneFillWireframe, VerifyFillWireframe, "GLES"},
		{"fill_point", SceneFillPoint, VerifyFillPoint, "GLES"},
		{"point_list", ScenePointList, VerifyPointList},
		{"line_list", SceneLineList, VerifyLineList},
		{"clear_rect", SceneClearRect, VerifyClearRect},
		{"fog_range", SceneFogRange, VerifyFogRange},
		{"scissor_rect", SceneScissorRect, VerifyScissorRect},
		{"colorwrite_mask", SceneColorWriteMask, VerifyColorWriteMask},
		{"viewport_offset", SceneViewportOffset, VerifyViewportOffset},
		{"viewport_clip", SceneViewportClip, VerifyViewportClip},
		{"alpha_ref_equal", SceneAlphaRefEqual, VerifyAlphaRefEqual},
		{"clip_nearfar", SceneClipNearFar, VerifyClipNearFar},
		{"stencil_ignored", SceneStencilIgnored, VerifyStencilIgnored},
		{"light_cache_fbo", SceneLightCacheFbo, VerifyLightCacheFbo},
		{"many_draws", SceneManyDraws, VerifyManyDraws},
	};

	// ---------------------------------------------------------------------------
	// Runner
	// ---------------------------------------------------------------------------

	struct Options
	{
			bool update = false;
			bool list = false;
			std::string outputDir = RENDER_DEFAULT_OUTPUT_DIR;
			std::string goldenDir = RENDER_GOLDEN_DIR;
			int tolerance = 2;
			double minSimilarity = 99.5;
	};

	void PrintUsage(const char* program)
	{
		std::printf(
			"usage: %s [--update] [--output DIR] [--golden DIR] [--tolerance N]\n"
			"          [--min-similarity PCT] [--list]\n",
			program);
	}

	bool ParseInt(const char* text, int* value)
	{
		char* end = nullptr;
		const long parsed = std::strtol(text, &end, 10);
		if (!end || *end != '\0')
			return false;
		*value = static_cast<int>(parsed);
		return true;
	}

	bool ParseDouble(const char* text, double* value)
	{
		char* end = nullptr;
		const double parsed = std::strtod(text, &end);
		if (!end || *end != '\0')
			return false;
		*value = parsed;
		return true;
	}

	bool ParseOptions(int argc, char** argv, Options* options)
	{
		for (int i = 1; i < argc; ++i)
		{
			const std::string argument = argv[i];
			if (argument == "--update")
				options->update = true;
			else if (argument == "--list")
				options->list = true;
			else if (argument == "--output" && i + 1 < argc)
				options->outputDir = argv[++i];
			else if (argument == "--golden" && i + 1 < argc)
				options->goldenDir = argv[++i];
			else if (argument == "--tolerance" && i + 1 < argc)
			{
				if (!ParseInt(argv[++i], &options->tolerance))
					return false;
			}
			else if (argument == "--min-similarity" && i + 1 < argc)
			{
				if (!ParseDouble(argv[++i], &options->minSimilarity))
					return false;
			}
			else
			{
				std::fprintf(stderr, "unknown argument: %s\n", argument.c_str());
				return false;
			}
		}
		return true;
	}

} // namespace

int main(int argc, char** argv)
{
	Options options;
	if (!ParseOptions(argc, argv, &options))
	{
		PrintUsage(argv[0]);
		return 2;
	}

	if (options.list)
	{
		for (const Scene& scene : kScenes)
			std::printf("%s\n", scene.name);
		return 0;
	}

	std::error_code errorCode;
	std::filesystem::create_directories(options.outputDir, errorCode);
	if (errorCode)
	{
		std::fprintf(stderr, "[FAIL] cannot create output directory '%s': %s\n",
					 options.outputDir.c_str(), errorCode.message().c_str());
		return 1;
	}

#if defined(OPENMT2_RENDERER_VK)
	render::OffscreenVK target;
#else
	render::OffscreenGL target;
#endif
	std::string error;
	if (!target.Create(kWidth, kHeight, &error))
	{
		std::fprintf(stderr, "[FAIL] cannot create the offscreen GL target: %s\n",
					 error.c_str());
		return 1;
	}

	std::printf("[info] offscreen target: %dx%d\n", target.Width(), target.Height());
	std::printf("[info] renderer: %s\n", target.Renderer().c_str());
	std::printf("[info] output: %s\n", options.outputDir.c_str());
	std::printf("[info] goldens: %s\n", options.goldenDir.c_str());

	CGraphicDevice device;
	device.InitBackBufferCount(1);
	const int createResult = device.Create(reinterpret_cast<PlatformWindow>(1), kWidth, kHeight, true, 32, 0);
	if (createResult != CGraphicDevice::CREATE_OK)
	{
		std::fprintf(stderr, "[FAIL] CGraphicDevice::Create returned 0x%x\n", createResult);
		device.Destroy();
		target.Destroy();
		return 1;
	}

	Renderer renderer;
	ResetState(renderer);

	std::size_t passed = 0;
	std::size_t failed = 0;

	for (const Scene& scene : kScenes)
	{
		ResetState(renderer);
		scene.draw(renderer);
		STATEMANAGER.EndScene();

		render::Image image;
		if (!target.Capture(&image, &error))
		{
			std::fprintf(stderr, "[FAIL] %s: %s\n", scene.name, error.c_str());
			++failed;
			continue;
		}

		const std::string outputPath =
			(std::filesystem::path(options.outputDir) / (std::string(scene.name) + ".png")).string();
		if (!render::WritePng(outputPath, image, &error))
		{
			std::fprintf(stderr, "[FAIL] %s: %s\n", scene.name, error.c_str());
			++failed;
			continue;
		}

		const std::string hash = render::FormatHash(render::PixelHash(image));
		const bool probesOk = scene.verify ? scene.verify(image) : true;
		const bool apiLimited = scene.apiLimit && std::strcmp(scene.apiLimit, kRendererTag) == 0;
		if (apiLimited && !options.update)
		{
			// Documented backend API limit: no golden comparison, the probes
			// pin the documented fallback and the exception is printed.
			std::printf("[EXC] %-20s api-limit=%s raw=%s probes=%s\n", scene.name, kRendererTag,
						hash.c_str(), probesOk ? "ok" : "FAIL");
			if (!probesOk)
				std::fprintf(stderr, "[FAIL] %s: documented-limit probes failed\n", scene.name);
			if (probesOk)
				++passed;
			else
				++failed;
			continue;
		}

		if (options.update)
		{
			std::filesystem::create_directories(options.goldenDir, errorCode);
			errorCode.clear();
			const std::string goldenPath =
				(std::filesystem::path(options.goldenDir) / (std::string(scene.name) + ".png")).string();
			std::filesystem::copy_file(outputPath, goldenPath,
									   std::filesystem::copy_options::overwrite_existing,
									   errorCode);
			if (errorCode)
			{
				std::fprintf(stderr, "[FAIL] %s: cannot write golden '%s': %s\n", scene.name,
							 goldenPath.c_str(), errorCode.message().c_str());
				++failed;
				continue;
			}
			std::printf("[update] %-20s %s  raw=%s\n", scene.name, outputPath.c_str(), hash.c_str());
			if (!probesOk)
			{
				std::fprintf(stderr, "[FAIL] %s: pixel probes failed\n", scene.name);
				++failed;
			}
			else
				++passed;
			continue;
		}

		const std::string goldenPath =
			(std::filesystem::path(options.goldenDir) / (std::string(scene.name) + ".png")).string();
		render::Image golden;
		if (!render::LoadPng(goldenPath, &golden, &error))
		{
			std::fprintf(stderr,
						 "[FAIL] %s: missing golden '%s' (%s); run with --update\n",
						 scene.name, goldenPath.c_str(), error.c_str());
			++failed;
			continue;
		}

		const render::DiffStats stats = render::CompareImages(golden, image, options.tolerance);
		const double similarityPercent = stats.similarity * 100.0;
		const bool goldenOk = stats.totalPixels > 0 && similarityPercent >= options.minSimilarity;
		const bool ok = goldenOk && probesOk;
		std::printf("[%s] %-20s similarity=%6.2f%% max_delta=%3d mae=%6.3f pixels=%zu raw=%s\n",
					ok ? "PASS" : "FAIL", scene.name, similarityPercent, stats.maxDelta,
					stats.meanAbsError, stats.totalPixels, hash.c_str());
		if (!ok && !probesOk)
			std::fprintf(stderr, "[FAIL] %s: pixel probes failed\n", scene.name);
		if (ok)
			++passed;
		else
			++failed;
	}

	device.Destroy();
	target.Destroy();

	std::printf("[summary] %zu/%zu scenes passed (tolerance=%d, min similarity=%.2f%%)\n",
				passed, passed + failed, options.tolerance, options.minSimilarity);
	return failed == 0 ? 0 : 1;
}
