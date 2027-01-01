// ============================================================================
// test_render_pins.cpp - leftover pins (documented parity exceptions)
// ============================================================================
// The D3D9 façade carries a few states that the seam stores but the backends
// deliberately do not apply, plus the per-draw pipeline key that must never
// alias two different states. This test runs through the real façade and the
// real backends (GL, GLES, VK) and pins both halves:
//
//  1. texture stages 2-7: the client/engine set stage states 0-1 only (no
//     SetTextureStageState call at stage >= 2 in client/ or neoeter/) and all
//     three backends apply stages 0-1 (GL kAppliedStages = 2, GLES/VK shader
//     pair). Stages 2-7 are accepted by the façade, carried in RenderState and
//     ignored by every backend: documented parity exception.
//  2. D3DRS_COLORVERTEX: carried in RenderState.colorVertex; the D3D material
//     source states are not in the seam, so lit output is identical with the
//     state on and off.
//  3. argument aliases: D3DTA_CONSTANT == D3DTA_TFACTOR and
//     D3DTA_SPECULAR == D3DTA_DIFFUSE (GL_PRIMARY_COLOR) on every backend.
//  4. D3DFVF_PSIZE: the 4 bytes are skipped in the vertex layout (never read
//     as colour or texcoord).
//  5. D3DRS_BLENDFACTOR: not in the compat header or the seam at all
//     (documented exception, nothing to pin at runtime).
//  6. pipeline key matrix: single-field state variations (blend, depth test,
//     cull, topology, fill mode, colour write mask, vertex layout) must each
//     produce a different frame, and re-drawing the baseline after each
//     variation must return the baseline hash (no stale pipeline reuse).
//     GLES ignores D3DFILL_WIREFRAME (API limit) so that variation equals the
//     baseline there and differs on GL/VK.

#include <Neoeter/Render/StdAfx.h>
#include <Neoeter/Platform/RenderBackend.h>
#include <Neoeter/Render/GrpDevice.h>
#include <Neoeter/Render/StateManager.h>

#if defined(OPENMT2_RENDERER_VK)
#include <support/OffscreenVK.h>
#else
#include <support/OffscreenGL.h>
#endif
#include <support/Png.h>
#include <support/TestAssert.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace
{
	constexpr int kWidth = 160;
	constexpr int kHeight = 120;
	constexpr uint32_t kBackground = 0xFF101820u;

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

	// XYZ | PSIZE | DIFFUSE | TEX1: D3D9 FVF stream order is position, normal,
	// PSIZE, diffuse, specular, texcoords, so the 4 PSIZE bytes sit between the
	// position and the colour.
	struct VertexPsize
	{
			float x;
			float y;
			float z;
			float psize;
			uint32_t color;
			float u;
			float v;
	};

	constexpr uint32_t kFvfPsize = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_PSIZE | D3DFVF_TEX1;

	// XYZ | NORMAL | DIFFUSE | TEX1 for the lit COLORVERTEX check.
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

	constexpr uint32_t kFvfNormal =
		D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX1;

	struct Renderer : public CGraphicBase
	{
			LPDIRECT3DDEVICE9 Device() const { return ms_lpd3dDevice; }
	};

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

	LPDIRECT3DTEXTURE9 MakeTexture(LPDIRECT3DDEVICE9 device, uint32_t color, int width, int height)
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
			uint32_t* row = reinterpret_cast<uint32_t*>(
				static_cast<uint8_t*>(locked.pBits) + static_cast<std::size_t>(y) * locked.Pitch);
			for (int x = 0; x < width; ++x)
				row[x] = color;
		}
		texture->UnlockRect(0);
		return texture;
	}

	void ResetFrame(Renderer& renderer, LPDIRECT3DDEVICE9 d3d, uint32_t background = kBackground)
	{
		STATEMANAGER.SetDefaultState();
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		for (uint32_t stage = 0; stage < kRenderMaxTextureStages; ++stage)
			STATEMANAGER.SetTexture(stage, nullptr);
		D3DVIEWPORT9 viewport = {0, 0, kWidth, kHeight, 0.0f, 1.0f};
		d3d->SetViewport(&viewport);
		renderer.SetOrtho2D(static_cast<float>(kWidth), static_cast<float>(kHeight), 1.0f);
		D3DXMATRIX identity;
		D3DXMatrixIdentity(&identity);
		STATEMANAGER.SetTransform(D3DTS_WORLD, &identity);
		STATEMANAGER.SetTransform(D3DTS_VIEW, &identity);
		STATEMANAGER.BeginScene();
		d3d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, background, 1.0f, 0);
	}

	void DrawVertices(LPDIRECT3DDEVICE9 d3d, uint32_t fvf, const void* vertices, uint32_t stride,
					  int primitiveCount, D3DPRIMITIVETYPE primitive = D3DPT_TRIANGLELIST)
	{
		d3d->SetFVF(fvf);
		STATEMANAGER.DrawPrimitiveUP(primitive, static_cast<UINT>(primitiveCount), vertices, stride);
	}

	void DrawQuad(LPDIRECT3DDEVICE9 d3d, uint32_t color)
	{
		const std::vector<Vertex> quad = Quad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f, color);
		DrawVertices(d3d, kFvf, quad.data(), (uint32_t)sizeof(Vertex), 2);
	}

	const uint8_t* PixelAt(const render::Image& image, int x, int y)
	{
		return &image.rgba[(static_cast<std::size_t>(y) * image.width + x) * 4];
	}

	uint32_t FloatBits(float value)
	{
		uint32_t bits = 0;
		std::memcpy(&bits, &value, sizeof(bits));
		return bits;
	}

	struct Frame
	{
			render::Image image;
			std::string hash;
	};

	bool CaptureFrame(Renderer& renderer, void* target, Frame& out, std::string& error,
					  bool endScene = true)
	{
		(void)renderer;
		if (endScene)
			STATEMANAGER.EndScene();
		bool ok = false;
#if defined(OPENMT2_RENDERER_VK)
		ok = static_cast<render::OffscreenVK*>(target)->Capture(&out.image, &error);
#else
		ok = static_cast<render::OffscreenGL*>(target)->Capture(&out.image, &error);
#endif
		if (!ok)
			return false;
		out.hash = render::FormatHash(render::PixelHash(out.image));
		return true;
	}
} // namespace

