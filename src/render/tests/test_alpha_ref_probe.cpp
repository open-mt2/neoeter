// ============================================================================
// test_alpha_ref_probe.cpp - alpha test comparison-domain probe
// ============================================================================
// The D3D9 alpha test compares the post-texture alpha against ALPHAREF. The
// reference is an 8-bit integer, and the alpha values reaching the test are
// 8-bit domain values; the GLES backend previously compared the float sampler
// output directly against the float reference (a == b), which is sensitive to
// last-bit differences in the two representations of the same 8-bit value.
// On RADV the unorm sampler conversion and the CPU-computed reference float
// disagree by one ULP, so EQUAL(128) discarded a fragment with alpha 128.
//
// This probe renders the comparison-domain fixture through the real facade and
// backend and reports each case, then asserts the D3D9/GL semantics:
//   - texture alpha 127/128/129 against reference 128 with EQUAL/GREATER/LESS
//   - the floating-point ULP drift case: texture alpha 1 + diffuse alpha 2
//     (stage ALPHAOP ADD) vs reference 3, EQUAL. The 8-bit domain result is 3,
//     so it must pass; the raw float sum (1/255 + 2/255) is not equal to the
//     reference float (3/255) in binary32 and fails without quantisation.
// The GLES backend quantises both sides to the 8-bit alpha-test domain before
// the comparison. GL and VK take their native paths; the shared cases must
// agree on all three.

#include <Neoeter/Render/StdAfx.h>
#include <Neoeter/Platform/RenderBackend.h>
#include <Neoeter/Render/GrpDevice.h>
#include <Neoeter/Render/StateManager.h>

#if defined(OPENMT2_RENDERER_VK)
#include <support/OffscreenVK.h>
#else
#include <support/OffscreenGL.h>
#endif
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

	struct Renderer : public CGraphicBase
	{
			LPDIRECT3DDEVICE9 Device() const { return ms_lpd3dDevice; }
	};

	std::vector<Vertex> Quad(uint32_t color)
	{
		return {
			{20.0f, 20.0f, -0.5f, color, 0.0f, 0.0f},
			{140.0f, 20.0f, -0.5f, color, 1.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, color, 1.0f, 1.0f},
			{20.0f, 20.0f, -0.5f, color, 0.0f, 0.0f},
			{140.0f, 100.0f, -0.5f, color, 1.0f, 1.0f},
			{20.0f, 100.0f, -0.5f, color, 0.0f, 1.0f},
		};
	}

	LPDIRECT3DTEXTURE9 MakeSolidTexture(LPDIRECT3DDEVICE9 device, uint32_t color, int size = 4)
	{
		LPDIRECT3DTEXTURE9 texture = nullptr;
		if (FAILED(D3DXCreateTexture(device, size, size, 1, 0, D3DFMT_A8R8G8B8,
									D3DPOOL_MANAGED, &texture)))
			return nullptr;
		D3DLOCKED_RECT locked = {};
		if (FAILED(texture->LockRect(0, &locked, nullptr, 0)))
		{
			texture->Release();
			return nullptr;
		}
		for (int y = 0; y < size; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(
				static_cast<uint8_t*>(locked.pBits) + static_cast<std::size_t>(y) * locked.Pitch);
			for (int x = 0; x < size; ++x)
				row[x] = color;
		}
		texture->UnlockRect(0);
		return texture;
	}

	void ResetFrame(Renderer& renderer, LPDIRECT3DDEVICE9 d3d)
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
		d3d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 1.0f, 0);
	}

	const uint8_t* PixelAt(const render::Image& image, int x, int y)
	{
		return &image.rgba[(static_cast<std::size_t>(y) * image.width + x) * 4];
	}

	struct ProbeCase
	{
			const char* name;
			int textureAlpha;
			int diffuseAlpha;
			uint32_t alphaOp;
			int alphaRef;
			uint32_t alphaFunc;
			bool expectPass;
			bool assertOnAllBackends;
	};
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

	const ProbeCase cases[] = {
		{"tex127_equal_ref128", 127, 255, D3DTOP_SELECTARG1, 128, D3DCMP_EQUAL, false, true},
		{"tex128_equal_ref128", 128, 255, D3DTOP_SELECTARG1, 128, D3DCMP_EQUAL, true, true},
		{"tex129_equal_ref128", 129, 255, D3DTOP_SELECTARG1, 128, D3DCMP_EQUAL, false, true},
		{"tex128_equal_ref127", 128, 255, D3DTOP_SELECTARG1, 127, D3DCMP_EQUAL, false, true},
		{"tex128_equal_ref129", 128, 255, D3DTOP_SELECTARG1, 129, D3DCMP_EQUAL, false, true},
		{"tex129_equal_ref129", 129, 255, D3DTOP_SELECTARG1, 129, D3DCMP_EQUAL, true, true},
		{"tex128_greater_ref128", 128, 255, D3DTOP_SELECTARG1, 128, D3DCMP_GREATER, false, true},
		{"tex128_greater_ref127", 128, 255, D3DTOP_SELECTARG1, 127, D3DCMP_GREATER, true, true},
		{"tex128_less_ref128", 128, 255, D3DTOP_SELECTARG1, 128, D3DCMP_LESS, false, true},
		{"tex127_less_ref128", 127, 255, D3DTOP_SELECTARG1, 128, D3DCMP_LESS, true, true},
		// Binary32 drift: 1/255 + 2/255 != 3/255 as floats; 8-bit domain sum is 3.
		{"add_1plus2_equal_ref3", 1, 2, D3DTOP_ADD, 3, D3DCMP_EQUAL, true, false},
	};

	std::size_t sharedFailures = 0;
	std::size_t driftFailures = 0;
	for (const ProbeCase& probe : cases)
	{
		ResetFrame(renderer, d3d);
		LPDIRECT3DTEXTURE9 texture =
			MakeSolidTexture(d3d, D3DCOLOR_ARGB(probe.textureAlpha, 200, 50, 50));
		TEST_ASSERT(texture != nullptr);
		STATEMANAGER.SetTexture(0, texture);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAFUNC, probe.alphaFunc);
		STATEMANAGER.SetRenderState(D3DRS_ALPHAREF, static_cast<DWORD>(probe.alphaRef));
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, probe.alphaOp);
		if (probe.alphaOp == D3DTOP_ADD)
		{
			STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
			STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
		}
		const uint32_t vertexColor = D3DCOLOR_ARGB(probe.diffuseAlpha, 255, 255, 255);
		const std::vector<Vertex> quad = Quad(vertexColor);
		d3d->SetFVF(kFvf);
		STATEMANAGER.DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, quad.data(),
									 static_cast<uint32_t>(sizeof(Vertex)));
		STATEMANAGER.EndScene();

		render::Image image;
