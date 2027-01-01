// ============================================================================
// test_render_capacity.cpp - per-frame ring capacity
// ============================================================================
// Record-only capacity test: creates the real device behind the D3D9 façade,
// issues 10,000 DrawPrimitiveUP calls (one quad each) in a single frame and
// asserts every HRESULT is S_OK.
//
// On Vulkan a frame with 10,000 draws needs more than the initial 8192
// uniform slots, so the uniform/vertex rings have to grow (the code before ring growth
// printed "[VK] uniform buffer exhausted" and silently dropped draws). The
// backend log is captured and asserted: the growth line must be present and
// no exhaustion line may appear.
//
// The frame is deliberately never submitted (no Clear/Draw readback and no
// Present): the lavapipe software ICD used by this harness hangs inside
// vkQueueWaitIdle above ~126 draws in a single command buffer (measured 125 OK
// / 127 hang, also with the earlier backend), which is a driver limit, not a
// seam behaviour. The GPU-side result of a dense frame is covered by the
// many_draws golden scene at a driver-safe draw count.

#include <Neoeter/Render/StdAfx.h>
#include <Neoeter/Platform/RenderBackend.h>
#include <Neoeter/Render/GrpDevice.h>

#if defined(OPENMT2_RENDERER_VK)
#include <support/OffscreenVK.h>
#else
#include <support/OffscreenGL.h>
#endif
#include <support/TestAssert.h>

#include <cstdio>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <unistd.h>

namespace
{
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
} // namespace

int main()
{
#if defined(OPENMT2_RENDERER_VK)
	render::OffscreenVK target;
#else
	render::OffscreenGL target;
#endif
	std::string error;
	if (!target.Create(160, 120, &error))
	{
		std::fprintf(stderr, "[FAIL] cannot create the offscreen target: %s\n", error.c_str());
		return 1;
	}

	CGraphicDevice device;
	device.InitBackBufferCount(1);
	const int createResult = device.Create(reinterpret_cast<PlatformWindow>(1), 160, 120, true, 32, 0);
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
	{
		D3DVIEWPORT9 viewport = {0, 0, 160, 120, 0.0f, 1.0f};
		TEST_ASSERT(d3d->SetViewport(&viewport) == S_OK);
	}

	// Capture whatever the backend logs during the draw loop.
	int pipeFds[2];
	if (pipe(pipeFds) != 0)
	{
		std::fprintf(stderr, "[FAIL] cannot create the log pipe\n");
		device.Destroy();
		target.Destroy();
		return 1;
	}
	std::fflush(stderr);
	const int savedStderr = dup(2);
	dup2(pipeFds[1], 2);

	const uint32_t kDraws = 10000;
	d3d->SetFVF(kFvf);
	int failures = 0;
	for (uint32_t i = 0; i < kDraws; ++i)
	{
		const float x = (float)(i % 160);
		const float y = (float)((i / 160) % 120);
		const Vertex quad[6] = {
			{x, y, -0.5f, 0xFFFFFFFFu, 0.0f, 0.0f},
			{x + 8.0f, y, -0.5f, 0xFFFFFFFFu, 1.0f, 0.0f},
			{x + 8.0f, y + 8.0f, -0.5f, 0xFFFFFFFFu, 1.0f, 1.0f},
			{x, y, -0.5f, 0xFFFFFFFFu, 0.0f, 0.0f},
			{x + 8.0f, y + 8.0f, -0.5f, 0xFFFFFFFFu, 1.0f, 1.0f},
			{x, y + 8.0f, -0.5f, 0xFFFFFFFFu, 0.0f, 1.0f},
		};
		if (d3d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, quad, sizeof(Vertex)) != S_OK)
			++failures;
	}

	std::fflush(stderr);
	dup2(savedStderr, 2);
	close(pipeFds[1]);
	std::string log;
	char buffer[4096];
	ssize_t count = 0;
	while ((count = read(pipeFds[0], buffer, sizeof(buffer))) > 0)
		log.append(buffer, (size_t)count);
	close(pipeFds[0]);
	close(savedStderr);

	std::printf("[info] capacity: %u draws recorded in one frame, failures=%d\n", kDraws, failures);
	if (!log.empty())
	{
		std::printf("[info] capacity: backend log:\n%s", log.c_str());
		if (log.back() != '\n')
			std::printf("\n");
	}

	TEST_SECTION("capacity: every draw of the 10,000-draw frame returns S_OK");
	TEST_ASSERT_MSG(failures == 0, "all 10,000 draws must succeed");
	TEST_SECTION("capacity: no ring-exhaustion drop in the backend log");
	TEST_ASSERT(log.find("exhausted") == std::string::npos);
#if defined(OPENMT2_RENDERER_VK)
	TEST_SECTION("capacity: the Vulkan uniform ring grew past 8192 slots");
	TEST_ASSERT(log.find("uniform ring grown") != std::string::npos);
#endif

	device.Destroy();
	target.Destroy();
	TEST_PASS("a 10,000-draw frame records without dropping draws");
	return 0;
}
