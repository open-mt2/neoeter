// ============================================================================
// test_render_targets.cpp - target state split and failure propagation
// ============================================================================
// Pins the three target states introduced by the target-state split:
//   1. intentional storage-less seam texture: Clear/Draw succeed untouched;
//   2. failed allocation (upload rejected) bound as colour target: Clear/Draw
//      fail and the previously bound target contents stay unchanged;
//   3. invalid setup (Vulkan mip-chain colour target, colour/depth size
//      mismatch): Clear/Draw fail and the previously bound target is unchanged.
//   4. D3D façade: SetRenderTarget on a recognised RT texture whose lazy
//      upload failed must not bind the default target; Clear/Draw return
//      E_FAIL and the default target is untouched.
// ============================================================================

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
	constexpr uint32_t kTargetA = 0xFF303840u;
	constexpr uint32_t kTargetB = 0xFFA06020u;
	constexpr uint32_t kDrawColor = 0xFF20C040u;

	struct Vertex
	{
		float x, y, z;
		uint32_t color;
		float u, v;
	};
	constexpr uint32_t kFvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;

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

	uint32_t HashPixels(const std::vector<uint32_t>& px)
	{
		uint32_t h = 2166136261u;
		for (uint32_t v : px)
		{
			h ^= v;
			h *= 16777619u;
		}
		return h;
	}

	struct Renderer : public CGraphicBase
	{
		LPDIRECT3DDEVICE9 Device() const { return ms_lpd3dDevice; }
	};

	void SetupState(Renderer& renderer, int width, int height)
	{
		STATEMANAGER.SetDefaultState();
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, FALSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		STATEMANAGER.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		for (uint32_t s = 0; s < kRenderMaxTextureStages; ++s)
			STATEMANAGER.SetTexture(s, nullptr);
		D3DVIEWPORT9 vp = {0, 0, (DWORD)width, (DWORD)height, 0.0f, 1.0f};
		renderer.Device()->SetViewport(&vp);
		renderer.SetOrtho2D(static_cast<float>(width), static_cast<float>(height), 1.0f);
		D3DXMATRIX id;
		D3DXMatrixIdentity(&id);
		STATEMANAGER.SetTransform(D3DTS_WORLD, &id);
		STATEMANAGER.SetTransform(D3DTS_VIEW, &id);
	}

	bool ReadTarget(IRenderBackend& backend, int width, int height, std::vector<uint32_t>& out)
	{
		out.assign(static_cast<size_t>(width) * height, 0);
		return backend.Readback(0, 0, (uint32_t)width, (uint32_t)height, out.data());
	}

	// Starts the frame's target (Vulkan needs a successful render pass to set
	// curColorImage) without clearing it: a zero-flag Clear is a no-op clear.
	bool ProbeTarget(IRenderBackend& backend)
	{
		return backend.Clear(0, 0, 1.0f, 0);
	}

	bool CaptureDefault(void* target, render::Image& out, std::string& error)
	{
#if defined(OPENMT2_RENDERER_VK)
		return static_cast<render::OffscreenVK*>(target)->Capture(&out, &error);
#else
		return static_cast<render::OffscreenGL*>(target)->Capture(&out, &error);
#endif
	}

} // namespace

int main()
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(OPENMT2_RENDERER_VK)
	render::OffscreenVK target;
	const char* rendererTag = "VK";
	const bool vk = true;
#elif defined(OPENMT2_RENDERER_GLES)
	render::OffscreenGL target;
	const char* rendererTag = "GLES";
	const bool vk = false;