int main()
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(OPENMT2_RENDERER_VK)
	render::OffscreenVK target;
	const char* rendererTag = "VK";
#elif defined(OPENMT2_RENDERER_GLES)
	render::OffscreenGL target;
	const char* rendererTag = "GLES";
#else
	render::OffscreenGL target;
	const char* rendererTag = "GL";
#endif
	std::string error;
	if (!target.Create(kWidth, kHeight, &error))
	{
		std::fprintf(stderr, "[FAIL] cannot create the offscreen target: %s\n", error.c_str());
		return 1;
	}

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
	LPDIRECT3DDEVICE9 d3d = renderer.Device();
	TEST_ASSERT(d3d != nullptr);

	LPDIRECT3DTEXTURE9 white = MakeTexture(d3d, 0xFFFFFFFFu, 8, 8);
	LPDIRECT3DTEXTURE9 green = MakeTexture(d3d, 0xFF20C040u, 8, 8);
	TEST_ASSERT(white != nullptr && green != nullptr);

	Frame base;
	Frame other;
	Frame again;

	auto capture = [&](Frame& frame) -> bool
	{
		std::string err;
		if (!CaptureFrame(renderer, &target, frame, err))
		{
			std::fprintf(stderr, "[FAIL] capture: %s\n", err.c_str());
			return false;
		}
		return true;
	};

	// ---------------------------------------------------------------- baseline
	ResetFrame(renderer, d3d);
	STATEMANAGER.SetTexture(0, white);
	DrawQuad(d3d, 0xFFFFFFFFu);
	TEST_ASSERT(capture(base));
	std::printf("[info] %s baseline=%s\n", rendererTag, base.hash.c_str());
	// The quad covers (20,20)-(140,100); a corner of the target stays background.
	TEST_ASSERT(PixelAt(base.image, 80, 60)[0] == 255 && PixelAt(base.image, 80, 60)[1] == 255);
	TEST_ASSERT(PixelAt(base.image, 4, 4)[0] == 0x10);

	// ------------------------------------------- 1. texture stages 2-7 ignored
	TEST_SECTION("stages 2-7 are carried but ignored by every backend");
	ResetFrame(renderer, d3d);
	STATEMANAGER.SetTexture(0, white);
	for (uint32_t stage = 2; stage < kRenderMaxTextureStages; ++stage)
	{
		STATEMANAGER.SetTexture(stage, green);
		STATEMANAGER.SetTextureStageState(stage, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(stage, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(stage, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(stage, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	}
	DrawQuad(d3d, 0xFFFFFFFFu);
	TEST_ASSERT(capture(other));
	std::printf("[info] %s stages_2_7=%s\n", rendererTag, other.hash.c_str());
	TEST_ASSERT_MSG(other.hash == base.hash, "stages 2-7 must not change the frame");
	TEST_ASSERT(PixelAt(other.image, 80, 60)[1] == 255); // white, not the green stage-2 texel

	// ------------------------------------------- 2. D3DRS_COLORVERTEX is inert
	TEST_SECTION("D3DRS_COLORVERTEX does not change the lit output");
	auto drawLit = [&](uint32_t colorVertex) -> Frame
	{
		ResetFrame(renderer, d3d);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_SPECULARENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_AMBIENT, 0xFF202020u);
		STATEMANAGER.SetRenderState(D3DRS_COLORVERTEX, colorVertex);
		D3DLIGHT9 light;
		std::memset(&light, 0, sizeof(light));
		light.Type = D3DLIGHT_DIRECTIONAL;
		light.Diffuse.r = 1.0f;
		light.Diffuse.g = 0.8f;
		light.Diffuse.b = 0.6f;
		light.Diffuse.a = 1.0f;
		light.Direction.x = 0.3f;
		light.Direction.y = 0.4f;
		light.Direction.z = -0.866f;
		d3d->SetLight(0, &light);
		d3d->LightEnable(0, TRUE);
		D3DMATERIAL9 material;
		std::memset(&material, 0, sizeof(material));
		material.Diffuse.r = 0.9f;
		material.Diffuse.g = 0.5f;
		material.Diffuse.b = 0.3f;
		material.Diffuse.a = 1.0f;
		material.Ambient.r = 0.2f;
		material.Ambient.g = 0.2f;
		material.Ambient.b = 0.2f;
		material.Ambient.a = 1.0f;
		d3d->SetMaterial(&material);
		STATEMANAGER.SetTexture(0, nullptr);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
		const std::vector<VertexNormal> quad = {
			{20.0f, 20.0f, -0.5f, 0.0f, 0.0f, 1.0f, 0xFFFF0000u, 0.0f, 0.0f},
			{140.0f, 20.0f, -0.5f, 0.0f, 0.0f, 1.0f, 0xFFFF0000u, 1.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, 0.0f, 0.0f, 1.0f, 0xFFFF0000u, 1.0f, 1.0f},
			{20.0f, 20.0f, -0.5f, 0.0f, 0.0f, 1.0f, 0xFFFF0000u, 0.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, 0.0f, 0.0f, 1.0f, 0xFFFF0000u, 1.0f, 1.0f},
			{20.0f, 100.0f, -0.5f, 0.0f, 0.0f, 1.0f, 0xFFFF0000u, 0.0f, 1.0f},
		};
		DrawVertices(d3d, kFvfNormal, quad.data(), (uint32_t)sizeof(VertexNormal), 2);
		Frame frame;
		TEST_ASSERT(capture(frame));
		d3d->LightEnable(0, FALSE);
		return frame;
	};
	const Frame litOn = drawLit(1);
	const Frame litOff = drawLit(0);
	std::printf("[info] %s colorvertex on=%s off=%s centre=(%u,%u,%u)\n", rendererTag,
				litOn.hash.c_str(), litOff.hash.c_str(), PixelAt(litOn.image, 80, 60)[0],
				PixelAt(litOn.image, 80, 60)[1], PixelAt(litOn.image, 80, 60)[2]);
	TEST_ASSERT_MSG(litOn.hash == litOff.hash, "COLORVERTEX must be inert");
	// The lit colour comes from the material, not from the red vertex diffuse.
	TEST_ASSERT(!(PixelAt(litOn.image, 80, 60)[0] == 255 && PixelAt(litOn.image, 80, 60)[1] == 0 &&
				  PixelAt(litOn.image, 80, 60)[2] == 0));

	// ------------------------------------------- 3. D3DTA_CONSTANT == D3DTA_TFACTOR
	TEST_SECTION("D3DTA_CONSTANT aliases D3DTA_TFACTOR and D3DTA_SPECULAR aliases D3DTA_DIFFUSE");
	auto drawArg = [&](DWORD arg) -> Frame
	{
		ResetFrame(renderer, d3d);
		STATEMANAGER.SetTexture(0, nullptr);
		STATEMANAGER.SetRenderState(D3DRS_TEXTUREFACTOR, 0xFF804020u);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, arg);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, arg == D3DTA_TFACTOR || arg == D3DTA_CONSTANT
																? arg
																: D3DTA_DIFFUSE);
		DrawQuad(d3d, 0xFF3366CCu);
		Frame frame;
		TEST_ASSERT(capture(frame));
		return frame;
	};
	const Frame tfactor = drawArg(D3DTA_TFACTOR);
	const Frame constantArg = drawArg(D3DTA_CONSTANT);
	const Frame diffuse = drawArg(D3DTA_DIFFUSE);
	const Frame specular = drawArg(D3DTA_SPECULAR);
	std::printf("[info] %s tfactor=%s constant=%s diffuse=%s specular=%s centre=(%u,%u,%u)\n",
				rendererTag, tfactor.hash.c_str(), constantArg.hash.c_str(), diffuse.hash.c_str(),
				specular.hash.c_str(), PixelAt(tfactor.image, 80, 60)[0],
				PixelAt(tfactor.image, 80, 60)[1], PixelAt(tfactor.image, 80, 60)[2]);
	TEST_ASSERT_MSG(constantArg.hash == tfactor.hash, "D3DTA_CONSTANT must alias D3DTA_TFACTOR");
	TEST_ASSERT_MSG(specular.hash == diffuse.hash, "D3DTA_SPECULAR must alias the primary colour");
	TEST_ASSERT(PixelAt(tfactor.image, 80, 60)[2] == 0x20); // texture factor B
	TEST_ASSERT(PixelAt(diffuse.image, 80, 60)[2] == 0xCC); // vertex diffuse B

	// ------------------------------------------- 4. D3DFVF_PSIZE is skipped
	TEST_SECTION("D3DFVF_PSIZE bytes are skipped in the vertex layout");
	ResetFrame(renderer, d3d);
	STATEMANAGER.SetTexture(0, green);
	{
		const std::vector<VertexPsize> quad = {
			{20.0f, 20.0f, -0.5f, 7.0f, 0xFFFFFFFFu, 0.0f, 0.0f},
			{140.0f, 20.0f, -0.5f, 7.0f, 0xFFFFFFFFu, 1.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, 7.0f, 0xFFFFFFFFu, 1.0f, 1.0f},
			{20.0f, 20.0f, -0.5f, 7.0f, 0xFFFFFFFFu, 0.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, 7.0f, 0xFFFFFFFFu, 1.0f, 1.0f},
			{20.0f, 100.0f, -0.5f, 7.0f, 0xFFFFFFFFu, 0.0f, 1.0f},
		};
		DrawVertices(d3d, kFvfPsize, quad.data(), (uint32_t)sizeof(VertexPsize), 2);
	}
	TEST_ASSERT(capture(other));
	std::printf("[info] %s psize centre=(%u,%u,%u)\n", rendererTag, PixelAt(other.image, 80, 60)[0],
				PixelAt(other.image, 80, 60)[1], PixelAt(other.image, 80, 60)[2]);
	TEST_ASSERT(PixelAt(other.image, 80, 60)[1] == 0xC0); // green texture read at the right offset
	TEST_ASSERT(PixelAt(other.image, 80, 60)[0] == 0x20);

	// ------------------------------------------- 5. D3DRS_BLENDFACTOR absent
	TEST_SECTION("D3DRS_BLENDFACTOR / D3DBLEND_BLENDFACTOR are not in the compat header");
#ifdef D3DRS_BLENDFACTOR
	TEST_ASSERT_MSG(false, "D3DRS_BLENDFACTOR appeared: the seam now needs a blend-factor state");
#endif
#ifdef D3DBLEND_BLENDFACTOR
	TEST_ASSERT_MSG(false, "D3DBLEND_BLENDFACTOR appeared: the seam now needs a blend-factor state");
#endif

	// ------------------------------------------- 6. pipeline key matrix
	TEST_SECTION("pipeline key matrix: single-field variations and baseline re-use");
	auto drawVariant = [&](uint32_t variant) -> Frame
	{
		ResetFrame(renderer, d3d);
		STATEMANAGER.SetTexture(0, white);
		switch (variant)
		{
			case 0: // baseline
				break;
			case 1: // alpha blend, vertex alpha 128
				STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
				STATEMANAGER.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
				STATEMANAGER.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
				STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
				break;
			case 2: // depth test never passes
				STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
				STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
				STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_NEVER);
				break;
			case 3: // backface cull of the clockwise quad
				STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_CW);
				break;
			case 4: // wireframe fill (GLES has no polygon mode: documented exception)
				STATEMANAGER.SetRenderState(D3DRS_FILLMODE, D3DFILL_WIREFRAME);
				break;
			case 5: // red-only colour write mask
				STATEMANAGER.SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED);
				break;
			case 6: // point primitives instead of triangles
				break;
			default:
				break;
		}
		if (variant == 6)
		{
			const std::vector<Vertex> points = Quad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f, 0xFFFFFFFFu);
			DrawVertices(d3d, kFvf, points.data(), (uint32_t)sizeof(Vertex), 6, D3DPT_POINTLIST);
		}
		else
		{
			const uint32_t color = variant == 1 ? 0x80FFFFFFu : 0xFFFFFFFFu;
			DrawQuad(d3d, color);
		}
		Frame frame;
		TEST_ASSERT(capture(frame));
		return frame;
	};

	ResetFrame(renderer, d3d);
	STATEMANAGER.SetTexture(0, white);
	DrawQuad(d3d, 0xFFFFFFFFu);
	TEST_ASSERT(capture(base));
	std::printf("[info] %s key_matrix baseline=%s\n", rendererTag, base.hash.c_str());
	struct NamedVariant
	{
			const char* name;
			uint32_t variant;
			bool sameOnGles;
	};
	const NamedVariant variants[] = {
		{"blend", 1, false},
		{"depth_never", 2, false},
		{"cull_cw", 3, false},
		{"wireframe", 4, true},
		{"colorwrite_red", 5, false},
		{"point_list", 6, false},
	};
	for (const NamedVariant& v : variants)
	{
		const Frame frame = drawVariant(v.variant);
		const bool same = frame.hash == base.hash;
		const bool sameExpected = (v.sameOnGles && std::strcmp(rendererTag, "GLES") == 0);
		std::printf("[info] %s key_%s=%s same_as_baseline=%d\n", rendererTag, v.name,
					frame.hash.c_str(), (int)same);
		TEST_ASSERT_MSG(same == sameExpected,
						"a single-field pipeline state change must not reuse the baseline pipeline");
		// Re-draw the baseline after the variation: the cached pipeline lookup
		// must return the baseline frame again (no stale binding).
		const Frame repeat = drawVariant(0);
		TEST_ASSERT_MSG(repeat.hash == base.hash, "baseline frame must be reproducible after a variation");
	}

	// ------------------------------------------- 7. full-target Clear
	TEST_SECTION("Clear clears the whole target ignoring scissor and colour/depth write masks");
	auto drawScissoredRedOnly = [&]()
	{
		ResetFrame(renderer, d3d);
		STATEMANAGER.SetTexture(0, white);
		const RECT rect = {40, 40, 100, 80};
		TEST_ASSERT(d3d->SetScissorRect(&rect) == S_OK);
		STATEMANAGER.SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED);
		DrawQuad(d3d, 0xFFFFFFFFu);
	};
	drawScissoredRedOnly();
	TEST_ASSERT(capture(other));
	std::printf("[info] %s clear_full draw centre=(%u,%u,%u) corner=(%u,%u,%u)\n", rendererTag,
				PixelAt(other.image, 80, 60)[0], PixelAt(other.image, 80, 60)[1], PixelAt(other.image, 80, 60)[2],
				PixelAt(other.image, 10, 10)[0], PixelAt(other.image, 10, 10)[1], PixelAt(other.image, 10, 10)[2]);
	TEST_ASSERT_MSG(PixelAt(other.image, 80, 60)[0] == 0xFF && PixelAt(other.image, 80, 60)[1] == 0x18 &&
							PixelAt(other.image, 80, 60)[2] == 0x20,
					"the scissored red-only probe writes red inside the rect only");
	TEST_ASSERT_MSG(PixelAt(other.image, 10, 10)[0] == 0x10 && PixelAt(other.image, 10, 10)[1] == 0x18,
					"the scissored red-only probe leaves pixels outside the rect untouched");
	// Colour + depth clear while the scissor and the red-only write mask are
	// still the state left by the last ApplyState: the whole target clears.
	d3d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_ARGB(255, 0x33, 0x66, 0x99), 1.0f, 0);
	TEST_ASSERT(capture(other));
	std::printf("[info] %s clear_full clear centre=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)\n", rendererTag,
				PixelAt(other.image, 80, 60)[0], PixelAt(other.image, 80, 60)[1], PixelAt(other.image, 80, 60)[2],
				PixelAt(other.image, 80, 60)[3], PixelAt(other.image, 4, 4)[0], PixelAt(other.image, 4, 4)[1],
				PixelAt(other.image, 4, 4)[2], PixelAt(other.image, 4, 4)[3]);
	const uint8_t* clrCentre = PixelAt(other.image, 80, 60);
	const uint8_t* clrCorner = PixelAt(other.image, 4, 4);
	TEST_ASSERT_MSG(clrCentre[0] == 0x33 && clrCentre[1] == 0x66 && clrCentre[2] == 0x99 && clrCentre[3] == 0xFF &&
							clrCorner[0] == 0x33 && clrCorner[1] == 0x66 && clrCorner[2] == 0x99 && clrCorner[3] == 0xFF,
					"Clear must ignore the bound scissor rect and colour-write mask");
	// Restoration probe: the draw state saved by ApplyState is still there, a
	// full-mask draw writes every channel; then the depth clear with a closed
	// depth write mask: the depth written at 0.75 by the first quad must be
	// gone, so a later quad at 0.5 passes where it used to be occluded.
	STATEMANAGER.SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
	STATEMANAGER.SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
	ResetFrame(renderer, d3d);
	STATEMANAGER.SetTexture(0, white);
	STATEMANAGER.SetRenderState(D3DRS_ZENABLE, TRUE);
	STATEMANAGER.SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
	STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
	{
		const std::vector<Vertex> back = Quad(40.0f, 40.0f, 100.0f, 80.0f, -500.0f, 0xFF0000FFu);
		DrawVertices(d3d, kFvf, back.data(), (uint32_t)sizeof(Vertex), 2);
	}
	STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
	d3d->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
	STATEMANAGER.SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
	DrawQuad(d3d, 0xFF00FF00u);
	TEST_ASSERT(capture(other));
	std::printf("[info] %s clear_full depth centre=(%u,%u,%u)\n", rendererTag,
				PixelAt(other.image, 70, 60)[0], PixelAt(other.image, 70, 60)[1], PixelAt(other.image, 70, 60)[2]);
	TEST_ASSERT_MSG(PixelAt(other.image, 70, 60)[1] == 0xFF && PixelAt(other.image, 70, 60)[0] == 0x00,
					"Clear(ZBUFFER) must ignore ZWRITEENABLE and clear the whole depth buffer");

	// ------------------------------------------- 8. GL combiner shader path
	TEST_SECTION("combiner shader path: portable fog, projective Q and honest link failure");
	// 8a. Independent perspective fog through the combiner shader. This runs
	// before the projective assertion so a fog failure is never masked by the
	// projective Q check. LINEAR fog start 4 end 6 at eye z = 5 gives fog
	// factor 0.5, so white fog and the green texel mix to (144, 224, 160).
	// The fixed-function fog stage does not run with a fragment shader, so
	// the shader evaluates the fog from eye-space depth reconstructed from
	// the projection matrix (native Mesa 26.3.2 drops gl_FogFragCoord).
	LPDIRECT3DTEXTURE9 split = nullptr;
	TEST_ASSERT(SUCCEEDED(D3DXCreateTexture(d3d, 8, 8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &split)) &&
				split != nullptr);
	{
		D3DLOCKED_RECT locked = {};
		TEST_ASSERT(SUCCEEDED(split->LockRect(0, &locked, nullptr, 0)));
		for (int y = 0; y < 8; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(locked.pBits) +
														 static_cast<std::size_t>(y) * locked.Pitch);
			for (int x = 0; x < 8; ++x)
				row[x] = x < 4 ? 0xFF20C040u : 0xFFC04020u;
		}
		split->UnlockRect(0);
	}
	auto setCombinerState = [&](LPDIRECT3DTEXTURE9 tex)
	{
		STATEMANAGER.SetTexture(0, tex);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		STATEMANAGER.SetRenderState(D3DRS_TEXTUREFACTOR, 0xFF000000u);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MULTIPLYADD);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG0, D3DTA_TFACTOR);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	};
	auto setFogState = [&]()
	{
		renderer.SetEyeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f);
		renderer.SetPerspective(60.0f, static_cast<float>(kWidth) / kHeight, 0.5f, 100.0f);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_FOGCOLOR, 0xFFFFFFFFu);
		STATEMANAGER.SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR);
		STATEMANAGER.SetRenderState(D3DRS_FOGSTART, FloatBits(4.0f));
		STATEMANAGER.SetRenderState(D3DRS_FOGEND, FloatBits(6.0f));
	};
	ResetFrame(renderer, d3d);
	setCombinerState(green);
	setFogState();
	{
		const std::vector<Vertex> farQuad = Quad(-4.0f, 3.0f, 4.0f, -3.0f, 5.0f, 0xFFFFFFFFu);
		DrawVertices(d3d, kFvf, farQuad.data(), (uint32_t)sizeof(Vertex), 2);
	}
	TEST_ASSERT(capture(other));
	std::printf("[info] %s combiner_fog (80,60)=(%u,%u,%u)\n", rendererTag, PixelAt(other.image, 80, 60)[0],
				PixelAt(other.image, 80, 60)[1], PixelAt(other.image, 80, 60)[2]);
	TEST_ASSERT_MSG(std::abs((int)PixelAt(other.image, 80, 60)[0] - 143) <= 4 &&
							std::abs((int)PixelAt(other.image, 80, 60)[1] - 223) <= 4 &&
							std::abs((int)PixelAt(other.image, 80, 60)[2] - 159) <= 4,
					"the combiner shader must apply the fog the fixed pipeline would have applied");

	// 8b. Portable fog + projective texture in one draw: the same u/q
	// boundary as 8c, with LINEAR fog applied (white fog / split texel mix).
	D3DXMATRIX projTex;
	D3DXMatrixIdentity(&projTex);
	projTex._14 = 0.5f;
	projTex._24 = 0.5f;
	// GL (fixed) and GLES divide per fragment; the Vulkan shader divides in
	// the vertex shader and interpolates the result, so its boundary lands
	// elsewhere (documented VK projective exception): pin both halves there.
	const bool exactProj = std::strcmp(rendererTag, "VK") != 0;
	ResetFrame(renderer, d3d);
	setCombinerState(split);
	setFogState();
	STATEMANAGER.SetTransform(D3DTS_TEXTURE0, &projTex);
	STATEMANAGER.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
	STATEMANAGER.SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT3 | D3DTTFF_PROJECTED);
	{
		const std::vector<Vertex> farQuad = Quad(-4.0f, 3.0f, 4.0f, -3.0f, 5.0f, 0xFFFFFFFFu);
		DrawVertices(d3d, kFvf, farQuad.data(), (uint32_t)sizeof(Vertex), 2);
	}
	TEST_ASSERT(capture(other));
	const int pxLeft = 120;
	const int pxRight = 2;
	std::printf("[info] %s fog_projective (%d,60)=(%u,%u,%u) (%d,60)=(%u,%u,%u)\n", rendererTag,
				pxLeft, PixelAt(other.image, pxLeft, 60)[0], PixelAt(other.image, pxLeft, 60)[1],
				PixelAt(other.image, pxLeft, 60)[2], pxRight, PixelAt(other.image, pxRight, 60)[0],
				PixelAt(other.image, pxRight, 60)[1], PixelAt(other.image, pxRight, 60)[2]);
	TEST_ASSERT_MSG(std::abs((int)PixelAt(other.image, pxLeft, 60)[0] - 143) <= 4 &&
							std::abs((int)PixelAt(other.image, pxLeft, 60)[1] - 223) <= 4 &&
							std::abs((int)PixelAt(other.image, pxLeft, 60)[2] - 159) <= 4,
					"the projective combiner must apply fog to the left half");
	TEST_ASSERT_MSG(std::abs((int)PixelAt(other.image, pxRight, 60)[0] - 223) <= 4 &&
							std::abs((int)PixelAt(other.image, pxRight, 60)[1] - 159) <= 4 &&
							std::abs((int)PixelAt(other.image, pxRight, 60)[2] - 143) <= 4,
					"the projective combiner must apply fog to the right half");

	// 8c. Projective texture without fog (MULTIPLYADD with a black texture
	// factor and a white diffuse equals the texel). The texture matrix makes
	// q = 1 + 0.5u + 0.5v, so the sampled u is u/q: the boundary of the 8x8
	// split texture moves from u = 0.5 to about u = 0.61.
	ResetFrame(renderer, d3d);
	setCombinerState(split);
	STATEMANAGER.SetTransform(D3DTS_TEXTURE0, &projTex);
	STATEMANAGER.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
	STATEMANAGER.SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT3 | D3DTTFF_PROJECTED);
	{
		const std::vector<Vertex> full = Quad(0.0f, 0.0f, static_cast<float>(kWidth),
											  static_cast<float>(kHeight), -0.5f, 0xFFFFFFFFu);
		DrawVertices(d3d, kFvf, full.data(), (uint32_t)sizeof(Vertex), 2);
	}
	TEST_ASSERT(capture(other));
	std::printf("[info] %s projective (120,60)=(%u,%u,%u) (140,60)=(%u,%u,%u) (40,60)=(%u,%u,%u)\n",
				rendererTag, PixelAt(other.image, 120, 60)[0], PixelAt(other.image, 120, 60)[1],
				PixelAt(other.image, 120, 60)[2], PixelAt(other.image, 140, 60)[0],
				PixelAt(other.image, 140, 60)[1], PixelAt(other.image, 140, 60)[2],
				PixelAt(other.image, 40, 60)[0], PixelAt(other.image, 40, 60)[1],
				PixelAt(other.image, 40, 60)[2]);
	// u/q = 0.75/1.625 = 0.46 -> left half (0x20,0xC0,0x40); the undivided
	// shader read u = 0.75 and returned the right half (0xC0,0x40,0x20).
	if (exactProj)
	{
		TEST_ASSERT_MSG(PixelAt(other.image, 120, 60)[0] == 0x20 && PixelAt(other.image, 120, 60)[1] == 0xC0 &&
							PixelAt(other.image, 120, 60)[2] == 0x40,
						"the combiner shader must divide the projective texture coordinate by Q");
		TEST_ASSERT_MSG(PixelAt(other.image, 140, 60)[0] == 0xC0 && PixelAt(other.image, 140, 60)[1] == 0x40,
						"u/q = 0.875/1.6875 = 0.52 samples the right half");
	}
	else
	{
		TEST_ASSERT_MSG(PixelAt(other.image, 40, 60)[0] == 0x20 && PixelAt(other.image, 150, 60)[0] == 0xC0,
						"the projective texture samples both halves");
	}
	// 8d. Forced combiner failure: GL must fail the draw instead of rendering
	// with program 0; GLES/VK own their draw shader and are not affected.
	setenv("OPENMT2_GL_COMBINE_FAIL", "1", 1);
	ResetFrame(renderer, d3d);
	setCombinerState(white);
	{
		const std::vector<Vertex> quad = Quad(20.0f, 20.0f, 140.0f, 100.0f, -0.5f, 0xFFFFFFFFu);
		d3d->SetFVF(kFvf);
		const HRESULT hr = d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, quad.data(), (UINT)sizeof(Vertex));
		const bool isGl = std::strcmp(rendererTag, "GL") == 0;
		std::printf("[info] %s combine_fail hr=0x%08x\n", rendererTag, (unsigned)hr);
		TEST_ASSERT_MSG(isGl ? hr == E_FAIL : hr == S_OK,
						"GL must fail the draw when the combine shader is unavailable");
	}
	unsetenv("OPENMT2_GL_COMBINE_FAIL");
	split->Release();

	// ------------------------------------------- 9. upload failure propagation
	TEST_SECTION("a rejected texture upload fails through UnlockRect");
	{
		const RenderCaps caps = Platform_GetRenderBackend().Caps();
		const UINT tooBig = caps.maxTextureSize ? caps.maxTextureSize * 2 + 1 : 0;
		LPDIRECT3DTEXTURE9 huge = nullptr;
		HRESULT createHr = E_FAIL;
		if (tooBig > 0)
			createHr = D3DXCreateTexture(d3d, tooBig, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &huge);
		std::printf("[info] %s oversize maxTextureSize=%u create=0x%08x\n", rendererTag,
					caps.maxTextureSize, (unsigned)createHr);
		TEST_ASSERT_MSG(SUCCEEDED(createHr) && huge != nullptr,
						"oversize texture must be created so the upload failure path is exercised");
		{
			D3DLOCKED_RECT locked = {};
			HRESULT unlockHr = S_OK;
			bool unlockCalled = false;
			if (SUCCEEDED(huge->LockRect(0, &locked, nullptr, 0)))
			{
				unlockCalled = true;
				unlockHr = huge->UnlockRect(0);
			}
			std::printf("[info] %s oversize upload unlock=0x%08x called=%d\n", rendererTag,
						(unsigned)unlockHr, unlockCalled ? 1 : 0);
			TEST_ASSERT_MSG(unlockCalled && unlockHr == E_FAIL,
							"an upload wider than maxTextureSize must fail through UnlockRect");
			huge->Release();
		}
	}

	white->Release();
	green->Release();
	device.Destroy();
	target.Destroy();
	TEST_PASS("leftover states are pinned and the pipeline key separates every single-field variation");
	return 0;
}