#if defined(OPENMT2_RENDERER_VK)
		const bool captured = target.Capture(&image, &error);
#else
		const bool captured = target.Capture(&image, &error);
#endif
		if (!captured)
		{
			std::fprintf(stderr, "[FAIL] %s: capture failed: %s\n", probe.name, error.c_str());
			texture->Release();
			device.Destroy();
			target.Destroy();
			return 1;
		}
		const uint8_t* px = PixelAt(image, 80, 60);
		const int expectedAlpha = probe.alphaOp == D3DTOP_ADD
			? (probe.textureAlpha + probe.diffuseAlpha > 255 ? 255 : probe.textureAlpha + probe.diffuseAlpha)
			: probe.textureAlpha;
		const bool observedPass = px[0] == 200 && px[1] == 50 && px[2] == 50 &&
								  px[3] == static_cast<uint8_t>(expectedAlpha);
		const bool observedDiscard = px[0] == 0x10 && px[1] == 0x18 && px[2] == 0x20 && px[3] == 0xFF;
		const bool ok = probe.expectPass ? observedPass : observedDiscard;
		std::printf("[probe] %-4s %-24s expect=%s observed=%s pixel=(%u,%u,%u,%u)\n",
					rendererTag, probe.name, probe.expectPass ? "PASS" : "DISCARD",
					ok ? (observedPass ? "PASS" : "DISCARD") : "OTHER",
					px[0], px[1], px[2], px[3]);
		if (!ok)
		{
			if (probe.assertOnAllBackends)
				++sharedFailures;
			else
				++driftFailures;
		}
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		STATEMANAGER.SetTexture(0, nullptr);
		texture->Release();
	}

	device.Destroy();
	target.Destroy();

	std::printf("[summary] %s shared_failed=%zu drift_failed=%zu\n", rendererTag,
				sharedFailures, driftFailures);
	TEST_ASSERT_MSG(sharedFailures == 0, "alpha test comparison-domain cases failed");
#if defined(OPENMT2_RENDERER_GLES)
	// The GLES float compare failed the ULP drift case before the quantisation
	// fix; the fixed shader compares in the 8-bit alpha-test domain.
	TEST_ASSERT_MSG(driftFailures == 0, "GLES must compare in the 8-bit alpha domain");
#else
	(void)driftFailures;
#endif
	return 0;
}