#else
	render::OffscreenGL target;
	const char* rendererTag = "GL";
	const bool vk = false;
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
		return 1;
	}
	Renderer renderer;
	LPDIRECT3DDEVICE9 d3d = renderer.Device();
	IRenderBackend& backend = Platform_GetRenderBackend();
	TEST_ASSERT(d3d != nullptr);

	// Capture a known default-target content for the byte-unchanged checks.
	SetupState(renderer, kWidth, kHeight);
	d3d->SetRenderTarget(0, nullptr);
	STATEMANAGER.BeginScene();
	TEST_ASSERT(SUCCEEDED(d3d->Clear(0, nullptr, D3DCLEAR_TARGET, kBackground, 1.0f, 0)));
	{
		const std::vector<Vertex> marker = Quad(8.0f, 8.0f, 40.0f, 32.0f, -0.5f, kTargetB);
		d3d->SetFVF(kFvf);
		TEST_ASSERT(SUCCEEDED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, marker.data(),
											   (UINT)sizeof(Vertex))));
	}
	STATEMANAGER.EndScene();
	render::Image defaultBefore;
	TEST_ASSERT(CaptureDefault(&target, defaultBefore, error));

	// Reference target A (32x32 RT): clear to kTargetA, draw a marker.
	LPDIRECT3DTEXTURE9 rtA = nullptr;
	LPDIRECT3DSURFACE9 surfA = nullptr;
	TEST_ASSERT(SUCCEEDED(D3DXCreateTexture(d3d, 32, 32, 1, 0, D3DFMT_A8R8G8B8,
									D3DPOOL_DEFAULT, &rtA)) && rtA);
	TEST_ASSERT(SUCCEEDED(rtA->GetSurfaceLevel(0, &surfA)) && surfA);
	SetupState(renderer, 32, 32);
	STATEMANAGER.BeginScene();
	d3d->SetRenderTarget(0, surfA);
	TEST_ASSERT(SUCCEEDED(d3d->Clear(0, nullptr, D3DCLEAR_TARGET, kTargetA, 1.0f, 0)));
	{
		const std::vector<Vertex> q = Quad(4.0f, 4.0f, 20.0f, 20.0f, -0.5f, kDrawColor);
		d3d->SetFVF(kFvf);
		TEST_ASSERT(SUCCEEDED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(), (UINT)sizeof(Vertex))));
	}
	std::vector<uint32_t> baseline;
	TEST_ASSERT(ReadTarget(backend, 32, 32, baseline));
	const uint32_t baselineHash = HashPixels(baseline);
	std::printf("[info] %s rtA baseline hash=0x%08x\n", rendererTag, baselineHash);
	STATEMANAGER.EndScene();

	// 1. Intentional storage-less seam texture: documented no-op target.
	{
		STATEMANAGER.BeginScene();
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		const RenderHandle empty = backend.CreateTexture();
		backend.BindRenderTarget(empty);
		TEST_ASSERT_MSG(backend.Clear(D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0),
						"storage-less no-op target Clear must succeed untouched");
		const std::vector<Vertex> q = Quad(0.0f, 0.0f, 32.0f, 32.0f, -0.5f, 0xFF00FF00u);
		d3d->SetFVF(kFvf);
		TEST_ASSERT_MSG(SUCCEEDED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
													  (UINT)sizeof(Vertex))),
						"storage-less no-op target Draw must succeed untouched");
		// A refused upload to the bound storage-less target turns it
		// into a failed target; the no-op path must not keep succeeding.
		const RenderCaps caps = backend.Caps();
		const uint32_t tooBig = caps.maxTextureSize ? caps.maxTextureSize * 2 + 1 : 0;
		bool refused = false;
		if (tooBig > 0)
		{
			std::vector<uint8_t> data((size_t)tooBig * 4, 0x80);
			refused = !backend.UploadTextureLevel(empty, 0, D3DFMT_A8R8G8B8, tooBig, 1,
												  data.data(), data.size());
		}
		TEST_ASSERT_MSG(refused, "oversize upload to the bound storage-less target must be refused");
		TEST_ASSERT_MSG(!backend.Clear(D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0),
						"Clear after a refused upload on the bound storage-less target must fail");
		TEST_ASSERT_MSG(FAILED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
													(UINT)sizeof(Vertex))),
						"Draw after a refused upload on the bound storage-less target must fail");
		backend.Destroy(empty);
		d3d->SetRenderTarget(0, surfA);
		TEST_ASSERT(ProbeTarget(backend));
		std::vector<uint32_t> after;
		TEST_ASSERT(ReadTarget(backend, 32, 32, after));
		TEST_ASSERT_MSG(HashPixels(after) == baselineHash,
						"storage-less no-op target must not modify another target");
		std::printf("[info] %s storage_less noop kept target hash=0x%08x\n", rendererTag, HashPixels(after));
		STATEMANAGER.EndScene();
	}

	// 2. Failed allocation bound as a colour target: invalid target, fail
	// Clear/Draw and keep target A unchanged. The invalid colour state must
	// survive a compatible depth bind.
	{
		STATEMANAGER.BeginScene();
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		const RenderCaps caps = backend.Caps();
		const uint32_t tooBig = caps.maxTextureSize ? caps.maxTextureSize * 2 + 1 : 0;
		const RenderHandle failed = backend.CreateTexture();
		bool uploadOk = true;
		if (tooBig > 0)
		{
			std::vector<uint8_t> data((size_t)tooBig * 4, 0x80);
			uploadOk = backend.UploadTextureLevel(failed, 0, D3DFMT_A8R8G8B8, tooBig, 1,
												  data.data(), data.size());
		}
		TEST_ASSERT_MSG(!uploadOk, "oversize upload must be rejected");
		backend.BindRenderTarget(failed);
		TEST_ASSERT_MSG(!backend.Clear(D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0),
						"Clear on a failed-allocation target must fail");
		const std::vector<Vertex> q = Quad(0.0f, 0.0f, 32.0f, 32.0f, -0.5f, 0xFF00FF00u);
		d3d->SetFVF(kFvf);
		TEST_ASSERT_MSG(FAILED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
													(UINT)sizeof(Vertex))),
						"Draw on a failed-allocation target must fail");

		// A valid, size-compatible depth bind must not clear the
		// failed colour state (old colour attachment is still the valid one).
		const RenderHandle depthTex = backend.CreateDepthTexture(32, 32);
		TEST_ASSERT_MSG(depthTex.IsValid(), "valid depth texture must be created");
		backend.BindDepthTexture(depthTex);
		TEST_ASSERT_MSG(!backend.Clear(D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0),
						"Clear after a depth-texture bind on a failed colour target must fail");
		TEST_ASSERT_MSG(FAILED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
													(UINT)sizeof(Vertex))),
						"Draw after a depth-texture bind on a failed colour target must fail");
		const RenderHandle depthStencil = backend.CreateDepthStencil(32, 32);
		TEST_ASSERT_MSG(depthStencil.IsValid(), "valid depth-stencil must be created");
		backend.BindDepthStencil(depthStencil);
		TEST_ASSERT_MSG(!backend.Clear(D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0),
						"Clear after a depth-stencil bind on a failed colour target must fail");
		TEST_ASSERT_MSG(FAILED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
													(UINT)sizeof(Vertex))),
						"Draw after a depth-stencil bind on a failed colour target must fail");
		backend.Destroy(depthStencil);
		backend.Destroy(depthTex);

		backend.Destroy(failed);
		d3d->SetRenderTarget(0, surfA);
		TEST_ASSERT(ProbeTarget(backend));
		std::vector<uint32_t> after;
		TEST_ASSERT(ReadTarget(backend, 32, 32, after));
		TEST_ASSERT_MSG(HashPixels(after) == baselineHash,
						"failed-allocation target must not modify another target");
		std::printf("[info] %s failed_allocation kept target hash=0x%08x\n", rendererTag, HashPixels(after));

		// The default target must be byte-unchanged as well.
		d3d->SetRenderTarget(0, nullptr);
		SetupState(renderer, kWidth, kHeight);
		TEST_ASSERT(ProbeTarget(backend));
		render::Image defaultAfter;
		TEST_ASSERT(CaptureDefault(&target, defaultAfter, error));
		TEST_ASSERT_MSG(defaultAfter.rgba == defaultBefore.rgba,
						"failed colour target with depth bind must not change the default target");
		std::printf("[info] %s failed_allocation depth_bind default untouched\n", rendererTag);
		d3d->SetRenderTarget(0, surfA);
		STATEMANAGER.EndScene();
	}

	// 2b. A bound colour texture whose later upload is refused must become an
	// invalid target even though its previous image still exists.
	{
		STATEMANAGER.BeginScene();
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		const RenderHandle live = backend.CreateTexture();
		std::vector<uint8_t> px((size_t)32 * 32 * 4, 0x40);
		TEST_ASSERT(backend.UploadTextureLevel(live, 0, D3DFMT_A8R8G8B8, 32, 32, px.data(), px.size()));
		TEST_ASSERT(backend.FinalizeTexture(live, 0));
		backend.BindRenderTarget(live);
		TEST_ASSERT_MSG(backend.Clear(D3DCLEAR_TARGET, 0xFF404040u, 1.0f, 0),
						"valid live texture target must clear");
		std::vector<uint32_t> liveBefore;
		TEST_ASSERT(ReadTarget(backend, 32, 32, liveBefore));
		const uint32_t liveHash = HashPixels(liveBefore);
		const RenderCaps caps = backend.Caps();
		const uint32_t tooBig = caps.maxTextureSize ? caps.maxTextureSize * 2 + 1 : 0;
		bool refused = false;
		if (tooBig > 0)
		{
			std::vector<uint8_t> data((size_t)tooBig * 4, 0x80);
			refused = !backend.UploadTextureLevel(live, 0, D3DFMT_A8R8G8B8, tooBig, 1,
												  data.data(), data.size());
		}
		TEST_ASSERT_MSG(refused, "later oversize upload must be refused");
		// An accepted retry upload on the still-bound colour target
		// must not clear the latched colour failure; only an explicit
		// successful colour rebind does. Same uniform 0xFF404040 bytes as
		// the current target content, so the pixel control stays valid.
		std::vector<uint8_t> retry((size_t)32 * 32 * 4);
		for (size_t i = 0; i < retry.size(); i += 4)
		{
			retry[i + 0] = 0x40;
			retry[i + 1] = 0x40;
			retry[i + 2] = 0x40;
			retry[i + 3] = 0xFF;
		}
		TEST_ASSERT_MSG(backend.UploadTextureLevel(live, 0, D3DFMT_A8R8G8B8, 32, 32,
												   retry.data(), retry.size()),
						"valid retry upload on the bound colour target must succeed");
		TEST_ASSERT_MSG(!backend.Clear(D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0),
						"Clear after a refused upload and accepted retry must still fail");
		const std::vector<Vertex> q = Quad(0.0f, 0.0f, 32.0f, 32.0f, -0.5f, 0xFF00FF00u);
		d3d->SetFVF(kFvf);
		TEST_ASSERT_MSG(FAILED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
													(UINT)sizeof(Vertex))),
						"Draw after a refused upload on the bound colour target must fail");
		std::vector<uint32_t> liveAfter;
		TEST_ASSERT(ReadTarget(backend, 32, 32, liveAfter));
		TEST_ASSERT_MSG(HashPixels(liveAfter) == liveHash,
						"refused upload on the bound colour target must not change its pixels");
		std::printf("[info] %s refused_late_upload kept target hash=0x%08x\n", rendererTag, liveHash);
		// Explicit successful colour rebind on the same texture clears the
		// latched failure and restores rendering.
		backend.BindRenderTarget(live);
		TEST_ASSERT_MSG(backend.Clear(D3DCLEAR_TARGET, kTargetA, 1.0f, 0),
						"explicit successful colour rebind must restore the target");
		{
			std::vector<uint32_t> rebound;
			TEST_ASSERT(ReadTarget(backend, 32, 32, rebound));
			TEST_ASSERT_MSG(rebound[0] == kTargetA,
							"rebound colour target must receive the clear");
		}
		backend.Destroy(live);
		d3d->SetRenderTarget(0, surfA);
		TEST_ASSERT(ProbeTarget(backend));
		std::vector<uint32_t> after;
		TEST_ASSERT(ReadTarget(backend, 32, 32, after));
		TEST_ASSERT_MSG(HashPixels(after) == baselineHash,
						"refused-upload target must not modify another target");
		STATEMANAGER.EndScene();
	}

	// 3a. Mip-chain colour target: VK rejects it (documented exception);
	// GL/GLES accept it (level 0 attachment).
	{
		STATEMANAGER.BeginScene();
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		LPDIRECT3DTEXTURE9 mip = nullptr;
		LPDIRECT3DSURFACE9 surfMip = nullptr;
		TEST_ASSERT(SUCCEEDED(D3DXCreateTexture(d3d, 16, 16, 2, 0, D3DFMT_A8R8G8B8,
												D3DPOOL_DEFAULT, &mip)) && mip);
		{
			// Force both mip levels into the backend (lazy upload of level 1).
			D3DLOCKED_RECT locked = {};
			TEST_ASSERT(SUCCEEDED(mip->LockRect(1, &locked, nullptr, 0)));
			std::memset(locked.pBits, 0x40, (size_t)locked.Pitch * 8);
			mip->UnlockRect(1);
		}
		TEST_ASSERT(SUCCEEDED(mip->GetSurfaceLevel(0, &surfMip)) && surfMip);
		d3d->SetRenderTarget(0, surfMip);
		SetupState(renderer, 16, 16);
		const HRESULT clearHr = d3d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0);
		std::printf("[info] %s mip_target clear=0x%08x\n", rendererTag, (unsigned)clearHr);
		TEST_ASSERT_MSG(vk ? FAILED(clearHr) : SUCCEEDED(clearHr),
						"VK rejects a mip-chained colour target; GL/GLES accept level 0");
		if (!vk)
		{
			// GL/GLES accepted the target: its level 0 now holds the clear colour.
			std::vector<uint32_t> mipPx;
			TEST_ASSERT(ReadTarget(backend, 16, 16, mipPx));
			TEST_ASSERT(mipPx[0] == 0xFFFF00FFu);
		}
		surfMip->Release();
		mip->Release();
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		std::vector<uint32_t> after;
		TEST_ASSERT(ReadTarget(backend, 32, 32, after));
		TEST_ASSERT_MSG(HashPixels(after) == baselineHash,
						"mip-chain target must not modify another target");
		std::printf("[info] %s mip_target kept target hash=0x%08x\n", rendererTag, HashPixels(after));
		STATEMANAGER.EndScene();
	}

	// 3b. Colour/depth size mismatch: invalid target on every backend.
	{
		STATEMANAGER.BeginScene();
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		const RenderHandle color = backend.CreateTexture();
		std::vector<uint8_t> px((size_t)32 * 32 * 4, 0x20);
		TEST_ASSERT(backend.UploadTextureLevel(color, 0, D3DFMT_A8R8G8B8, 32, 32,
											   px.data(), px.size()));
		TEST_ASSERT(backend.FinalizeTexture(color, 0));
		const RenderHandle depth = backend.CreateDepthTexture(16, 16);
		TEST_ASSERT(depth.IsValid());
		backend.BindRenderTarget(color);
		backend.BindDepthTexture(depth);
		TEST_ASSERT_MSG(!backend.Clear(D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFFFF00FFu, 1.0f, 0),
						"Clear on a colour/depth size mismatch must fail");
		const std::vector<Vertex> q = Quad(0.0f, 0.0f, 32.0f, 32.0f, -0.5f, 0xFF00FF00u);
		d3d->SetFVF(kFvf);
		TEST_ASSERT_MSG(FAILED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
													(UINT)sizeof(Vertex))),
						"Draw on a colour/depth size mismatch must fail");
		backend.Destroy(depth);
		backend.Destroy(color);
		d3d->SetRenderTarget(0, surfA);
		std::vector<uint32_t> after;
		TEST_ASSERT(ReadTarget(backend, 32, 32, after));
		TEST_ASSERT_MSG(HashPixels(after) == baselineHash,
						"size-mismatch target must not modify another target");
		std::printf("[info] %s depth_mismatch kept target hash=0x%08x\n", rendererTag, HashPixels(after));
		STATEMANAGER.EndScene();
	}

	// 4. D3D façade failed bind: a recognised RT texture whose lazy upload
	// failed must not bind the default target; Clear/Draw return E_FAIL and
	// the default target stays untouched.
	{
		SetupState(renderer, kWidth, kHeight);
		d3d->SetRenderTarget(0, nullptr);
		// Establish a known default target content first.
		STATEMANAGER.BeginScene();
		TEST_ASSERT(SUCCEEDED(d3d->Clear(0, nullptr, D3DCLEAR_TARGET, kBackground, 1.0f, 0)));
		{
			const std::vector<Vertex> marker = Quad(8.0f, 8.0f, 40.0f, 32.0f, -0.5f, kTargetB);
			d3d->SetFVF(kFvf);
			TEST_ASSERT(SUCCEEDED(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, marker.data(),
													  (UINT)sizeof(Vertex))));
		}
		STATEMANAGER.EndScene();
		render::Image beforeImg;
		TEST_ASSERT(CaptureDefault(&target, beforeImg, error));

		STATEMANAGER.BeginScene();
		const RenderCaps caps = backend.Caps();
		const uint32_t tooBig = caps.maxTextureSize ? caps.maxTextureSize * 2 + 1 : 0;
		LPDIRECT3DTEXTURE9 huge = nullptr;
		LPDIRECT3DSURFACE9 surfHuge = nullptr;
		HRESULT createHr = E_FAIL;
		if (tooBig > 0)
			createHr = D3DXCreateTexture(d3d, tooBig, 1, 1, 0, D3DFMT_A8R8G8B8,
										 D3DPOOL_DEFAULT, &huge);
		TEST_ASSERT_MSG(SUCCEEDED(createHr) && huge != nullptr, "oversize RT texture must be created");
		{
			D3DLOCKED_RECT locked = {};
			TEST_ASSERT_MSG(SUCCEEDED(huge->LockRect(0, &locked, nullptr, 0)), "LockRect must succeed");
			const HRESULT unlockHr = huge->UnlockRect(0);
			TEST_ASSERT_MSG(unlockHr == E_FAIL, "lazy upload of the oversize RT must fail");
		}
		TEST_ASSERT(SUCCEEDED(huge->GetSurfaceLevel(0, &surfHuge)) && surfHuge);
		TEST_ASSERT(SUCCEEDED(d3d->SetRenderTarget(0, surfHuge)));
		TEST_ASSERT_MSG(d3d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0) == E_FAIL,
						"Clear after a failed target bind must return E_FAIL");
		const std::vector<Vertex> q = Quad(0.0f, 0.0f, (float)kWidth, (float)kHeight, -0.5f, 0xFF00FF00u);
		d3d->SetFVF(kFvf);
		TEST_ASSERT_MSG(d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q.data(),
											 (UINT)sizeof(Vertex)) == E_FAIL,
						"Draw after a failed target bind must return E_FAIL");
		// Restore the default target; the frame must still hold its content.
		d3d->SetRenderTarget(0, nullptr);
		STATEMANAGER.EndScene();
		render::Image afterImg;
		TEST_ASSERT(CaptureDefault(&target, afterImg, error));
		TEST_ASSERT_MSG(afterImg.rgba == beforeImg.rgba,
						"failed target bind must not change the default target");
		std::printf("[info] %s failed_bind default target untouched\n", rendererTag);
		surfHuge->Release();
		huge->Release();
	}

	// 5. Explicit successful colour rebind restores the target after a failed
	// colour bind plus valid depth bind (witness).
	{
		STATEMANAGER.BeginScene();
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		const RenderCaps caps = backend.Caps();
		const uint32_t tooBig = caps.maxTextureSize ? caps.maxTextureSize * 2 + 1 : 0;
		const RenderHandle failed = backend.CreateTexture();
		bool uploadOk = true;
		if (tooBig > 0)
		{
			std::vector<uint8_t> data((size_t)tooBig * 4, 0x80);
			uploadOk = backend.UploadTextureLevel(failed, 0, D3DFMT_A8R8G8B8, tooBig, 1,
												  data.data(), data.size());
		}
		TEST_ASSERT_MSG(!uploadOk, "oversize upload must be rejected");
		backend.BindRenderTarget(failed);
		const RenderHandle depth = backend.CreateDepthTexture(32, 32);
		TEST_ASSERT(depth.IsValid());
		backend.BindDepthTexture(depth);
		TEST_ASSERT_MSG(!backend.Clear(D3DCLEAR_TARGET, 0xFFFF00FFu, 1.0f, 0),
						"Clear after failed colour bind + depth bind must fail");
		backend.Destroy(depth);
		backend.Destroy(failed);
		d3d->SetRenderTarget(0, surfA);
		SetupState(renderer, 32, 32);
		TEST_ASSERT_MSG(backend.Clear(D3DCLEAR_TARGET, kTargetA, 1.0f, 0),
						"Clear after a valid colour rebind must succeed");
		std::vector<uint32_t> restored;
		TEST_ASSERT(ReadTarget(backend, 32, 32, restored));
		TEST_ASSERT_MSG(restored[0] == kTargetA,
						"valid colour rebind must clear the rebound target");
		std::printf("[info] %s rebind_restore pixel=0x%08x hash=0x%08x\n", rendererTag,
					restored[0], HashPixels(restored));
		STATEMANAGER.EndScene();
	}

	surfA->Release();
	rtA->Release();
	device.Destroy();
	target.Destroy();
	TEST_PASS("target states split: no-op vs failed allocation vs failed bind, contents pinned");
	return 0;
}
