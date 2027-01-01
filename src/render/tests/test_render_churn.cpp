// ============================================================================
// test_render_churn.cpp - descriptor/material churn across frames
// ============================================================================
// The Vulkan backend caches one descriptor set per (texture slot, generation,
// view epoch, sampler key), allocated from a fixed pool budget of 1,024 sets
// (1,024 dynamic uniform buffers, 2,048 image descriptors). A real session
// changes sampler state per material and re-creates textures over time, so the
// fixed pool used to run out for good once the descriptor set cache grew past
// it.
//
// This test walks kFrames frames of kDrawsPerFrame draws, each draw with a
// unique border colour in the sampler state (a new sampler key, hence a new
// descriptor set) and a fresh texture generation per frame. The CTest sets
// OPENMT2_VK_DESC_POOL_SETS=32 so the small budget is exceeded several times
// and the pool recycling is exercised; the default budget is 1,024 sets.
// Every draw must succeed and each frame must show the texture colour.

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
#include <cstring>
#include <string>
#include <vector>

namespace
{
	constexpr int kWidth = 64;
	constexpr int kHeight = 48;
	constexpr uint32_t kBackground = 0xFF101820u;
	constexpr int kFrames = 2;
	constexpr int kHeadlessFrames = 3;
	constexpr int kDrawsPerFrame = 40;
	constexpr uint32_t kTexColor = 0xFF20C040u;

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

	std::vector<Vertex> Quad(float left, float top, float right, float bottom, float z, uint32_t color)
	{
		return {
			{left, top, z, color, 0.0f, 0.0f},
			{right, top, z, color, 1.0f, 0.0f},
			{right, bottom, z, color, 1.0f, 1.0f},
			{left, top, z, color, 0.0f, 0.0f},
			{right, bottom, z, color, 1.0f, 1.0f},
			{left, bottom, z, color, 0.0f, 1.0f},
		};
	}

	bool FillTexture(LPDIRECT3DTEXTURE9 texture, uint32_t color)
	{
		D3DLOCKED_RECT locked = {};
		if (FAILED(texture->LockRect(0, &locked, nullptr, 0)))
			return false;
		for (int y = 0; y < 16; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(
				static_cast<uint8_t*>(locked.pBits) + static_cast<std::size_t>(y) * locked.Pitch);
			for (int x = 0; x < 16; ++x)
				row[x] = color;
		}
		return SUCCEEDED(texture->UnlockRect(0));
	}

	struct Frame
	{
			render::Image image;
	};

	bool CaptureFrame(void* target, Frame& out, std::string& error)
	{
		bool ok = false;
#if defined(OPENMT2_RENDERER_VK)
		ok = static_cast<render::OffscreenVK*>(target)->Capture(&out.image, &error);
#else
		ok = static_cast<render::OffscreenGL*>(target)->Capture(&out.image, &error);
#endif
		return ok;
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	bool headless = false;
	for (int i = 1; i < argc; ++i)
		if (std::strcmp(argv[i], "--headless") == 0)
			headless = true;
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
	if (device.Create(reinterpret_cast<PlatformWindow>(1), kWidth, kHeight, true, 32, 0) !=
		CGraphicDevice::CREATE_OK)
	{
		std::fprintf(stderr, "[FAIL] CGraphicDevice::Create failed\n");
		device.Destroy();
		target.Destroy();
		return 1;
	}

	Renderer renderer;
	LPDIRECT3DDEVICE9 d3d = renderer.Device();
	TEST_ASSERT(d3d != nullptr);

	int draws = 0;
	int generations = 0;
	const int frames = headless ? kHeadlessFrames : kFrames;
	for (int frameIndex = 0; frameIndex < frames; ++frameIndex)
	{
		STATEMANAGER.SetDefaultState();
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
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
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);
		STATEMANAGER.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_BORDER);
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

		LPDIRECT3DTEXTURE9 texture = nullptr;
		TEST_ASSERT(SUCCEEDED(D3DXCreateTexture(d3d, 16, 16, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
												&texture)) && texture != nullptr);
		TEST_ASSERT(FillTexture(texture, kTexColor));
		++generations;
		if ((frameIndex % 8) == 0)
		{
			// Re-unlock: re-uploads and replaces the backend view (view epoch).
			TEST_ASSERT(FillTexture(texture, kTexColor));
		}
		STATEMANAGER.SetTexture(0, texture);
		for (int draw = 0; draw < kDrawsPerFrame; ++draw)
		{
			const int index = frameIndex * kDrawsPerFrame + draw;
			// Unique border colour -> unique sampler key -> unique descriptor set.
			STATEMANAGER.SetSamplerState(0, D3DSAMP_BORDERCOLOR, 0xFF000000u | (uint32_t)index);
			const std::vector<Vertex> quad = Quad(0.0f, 0.0f, static_cast<float>(kWidth),
												  static_cast<float>(kHeight), -0.5f, 0xFFFFFFFFu);
			d3d->SetFVF(kFvf);
			const HRESULT hr = d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, quad.data(),
													(UINT)sizeof(Vertex));
			if (hr != S_OK)
			{
				std::printf("[FAIL] %s draw %d (after %d draws) failed hr=0x%08x\n", rendererTag, index,
							draws, (unsigned)hr);
				return 1;
			}
			++draws;
		}
		STATEMANAGER.SetTexture(0, nullptr);
		texture->Release();
		STATEMANAGER.EndScene();
		if (headless)
		{
			// Headless frame without Readback/Capture: Present only closes
			// the render pass; the next BeginFrame drains and flushes.
			// OPENMT2_VK_DESC_POOL_MAX_LIVE=1 with a 32-set budget trips if
			// retired pools are not flushed there.
			if (!Platform_GetRenderBackend().Present())
			{
				std::printf("[FAIL] %s headless Present failed frame %d\n", rendererTag, frameIndex);
				return 1;
			}
			continue;
		}
		Frame frame;
		if (!CaptureFrame(&target, frame, error))
		{
			std::fprintf(stderr, "[FAIL] capture frame %d: %s\n", frameIndex, error.c_str());
			return 1;
		}
		const uint8_t* p = &frame.image.rgba[(static_cast<std::size_t>(kHeight / 2) * frame.image.width +
											  kWidth / 2) * 4];
		if (p[0] != 0x20 || p[1] != 0xC0 || p[2] != 0x40)
		{
			std::printf("[FAIL] %s frame %d centre=(%u,%u,%u)\n", rendererTag, frameIndex, p[0], p[1], p[2]);
			return 1;
		}
	}

	std::printf("[info] %s churn%s: %d draws, %d texture generations over %d frames\n", rendererTag,
				headless ? " headless" : "", draws, generations, frames);
	device.Destroy();
	target.Destroy();
	if (headless)
		Platform_ResetRenderBackend();
	TEST_PASS("material/texture churn beyond the descriptor pool budget keeps drawing");
	return 0;
}
