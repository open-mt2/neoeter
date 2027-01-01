// ============================================================================
// test_vulkan_present.cpp - swapchain presentation test (Vulkan backend)
// ============================================================================
// Creates an SDL window, attaches a VkSurfaceKHR to the Vulkan backend,
// renders frames through the D3D9 facade into the swapchain and presents them.
// The readback frame is checked against the drawn geometry.
//
// Modes:
//   (default)      hidden 160x120 window: 3 frames + readback check (headless
//                  ctest runs use this).
//   --visible      visible 320x260 window: the same frames plus a hold so an
//                  external screenshot can capture the presented image.
//   --resize       resize the window mid-run and verify the swapchain is
//                  recreated at the new extent (readback at the new size).
//   --hold N       keep presenting N seconds after the checks (default 0).
//
// Skips (exit 77, ctest SKIP_RETURN_CODE) when no surface can be created.

#include <Neoeter/Render/StdAfx.h>
#include <Neoeter/Render/GrpDevice.h>
#include <Neoeter/Render/StateManager.h>
#include <Neoeter/Platform/RenderBackend.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <new>
#include <thread>
#include <vector>

// Allocator-denial fault hook: a bounded window with a
// failing global operator new for calls made from this executable's own code
// (the backend and test are statically linked). Allocations inside loaded
// shared libraries (Vulkan loader/layers/driver) are left alone so the denial
// targets the handoff/drain path rather than library bookkeeping. If that path
// allocates, std::bad_alloc is thrown (and crosses the noexcept destructor as
// std::terminate); the witness also counts the attempts.
// The toggle and the counter are thread-local (D8-N1): the denial window is
// scoped to the thread that arms it, so a concurrent worker thread's own
// allocations are never refused or counted.
static thread_local bool g_denyHostAlloc = false;
static thread_local unsigned g_deniedAllocAttempts = 0;

static bool OwnImageCaller(const void* pc)
{
	Dl_info caller{};
	Dl_info self{};
	if (!dladdr(pc, &caller) || !dladdr(reinterpret_cast<const void*>(&OwnImageCaller), &self))
		return false;
	return caller.dli_fbase != nullptr && caller.dli_fbase == self.dli_fbase;
}

void* operator new(std::size_t size)
{
	if (g_denyHostAlloc && OwnImageCaller(__builtin_return_address(0)))
	{
		++g_deniedAllocAttempts;
		throw std::bad_alloc();
	}
	void* p = std::malloc(size ? size : 1);
	if (!p) throw std::bad_alloc();
	return p;
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

#if defined(OPENMT2_RENDERER_VK)
#include "../../platform/base/backends/vk/VulkanRenderBackend.h"
#endif

namespace
{

	struct Options
	{
			bool visible = false;
			bool resize = false;
			int holdSeconds = 0;
			bool skip = false;
			const char* fault = nullptr;
			bool validationProbe = false;
	};

	constexpr uint32_t kBackground = 0xFF101820;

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

			void DrawQuad(float left, float top, float right, float bottom, uint32_t color)
			{
				std::vector<Vertex> vertices = {
					{left, top, -0.5f, color, 0.0f, 0.0f},
					{right, top, -0.5f, color, 1.0f, 0.0f},
					{right, bottom, -0.5f, color, 1.0f, 1.0f},
					{left, top, -0.5f, color, 0.0f, 0.0f},
					{right, bottom, -0.5f, color, 1.0f, 1.0f},
					{left, bottom, -0.5f, color, 0.0f, 1.0f},
				};
				Device()->SetFVF(kFvf);
				STATEMANAGER.DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, vertices.data(),
											 static_cast<uint32_t>(sizeof(Vertex)));
			}
			HRESULT DrawQuadChecked(float left, float top, float right, float bottom, uint32_t color)
			{
				std::vector<Vertex> vertices = {
					{left, top, -0.5f, color, 0.0f, 0.0f},
					{right, top, -0.5f, color, 1.0f, 0.0f},
					{right, bottom, -0.5f, color, 1.0f, 1.0f},
					{left, top, -0.5f, color, 0.0f, 0.0f},
					{right, bottom, -0.5f, color, 1.0f, 1.0f},
					{left, bottom, -0.5f, color, 0.0f, 1.0f},
				};
				Device()->SetFVF(kFvf);
				return static_cast<HRESULT>(STATEMANAGER.DrawPrimitiveUP(
					D3DPT_TRIANGLELIST, 2, vertices.data(), static_cast<uint32_t>(sizeof(Vertex))));
			}
	};

	void ResetState(Renderer& renderer, int width, int height)
	{
		STATEMANAGER.SetDefaultState();
		STATEMANAGER.SetRenderState(D3DRS_ZENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		STATEMANAGER.SetRenderState(D3DRS_FOGENABLE, FALSE);
		STATEMANAGER.SetRenderState(D3DRS_LIGHTING, FALSE);
		STATEMANAGER.SetTexture(0, nullptr);
		D3DVIEWPORT9 viewport = {0, 0, (DWORD)width, (DWORD)height, 0.0f, 1.0f};
		renderer.Device()->SetViewport(&viewport);
		renderer.SetOrtho2D(static_cast<float>(width), static_cast<float>(height), 1.0f);
		D3DXMATRIX identity;
		D3DXMatrixIdentity(&identity);
		STATEMANAGER.SetTransform(D3DTS_WORLD, &identity);
		STATEMANAGER.SetTransform(D3DTS_VIEW, &identity);
	}

	// A small multi-colour scene so the presented image is unmistakable.
	void DrawScene(Renderer& renderer, IRenderBackend& backend, int width, int height)
	{
		ResetState(renderer, width, height);
		STATEMANAGER.BeginScene();
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 1.0f, 0);
		const float w = static_cast<float>(width);
		const float h = static_cast<float>(height);
		renderer.DrawQuad(w * 0.10f, h * 0.10f, w * 0.45f, h * 0.45f, D3DCOLOR_ARGB(255, 220, 60, 60));
		renderer.DrawQuad(w * 0.55f, h * 0.10f, w * 0.90f, h * 0.45f, D3DCOLOR_ARGB(255, 60, 200, 90));
		renderer.DrawQuad(w * 0.10f, h * 0.55f, w * 0.90f, h * 0.90f, D3DCOLOR_ARGB(255, 60, 120, 220));
		STATEMANAGER.EndScene();
		(void)backend;
	}

	void Hold(IRenderBackend& backend, Renderer& renderer, int width, int height, int seconds)
	{
		if (seconds <= 0)
			return;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		while (std::chrono::steady_clock::now() < deadline)
		{
			DrawScene(renderer, backend, width, height);
			backend.Present();
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			SDL_PumpEvents();
		}
	}

} // namespace

int main(int argc, char** argv)
{
	Options options;
	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--visible") == 0)
			options.visible = true;
		else if (std::strcmp(argv[i], "--resize") == 0)
			options.resize = true;
		else if (std::strcmp(argv[i], "--hold") == 0 && i + 1 < argc)
			options.holdSeconds = std::atoi(argv[++i]);
		else if (std::strcmp(argv[i], "--fault") == 0 && i + 1 < argc)
			options.fault = argv[++i];
		else if (std::strcmp(argv[i], "--validation-probe") == 0)
			options.validationProbe = true;
	}
	if (options.fault && std::strcmp(options.fault, "onetime_wait") != 0 &&
		std::strcmp(options.fault, "upload_wait") != 0 &&
		std::strcmp(options.fault, "upload_wait_lost") != 0 &&
		std::strcmp(options.fault, "upload_wait_unproven") != 0 &&
		std::strcmp(options.fault, "finalize_wait") != 0)
		setenv("OPENMT2_VK_FAULT", options.fault, 1);

	if (SDL_Init(SDL_INIT_VIDEO) != 0)
	{
		std::printf("[SKIP] SDL_Init failed: %s\n", SDL_GetError());
		return 77;
	}

	int width = options.visible || options.resize ? 320 : 160;
	int height = options.visible || options.resize ? 260 : 120;

	SDL_Window* window = SDL_CreateWindow("Oter - Vulkan swapchain test", SDL_WINDOWPOS_CENTERED,
										  SDL_WINDOWPOS_CENTERED, width, height,
										  SDL_WINDOW_VULKAN | (options.visible || options.resize ? SDL_WINDOW_SHOWN : SDL_WINDOW_HIDDEN));
	if (!window)
	{
		std::printf("[SKIP] SDL_CreateWindow failed: %s\n", SDL_GetError());
		SDL_Quit();
		return 77;
	}
	if (options.resize)
		SDL_SetWindowResizable(window, SDL_TRUE);
	SDL_RaiseWindow(window);

	IRenderBackend& backend = Platform_GetRenderBackend();
	unsigned int extensionCount = 0;
	SDL_Vulkan_GetInstanceExtensions(window, &extensionCount, nullptr);
	std::vector<const char*> extensions(extensionCount);
	SDL_Vulkan_GetInstanceExtensions(window, &extensionCount, extensions.data());
	VkInstance instance = reinterpret_cast<VkInstance>(
		backend.GetNativeInstance(extensions.data(), extensionCount));
	if (!instance)
	{
		std::printf("[FAIL] backend returned no VkInstance\n");
		return 1;
	}
	VkSurfaceKHR surface = VK_NULL_HANDLE;
	if (SDL_Vulkan_CreateSurface(window, instance, &surface) != SDL_TRUE)
	{
		std::printf("[SKIP] SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
		return 77;
	}
	if (!backend.AttachSurface(reinterpret_cast<void*>(surface), width, height))
	{
		std::printf("[FAIL] AttachSurface failed\n");
		return 1;
	}
	if (options.validationProbe)
	{
		// Purpose-built validation message: destroying a surface that a
		// live swapchain still uses must make the validation layer report a
		// VUID through the backend's debug-utils callback. The process still
		// exits 0, so run_validation.sh can only fail if message delivery works.
		vkDestroySurfaceKHR(instance, surface, nullptr);
		std::printf("[info] validation probe: destroyed the in-use surface\n");
		std::fflush(stdout);
		return 0;
	}

	CGraphicDevice device;
	device.InitBackBufferCount(1);
	if (device.Create(reinterpret_cast<PlatformWindow>(window), width, height, true, 32, 0) !=
		CGraphicDevice::CREATE_OK)
	{
		std::printf("[FAIL] CGraphicDevice::Create failed\n");
		return 1;
	}

	Renderer renderer;
	const uint32_t quadColor = D3DCOLOR_ARGB(255, 220, 60, 60);
	if (options.fault)
	{
		// Fault-injection witnesses: every failure path must either recover
		// the acquired image/semaphore or latch the frame state, and every
		// later submission must be blocked until teardown.
		const char* fault = options.fault;
		size_t witnessQuarantine = 0;
		uint64_t witnessRetiredBefore = 0;
		auto drawFrame = [&](int w, int h) -> bool
		{
			ResetState(renderer, w, h);
			if (!STATEMANAGER.BeginScene()) return false;
			if (FAILED(renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
												kBackground, 1.0f, 0)))
				return false;
			if (FAILED(renderer.DrawQuadChecked(w * 0.10f, h * 0.10f, w * 0.45f, h * 0.45f, quadColor)))
				return false;
			STATEMANAGER.EndScene();
			return true;
		};
		auto verifyFramePixels = [&](int w, int h) -> bool
		{
			std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
			if (!backend.Readback(0, 0, static_cast<uint32_t>(w), static_cast<uint32_t>(h), pixels.data()))
				return false;
			// Quad is top-left; readback rows are bottom-up (screen 27% -> row 73%).
			const uint32_t centre = pixels[static_cast<size_t>(h * 73 / 100) * w + w * 27 / 100];
			const uint32_t corner = pixels[0];
			if (((centre >> 16) & 0xFF) != 220 || ((corner >> 16) & 0xFF) != 0x10)
			{
				std::printf("[dbg] verify pixels centre=0x%08x corner=0x%08x\n", centre, corner);
				return false;
			}
			return true;
		};
		auto blockAll = [&]() -> bool
		{
			// A latched failure blocks every further submission.
			if (SUCCEEDED(renderer.Device()->BeginScene())) return false;
			if (backend.Present()) return false;
			return true;
		};
		if (!std::strcmp(fault, "drain_wait"))
		{
			// Device creation left a recorded frame without Present: this
			// BeginFrame drains it and hits the injected wait failure.
			if (SUCCEEDED(renderer.Device()->BeginScene()) || !blockAll())
			{
				std::printf("[FAIL] drain_wait: failure not latched\n");
				return 1;
			}
			std::printf("[PASS] drain wait failure latched (further frames blocked)\n");
		}
		else if (!std::strcmp(fault, "present_wait"))
		{
			// Create a deferred pending-destroy entry inside the recorded
			// frame, then fail the present wait: the failed wait must prevent
			// pending resources from being destroyed.
			RenderHandle pendingTex = backend.CreateTexture();
			std::vector<uint8_t> px(4 * 4 * 4, 0x40);
			if (!backend.UploadTextureLevel(pendingTex, 0, D3DFMT_A8R8G8B8, 4, 4, px.data(), px.size()) ||
				!backend.FinalizeTexture(pendingTex, 0))
			{
				std::printf("[FAIL] present_wait: could not prepare a pending-forward resource\n");
				return 1;
			}
			if (!drawFrame(width, height))
			{
				std::printf("[FAIL] present_wait: first frame Clear/Draw failed\n");
				return 1;
			}
			backend.Destroy(pendingTex);
			const size_t pendingBefore = static_cast<eterbase::vk::VulkanRenderBackend&>(backend)
											 .PendingDestroyPendingCount();
			const uint64_t flushedBefore = static_cast<eterbase::vk::VulkanRenderBackend&>(backend)
											   .PendingDestroyFlushedCount();
			if (pendingBefore == 0)
			{
				std::printf("[FAIL] present_wait: no pending-destroy work to observe\n");
				return 1;
			}
			if (backend.Present())
			{
				std::printf("[FAIL] present_wait: Present did not fail\n");
				return 1;
			}
			const auto& vkBackend = static_cast<eterbase::vk::VulkanRenderBackend&>(backend);
			if (vkBackend.PendingDestroyFlushedCount() != flushedBefore ||
				vkBackend.PendingDestroyPendingCount() < pendingBefore)
			{
				std::printf("[FAIL] present_wait: failed wait destroyed pending resources "
							"(flushed %llu -> %llu, pending %zu -> %zu)\n",
							(unsigned long long)flushedBefore,
							(unsigned long long)vkBackend.PendingDestroyFlushedCount(),
							pendingBefore, vkBackend.PendingDestroyPendingCount());
				return 1;
			}
			if (!blockAll())
			{
				std::printf("[FAIL] present_wait: failure not latched\n");
				return 1;
			}
			std::printf("[PASS] present wait failure latched and kept %zu pending-destroy items\n",
						pendingBefore);
		}
		else if (!std::strcmp(fault, "acquire_out_of_date"))
		{
			if (!drawFrame(width, height))
			{
				std::printf("[FAIL] acquire_out_of_date: first BeginScene did not recover\n");
				return 1;
			}
			if (!verifyFramePixels(width, height))
			{
				std::printf("[FAIL] acquire_out_of_date: recovered frame pixels wrong\n");
				return 1;
			}
			if (!backend.Present())
			{
				std::printf("[FAIL] acquire_out_of_date: present after recovery failed\n");
				return 1;
			}
			if (!drawFrame(width, height) || !backend.Present())
			{
				std::printf("[FAIL] acquire_out_of_date: second frame failed\n");
				return 1;
			}
			std::printf("[PASS] OUT_OF_DATE acquire recreated the swapchain and rendered\n");
		}
		else if (!std::strcmp(fault, "acquire_fail"))
		{
			if (SUCCEEDED(renderer.Device()->BeginScene()) || !blockAll())
			{
				std::printf("[FAIL] acquire_fail: failure not latched\n");
				return 1;
			}
			std::printf("[PASS] acquire failure latched (further frames blocked)\n");
		}
		else if (!std::strcmp(fault, "acquire_real_fail"))
		{
			// The seam fails the result of the real vkAcquireNextImageKHR call
			// (not the pre-call hook): it must latch and block reuse.
			if (SUCCEEDED(renderer.Device()->BeginScene()) || !blockAll())
			{
				std::printf("[FAIL] acquire_real_fail: real acquire error not latched\n");
				return 1;
			}
			std::printf("[PASS] real acquire error latched (further frames blocked)\n");
		}
		else if (!std::strcmp(fault, "acquire_retry_fail"))
		{
			// OUT_OF_DATE recreate followed by a failed real reacquire must
			// go through the same classifier and latch.
			if (SUCCEEDED(renderer.Device()->BeginScene()) || !blockAll())
			{
				std::printf("[FAIL] acquire_retry_fail: reacquire error not latched\n");
				return 1;
			}
			std::printf("[PASS] OUT_OF_DATE retry failure latched (further frames blocked)\n");
		}
		else if (!std::strcmp(fault, "record_fail"))
		{
			// Post-acquire recording failure: the acquired image/semaphore is
			// recovered and the next frame succeeds through a fresh swapchain.
			if (SUCCEEDED(renderer.Device()->BeginScene()))
			{
				std::printf("[FAIL] record_fail: first BeginScene did not fail\n");
				return 1;
			}
			if (!drawFrame(width, height))
			{
				std::printf("[FAIL] record_fail: frame after recovery failed\n");
				return 1;
			}
			if (!verifyFramePixels(width, height) || !backend.Present())
			{
				std::printf("[FAIL] record_fail: recovered pixels or present wrong\n");
				return 1;
			}
			std::printf("[PASS] post-acquire record failure recovered the image and semaphore\n");
		}
		else if (!std::strcmp(fault, "recreate_fail"))
		{
			if (!drawFrame(width, height) || !backend.Present())
			{
				std::printf("[FAIL] recreate_fail: initial frame failed\n");
				return 1;
			}
			SDL_SetWindowResizable(window, SDL_TRUE);
			SDL_SetWindowSize(window, width + 80, height + 60);
			for (int i = 0; i < 50; ++i)
			{
				SDL_Event event;
				while (SDL_PollEvent(&event)) {}
				SDL_Delay(10);
			}
			if (SUCCEEDED(renderer.Device()->BeginScene()) || !blockAll())
			{
				std::printf("[FAIL] recreate_fail: failure not latched\n");
				return 1;
			}
			std::printf("[PASS] swapchain recreate failure latched (further frames blocked)\n");
		}
		else if (!std::strcmp(fault, "onetime_wait"))
		{
			// Present after Readback submits a one-time layout transition: a
			// failed wait must latch and leave the command buffer in flight
			// instead of freeing it.
			if (!drawFrame(width, height))
			{
				std::printf("[FAIL] onetime_wait: frame draw failed\n");
				return 1;
			}
			std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
			if (!backend.Readback(0, 0, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
								  pixels.data()))
			{
				std::printf("[FAIL] onetime_wait: readback failed\n");
				return 1;
			}
			auto& vkBackend = static_cast<eterbase::vk::VulkanRenderBackend&>(backend);
			const uint64_t leakedBefore = vkBackend.OneTimeBuffersLeakedCount();
			const uint64_t freedBefore = vkBackend.OneTimeBuffersFreedCount();
			setenv("OPENMT2_VK_FAULT", "onetime_wait", 1);
			if (backend.Present())
			{
				std::printf("[FAIL] onetime_wait: Present did not fail\n");
				return 1;
			}
			if (vkBackend.OneTimeBuffersLeakedCount() != leakedBefore + 1 ||
				vkBackend.OneTimeBuffersFreedCount() != freedBefore)
			{
				std::printf("[FAIL] onetime_wait: one-time command buffer was freed "
							"(leaked %llu -> %llu, freed %llu -> %llu)\n",
							(unsigned long long)leakedBefore,
							(unsigned long long)vkBackend.OneTimeBuffersLeakedCount(),
							(unsigned long long)freedBefore,
							(unsigned long long)vkBackend.OneTimeBuffersFreedCount());
				return 1;
			}
			if (!blockAll())
			{
				std::printf("[FAIL] onetime_wait: failure not latched\n");
				return 1;
			}
			std::printf("[PASS] one-time wait failure latched and kept the command buffer in flight\n");
		}
		else if (!std::strcmp(fault, "upload_wait") || !std::strcmp(fault, "upload_wait_lost") ||
				 !std::strcmp(fault, "upload_wait_unproven") || !std::strcmp(fault, "finalize_wait"))
		{
			// Bounded after-upload wait fault: the failed upload
			// destination stays quarantined, every retry/finalize is rejected
			// before touching staging or submitting, and a later proven wait
			// drains the quarantine (normal and device-lost teardown); on an
			// unproven teardown the owner and tuple stay retained across the
			// reset until a proven wait on the same device drains them.
			auto& vkBackend = static_cast<eterbase::vk::VulkanRenderBackend&>(backend);
			std::vector<uint8_t> px(4 * 4 * 4, 0x60);
			RenderHandle tex = backend.CreateTexture();
			bool prepared = true;
			if (!std::strcmp(fault, "finalize_wait"))
			{
				// Level 0 without the fault so FinalizeTexture's mip-chain
				// rebuild performs the faulted upload into its fresh destination.
				prepared = backend.UploadTextureLevel(tex, 0, D3DFMT_A8R8G8B8, 4, 4,
													  px.data(), px.size());
			}
			if (!prepared)
			{
				std::printf("[FAIL] %s: could not prepare the texture\n", fault);
				return 1;
			}
			const size_t quarantineBefore = vkBackend.QuarantinePendingCount();
			const uint64_t retiredBefore = eterbase::vk::VulkanRenderBackend::QuarantineRetiredCount();
			const uint64_t writesBefore = vkBackend.UploadStagingWriteCount();
			const uint64_t reallocsBefore = vkBackend.UploadStagingReallocCount();
			const uint64_t submitsBefore = vkBackend.OneTimeSubmitCount();
			const uint64_t leakedBefore = vkBackend.OneTimeBuffersLeakedCount();
			const uint64_t freedBefore = vkBackend.OneTimeBuffersFreedCount();
			setenv("OPENMT2_VK_FAULT", "upload_wait", 1);
			bool faulted;
			if (!std::strcmp(fault, "finalize_wait"))
				faulted = backend.FinalizeTexture(tex, 2);
			else
				faulted = backend.UploadTextureLevel(tex, 0, D3DFMT_A8R8G8B8, 4, 4,
													 px.data(), px.size());
			const uintptr_t stagingAfterFault = vkBackend.UploadStagingBufferHandle();
			const uint64_t writesAfterFault = vkBackend.UploadStagingWriteCount();
			const uint64_t reallocsAfterFault = vkBackend.UploadStagingReallocCount();
			const uint64_t submitsAfterFault = vkBackend.OneTimeSubmitCount();
			const size_t quarantineAfterFault = vkBackend.QuarantinePendingCount();
			if (faulted)
			{
				std::printf("[FAIL] %s: upload/finalize did not fail under the wait fault\n", fault);
				return 1;
			}
			if (quarantineAfterFault != quarantineBefore + 1)
			{
				std::printf("[FAIL] %s: failed destination not quarantined (pending %zu -> %zu)\n",
							fault, quarantineBefore, quarantineAfterFault);
				return 1;
			}
			if (writesAfterFault != writesBefore + 1 || submitsAfterFault != submitsBefore + 1 ||
				stagingAfterFault == 0 ||
				vkBackend.OneTimeBuffersLeakedCount() != leakedBefore + 1 ||
				vkBackend.OneTimeBuffersFreedCount() != freedBefore)
			{
				std::printf("[FAIL] %s: faulted submission accounting wrong (writes %llu -> %llu, "
							"submits %llu -> %llu, leaked %llu -> %llu, freed %llu -> %llu)\n",
							fault, (unsigned long long)writesBefore, (unsigned long long)writesAfterFault,
							(unsigned long long)submitsBefore, (unsigned long long)submitsAfterFault,
							(unsigned long long)leakedBefore,
							(unsigned long long)vkBackend.OneTimeBuffersLeakedCount(),
							(unsigned long long)freedBefore,
							(unsigned long long)vkBackend.OneTimeBuffersFreedCount());
				return 1;
			}
			unsetenv("OPENMT2_VK_FAULT");
			// Retries while the terminal state is latched must be rejected
			// before writing/freeing staging, creating a destination or
			// submitting anything.
			RenderHandle tex2 = backend.CreateTexture();
			std::vector<uint8_t> big((size_t)1024 * 1024 * 4, 0x22);
			const bool retrySmall = backend.UploadTextureLevel(tex, 0, D3DFMT_A8R8G8B8, 4, 4,
															   px.data(), px.size());
			const bool retryBig = backend.UploadTextureLevel(tex2, 0, D3DFMT_A8R8G8B8, 1024, 1024,
															 big.data(), big.size());
			const bool retryFinalize = backend.FinalizeTexture(tex, 2);
			if (retrySmall || retryBig || retryFinalize)
			{
				std::printf("[FAIL] %s: upload/finalize accepted while the terminal latch is set "
							"(small=%d big=%d finalize=%d)\n",
							fault, (int)retrySmall, (int)retryBig, (int)retryFinalize);
				return 1;
			}
			if (vkBackend.UploadStagingBufferHandle() != stagingAfterFault ||
				vkBackend.UploadStagingWriteCount() != writesAfterFault ||
				vkBackend.UploadStagingReallocCount() != reallocsAfterFault ||
				vkBackend.OneTimeSubmitCount() != submitsAfterFault ||
				vkBackend.OneTimeBuffersLeakedCount() != leakedBefore + 1 ||
				vkBackend.OneTimeBuffersFreedCount() != freedBefore ||
				vkBackend.QuarantinePendingCount() != quarantineAfterFault)
			{
				std::printf("[FAIL] %s: rejected retry changed staging/quarantine/submission state "
							"(staging %llx -> %llx, writes %llu -> %llu, reallocs %llu -> %llu, "
							"submits %llu -> %llu, pending %zu -> %zu)\n",
							fault, (unsigned long long)stagingAfterFault,
							(unsigned long long)vkBackend.UploadStagingBufferHandle(),
							(unsigned long long)writesAfterFault,
							(unsigned long long)vkBackend.UploadStagingWriteCount(),
							(unsigned long long)reallocsAfterFault,
							(unsigned long long)vkBackend.UploadStagingReallocCount(),
							(unsigned long long)submitsAfterFault,
							(unsigned long long)vkBackend.OneTimeSubmitCount(),
							quarantineAfterFault, vkBackend.QuarantinePendingCount());
				return 1;
			}
			witnessQuarantine = quarantineAfterFault;
			witnessRetiredBefore = retiredBefore;
			if (!std::strcmp(fault, "upload_wait_lost"))
				setenv("OPENMT2_VK_FAULT", "destroy_idle_lost", 1);
			else if (!std::strcmp(fault, "upload_wait_unproven"))
				setenv("OPENMT2_VK_FAULT", "destroy_idle_fail", 1);
			std::printf("[info] %s: quarantine=%zu, retries rejected, staging unchanged\n",
						fault, witnessQuarantine);
		}
		else if (!std::strcmp(fault, "destroy_idle_fail") ||
				 !std::strcmp(fault, "destroy_idle_lost"))
		{
			// Teardown with queued pending-destroy work: the idle wait result
			// decides whether resources may be retired.
			RenderHandle pendingTex = backend.CreateTexture();
			std::vector<uint8_t> px(4 * 4 * 4, 0x40);
			if (!backend.UploadTextureLevel(pendingTex, 0, D3DFMT_A8R8G8B8, 4, 4, px.data(), px.size()) ||
				!backend.FinalizeTexture(pendingTex, 0))
			{
				std::printf("[FAIL] %s: could not prepare a pending-forward resource\n", fault);
				return 1;
			}
			if (!drawFrame(width, height))
			{
				std::printf("[FAIL] %s: frame draw failed\n", fault);
				return 1;
			}
			backend.Destroy(pendingTex);
			const auto& vkBackend = static_cast<eterbase::vk::VulkanRenderBackend&>(backend);
			const size_t pendingAtTeardown = vkBackend.PendingDestroyPendingCount();
			if (pendingAtTeardown == 0)
			{
				std::printf("[FAIL] %s: no pending-destroy work at teardown\n", fault);
				return 1;
			}
			std::printf("[info] %s: %zu pending-destroy items at teardown\n", fault, pendingAtTeardown);
		}
		else
		{
			std::printf("[FAIL] unknown fault %s\n", fault);
			return 1;
		}
		device.Destroy();
		SDL_DestroyWindow(window);
		// Deny host allocations across the unproven-teardown handoff
		// into the retained registry. The handoff must not allocate (it links
		// the live owner into an intrusive list); any attempt fails the test,
		// and in the old vector handoff the bad_alloc terminates the process.
		const bool handoffDenial = !std::strcmp(options.fault, "upload_wait_unproven");
		if (handoffDenial)
		{
			g_deniedAllocAttempts = 0;
			g_denyHostAlloc = true;
		}
		Platform_ResetRenderBackend();
		if (handoffDenial)
		{
			g_denyHostAlloc = false;
			if (g_deniedAllocAttempts != 0)
			{
				std::printf("[FAIL] upload_wait_unproven: registry handoff attempted %u allocation(s)\n",
							g_deniedAllocAttempts);
				return 1;
			}
		}
		if (!std::strcmp(options.fault, "upload_wait_unproven"))
		{
			using eterbase::vk::VulkanRenderBackend;
			// Post-reset ownership witness: the unproven owner must
			// survive Platform_ResetRenderBackend() in the retained
			// quarantine registry with the failed tuple still live.
			if (VulkanRenderBackend::RetainedQuarantineOwnerCount() != 1 ||
				VulkanRenderBackend::RetainedQuarantinePendingCount() < witnessQuarantine ||
				VulkanRenderBackend::RetainedQuarantineDevice() == 0 ||
				VulkanRenderBackend::RetainedQuarantineImage() == 0 ||
				VulkanRenderBackend::QuarantineRetiredCount() != witnessRetiredBefore)
			{
				std::printf("[FAIL] upload_wait_unproven: retained owner missing after reset "
							"(owners=%zu pending=%zu device=%llx image=%llx retired=%llu)\n",
							VulkanRenderBackend::RetainedQuarantineOwnerCount(),
							VulkanRenderBackend::RetainedQuarantinePendingCount(),
							(unsigned long long)VulkanRenderBackend::RetainedQuarantineDevice(),
							(unsigned long long)VulkanRenderBackend::RetainedQuarantineImage(),
							(unsigned long long)VulkanRenderBackend::QuarantineRetiredCount());
				return 1;
			}
			const uintptr_t heldDevice = VulkanRenderBackend::RetainedQuarantineDevice();
			const uintptr_t heldImage = VulkanRenderBackend::RetainedQuarantineImage();
			const uint64_t retiredAtReset = VulkanRenderBackend::QuarantineRetiredCount();
			// A wait that is still unproven must keep the owner and tuple intact.
			setenv("OPENMT2_VK_FAULT", "destroy_idle_fail", 1);
			// The failed drain retry must also stay allocation-free and
			// leave the same owner, device and image in place.
			g_deniedAllocAttempts = 0;
			g_denyHostAlloc = true;
			const size_t drainedUnproven = VulkanRenderBackend::DrainRetainedQuarantine();
			g_denyHostAlloc = false;
			if (g_deniedAllocAttempts != 0)
			{
				std::printf("[FAIL] upload_wait_unproven: unproven drain attempted %u allocation(s)\n",
							g_deniedAllocAttempts);
				return 1;
			}
			if (drainedUnproven != 0 ||
				VulkanRenderBackend::RetainedQuarantineOwnerCount() != 1 ||
				VulkanRenderBackend::RetainedQuarantinePendingCount() < witnessQuarantine ||
				VulkanRenderBackend::RetainedQuarantineDevice() != heldDevice ||
				VulkanRenderBackend::RetainedQuarantineImage() != heldImage ||
				VulkanRenderBackend::QuarantineRetiredCount() != retiredAtReset)
			{
				std::printf("[FAIL] upload_wait_unproven: unproven drain changed the retained owner "
							"(drained=%zu owners=%zu device=%llx->%llx image=%llx->%llx retired=%llu->%llu)\n",
							drainedUnproven, VulkanRenderBackend::RetainedQuarantineOwnerCount(),
							(unsigned long long)heldDevice,
							(unsigned long long)VulkanRenderBackend::RetainedQuarantineDevice(),
							(unsigned long long)heldImage,
							(unsigned long long)VulkanRenderBackend::RetainedQuarantineImage(),
							(unsigned long long)retiredAtReset,
							(unsigned long long)VulkanRenderBackend::QuarantineRetiredCount());
				return 1;
			}
			// A later proven wait on the same device retires the tuple once.
			unsetenv("OPENMT2_VK_FAULT");
			const size_t drained = VulkanRenderBackend::DrainRetainedQuarantine();
			if (drained != 1 ||
				VulkanRenderBackend::RetainedQuarantineOwnerCount() != 0 ||
				VulkanRenderBackend::RetainedQuarantinePendingCount() != 0 ||
				VulkanRenderBackend::RetainedQuarantineDevice() != 0 ||
				VulkanRenderBackend::RetainedQuarantineImage() != 0 ||
				VulkanRenderBackend::QuarantineRetiredCount() < retiredAtReset + witnessQuarantine ||
				VulkanRenderBackend::TeardownNormalCount() != 1 ||
				VulkanRenderBackend::TeardownPendingItemsRemaining() != 0)
			{
				std::printf("[FAIL] upload_wait_unproven: proven drain did not retire the retained "
							"quarantine (drained=%zu owners=%zu pending=%zu retired=%llu->%llu normal=%llu)\n",
							drained, VulkanRenderBackend::RetainedQuarantineOwnerCount(),
							VulkanRenderBackend::RetainedQuarantinePendingCount(),
							(unsigned long long)retiredAtReset,
							(unsigned long long)VulkanRenderBackend::QuarantineRetiredCount(),
							(unsigned long long)VulkanRenderBackend::TeardownNormalCount());
				return 1;
			}
			std::printf("[info] upload_wait_unproven: retained owner=%llx image=%llx "
					"drained unproven=%zu proven=%zu handoff_denied_alloc=0\n",
					(unsigned long long)heldDevice, (unsigned long long)heldImage,
					drainedUnproven, drained);
		}
		SDL_Quit();
		if (!std::strcmp(options.fault, "destroy_idle_fail"))
		{
			if (eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 1 ||
				eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() == 0)
			{
				std::printf("[FAIL] destroy_idle_fail: unproven teardown retired resources "
							"(unproven=%llu normal=%llu lost=%llu pending=%zu)\n",
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownNormalCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount(),
							eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining());
				return 1;
			}
			std::printf("[PASS] unproven idle wait retired nothing (%zu pending kept)\n",
						eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining());
		}
		else if (!std::strcmp(options.fault, "destroy_idle_lost"))
		{
			if (eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 1 ||
				eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() != 0)
			{
				std::printf("[FAIL] destroy_idle_lost: device-lost teardown counters wrong "
							"(lost=%llu unproven=%llu normal=%llu pending=%zu)\n",
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownNormalCount(),
							eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining());
				return 1;
			}
			std::printf("[PASS] device-lost teardown completed and retired resources\n");
		}
		else if (!std::strcmp(options.fault, "onetime_wait"))
		{
			if (eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 1 ||
				eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() != 0)
			{
				std::printf("[FAIL] onetime_wait: teardown after queue idle was not normal\n");
				return 1;
			}
		}
		else if (!std::strcmp(options.fault, "upload_wait"))
		{
			if (eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 1 ||
				eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() != 0 ||
				eterbase::vk::VulkanRenderBackend::QuarantineRetiredCount() <
					witnessRetiredBefore + witnessQuarantine)
			{
				std::printf("[FAIL] upload_wait: normal teardown did not drain the quarantine "
							"(normal=%llu unproven=%llu lost=%llu pending=%zu retired %llu -> %llu, "
							"quarantine=%zu)\n",
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownNormalCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount(),
							eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining(),
							(unsigned long long)witnessRetiredBefore,
							(unsigned long long)eterbase::vk::VulkanRenderBackend::QuarantineRetiredCount(),
							witnessQuarantine);
				return 1;
			}
			// Restart semantics: after the drain and reset, a fresh backend
			// instance must render through upload/finalize and tear down clean.
			IRenderBackend& restarted = Platform_GetRenderBackend();
			RenderHandle rt = restarted.CreateTexture();
			std::vector<uint8_t> rpx(4 * 4 * 4, 0x33);
			const bool restartedOk =
				restarted.UploadTextureLevel(rt, 0, D3DFMT_A8R8G8B8, 4, 4, rpx.data(), rpx.size()) &&
				restarted.FinalizeTexture(rt, 0);
			restarted.Destroy(rt);
			Platform_ResetRenderBackend();
			if (!restartedOk ||
				eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 2 ||
				eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() != 0)
			{
				std::printf("[FAIL] upload_wait: restart after quarantine drain failed "
							"(upload=%d normal=%llu pending=%zu)\n",
							(int)restartedOk,
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownNormalCount(),
							eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining());
				return 1;
			}
			std::printf("[PASS] upload wait fault quarantined the destination, rejected retries "
						"without touching staging, and a successful wait drained the quarantine "
						"(%zu items); restart clean\n", witnessQuarantine);
		}
		else if (!std::strcmp(options.fault, "upload_wait_lost"))
		{
			if (eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 1 ||
				eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() != 0 ||
				eterbase::vk::VulkanRenderBackend::QuarantineRetiredCount() <
					witnessRetiredBefore + witnessQuarantine)
			{
				std::printf("[FAIL] upload_wait_lost: device-lost teardown did not drain the quarantine "
							"(lost=%llu unproven=%llu normal=%llu pending=%zu retired %llu -> %llu, "
							"quarantine=%zu)\n",
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownNormalCount(),
							eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining(),
							(unsigned long long)witnessRetiredBefore,
							(unsigned long long)eterbase::vk::VulkanRenderBackend::QuarantineRetiredCount(),
							witnessQuarantine);
				return 1;
			}
			std::printf("[PASS] device-lost teardown drained the upload quarantine (%zu items)\n",
						witnessQuarantine);
		}
		else if (!std::strcmp(options.fault, "upload_wait_unproven"))
		{
			using eterbase::vk::VulkanRenderBackend;
			// Fresh backend after the retained owner was drained and
			// destroyed: upload/finalize must work and teardown clean.
			IRenderBackend& restarted = Platform_GetRenderBackend();
			RenderHandle rt = restarted.CreateTexture();
			std::vector<uint8_t> rpx(4 * 4 * 4, 0x44);
			const bool restartedOk =
				restarted.UploadTextureLevel(rt, 0, D3DFMT_A8R8G8B8, 4, 4, rpx.data(), rpx.size()) &&
				restarted.FinalizeTexture(rt, 0);
			restarted.Destroy(rt);
			Platform_ResetRenderBackend();
			if (!restartedOk ||
				VulkanRenderBackend::TeardownUnprovenCount() != 1 ||
				VulkanRenderBackend::TeardownNormalCount() != 2 ||
				VulkanRenderBackend::TeardownDeviceLossCount() != 0 ||
				VulkanRenderBackend::TeardownPendingItemsRemaining() != 0 ||
				VulkanRenderBackend::RetainedQuarantineOwnerCount() != 0 ||
				VulkanRenderBackend::RetainedQuarantinePendingCount() != 0 ||
				VulkanRenderBackend::RetainedQuarantineDevice() != 0 ||
				VulkanRenderBackend::RetainedQuarantineImage() != 0 ||
				VulkanRenderBackend::QuarantineRetiredCount() < witnessRetiredBefore + witnessQuarantine)
			{
				std::printf("[FAIL] upload_wait_unproven: restart or retained-owner accounting wrong "
							"(upload=%d unproven=%llu normal=%llu lost=%llu pending=%zu owners=%zu "
							"retired=%llu quarantine=%zu)\n",
							(int)restartedOk,
							(unsigned long long)VulkanRenderBackend::TeardownUnprovenCount(),
							(unsigned long long)VulkanRenderBackend::TeardownNormalCount(),
							(unsigned long long)VulkanRenderBackend::TeardownDeviceLossCount(),
							VulkanRenderBackend::TeardownPendingItemsRemaining(),
							VulkanRenderBackend::RetainedQuarantineOwnerCount(),
							(unsigned long long)VulkanRenderBackend::QuarantineRetiredCount(),
							witnessQuarantine);
				return 1;
			}
			std::printf("[PASS] unproven teardown retained the upload quarantine across reset, "
					"a proven wait retired %zu item(s), restart clean\n", witnessQuarantine);
		}
		else if (!std::strcmp(options.fault, "finalize_wait"))
		{
			if (eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 1 ||
				eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 0 ||
				eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() != 0 ||
				eterbase::vk::VulkanRenderBackend::QuarantineRetiredCount() <
					witnessRetiredBefore + witnessQuarantine)
			{
				std::printf("[FAIL] finalize_wait: normal teardown did not drain the mip quarantine "
							"(normal=%llu unproven=%llu lost=%llu pending=%zu retired %llu -> %llu, "
							"quarantine=%zu)\n",
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownNormalCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount(),
							(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount(),
							eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining(),
							(unsigned long long)witnessRetiredBefore,
							(unsigned long long)eterbase::vk::VulkanRenderBackend::QuarantineRetiredCount(),
							witnessQuarantine);
				return 1;
			}
			std::printf("[PASS] finalize wait fault quarantined the mip destination, rejected "
						"retries, and normal teardown drained it (%zu items)\n", witnessQuarantine);
		}
		return 0;
	}
	// Every Present() result is checked: a failed submit/present/wait must fail
	// the test instead of being discarded.
	auto presentFrame = [&](const char* what) -> bool
	{
		if (!backend.Present())
		{
			std::printf("[FAIL] Present() failed: %s\n", what);
			return false;
		}
		return true;
	};

	// Frame 1: render and present (no readback).
	ResetState(renderer, width, height);
	STATEMANAGER.BeginScene();
	renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 1.0f, 0);
	renderer.DrawQuad(width * 0.10f, height * 0.10f, width * 0.45f, height * 0.45f, quadColor);
	STATEMANAGER.EndScene();
	if (!presentFrame("frame 1"))
		return 1;

	if (options.resize)
	{
		// Resize mid-run: the swapchain must be recreated at the new extent and
		// rendering must continue into the new images.
		const int newWidth = 240;
		const int newHeight = 180;
		SDL_SetWindowSize(window, newWidth, newHeight);
		bool resized = false;
		for (int i = 0; i < 200 && !resized; ++i)
		{
			SDL_Event event;
			while (SDL_PollEvent(&event))
			{
				if (event.type == SDL_WINDOWEVENT &&
					(event.window.event == SDL_WINDOWEVENT_RESIZED || event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED))
					resized = true;
			}
			if (!resized)
				SDL_Delay(10);
		}
		int actualWidth = 0;
		int actualHeight = 0;
		SDL_GetWindowSize(window, &actualWidth, &actualHeight);
		std::printf("[info] resize requested %dx%d, window reports %dx%d (event %s)\n", newWidth, newHeight,
					actualWidth, actualHeight, resized ? "seen" : "timeout");
		if (!resized || actualWidth != newWidth || actualHeight != newHeight)
		{
			std::printf("[FAIL] resize did not reach the requested extent (%dx%d)\n",
						actualWidth, actualHeight);
			return 1;
		}
		width = actualWidth;
		height = actualHeight;

		DrawScene(renderer, backend, width, height);
		std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
		if (!backend.Readback(0, 0, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
							  pixels.data()))
		{
			std::printf("[FAIL] Readback after resize failed\n");
			return 1;
		}
		if (!presentFrame("resize"))
			return 1;
		const uint32_t corner = pixels[0];
		// Sample inside the blue band of DrawScene (the bottom third, screen
		// y=72%). Readback rows are bottom-up, so that is buffer row 28%.
		const uint32_t sample = pixels[static_cast<size_t>(height * 28 / 100) * width + width / 2];
		if (((corner >> 16) & 0xFF) != 0x10 || ((sample >> 16) & 0xFF) != 60)
		{
			std::printf("[FAIL] resize pixels: sample=0x%08x corner=0x%08x\n", sample, corner);
			return 1;
		}
		std::printf("[PASS] swapchain recreated at %dx%d, frame rendered and presented\n", width, height);
	}
	else
	{
		// Frame 2: render, read the swapchain image back, then present.
		// The quad is relative to the window so the check holds at any size.
		const float qw = static_cast<float>(width);
		const float qh = static_cast<float>(height);
		ResetState(renderer, width, height);
		STATEMANAGER.BeginScene();
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 1.0f, 0);
		renderer.DrawQuad(qw * 0.10f, qh * 0.10f, qw * 0.45f, qh * 0.45f, quadColor);
		STATEMANAGER.EndScene();

		std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
		if (!backend.Readback(0, 0, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
							  pixels.data()))
		{
			std::printf("[FAIL] Readback from the swapchain image failed\n");
			return 1;
		}
		if (!presentFrame("frame 2"))
			return 1;

		// Readback rows are bottom-up: screen (27%, 27%) is buffer row 73%.
		const uint32_t centre = pixels[static_cast<size_t>(height * 73 / 100) * width + width * 27 / 100];
		const uint32_t corner = pixels[0];
		const uint32_t centreRed = (centre >> 16) & 0xFF;
		const uint32_t cornerRed = (corner >> 16) & 0xFF;
		if (centreRed != 220 || cornerRed != 0x10)
		{
			std::printf("[FAIL] unexpected pixels: centre=0x%08x corner=0x%08x\n", centre, corner);
			return 1;
		}

		// Frame 3: present again without readback (two presents in a row).
		ResetState(renderer, width, height);
		STATEMANAGER.BeginScene();
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 1.0f, 0);
		renderer.DrawQuad(60.0f, 40.0f, 100.0f, 80.0f, D3DCOLOR_ARGB(255, 60, 200, 90));
		STATEMANAGER.EndScene();
		if (!presentFrame("frame 3"))
			return 1;

		// Frame 4: asymmetric offset viewport on the presented
		// target. The viewport rect is bottom-referenced like GL, so
		// D3DVIEWPORT9 y=10 height=40 fills buffer rows 10..49 in the bottom-up
		// readback, the same contract as the headless offscreen target.
		ResetState(renderer, width, height);
		STATEMANAGER.BeginScene();
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 1.0f, 0);
		D3DVIEWPORT9 offsetViewport = {0, 10, (DWORD)width, 40, 0.0f, 1.0f};
		renderer.Device()->SetViewport(&offsetViewport);
		renderer.DrawQuad(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height),
						  D3DCOLOR_ARGB(255, 210, 90, 150));
		STATEMANAGER.EndScene();
		std::vector<uint32_t> vpPixels(static_cast<size_t>(width) * height);
		if (!backend.Readback(0, 0, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
							  vpPixels.data()))
		{
			std::printf("[FAIL] Readback for the offset viewport failed\n");
			return 1;
		}
		if (!presentFrame("frame 4"))
			return 1;
		const uint32_t inside = vpPixels[static_cast<size_t>(height > 30 ? 30 : height / 2) * width + width / 2];
		const uint32_t below = vpPixels[static_cast<size_t>(height > 5 ? 5 : 0) * width + width / 2];
		const uint32_t above = vpPixels[static_cast<size_t>(height > 60 ? 60 : height - 1) * width + width / 2];
		if (((inside >> 16) & 0xFF) != 210 || ((below >> 16) & 0xFF) != 0x10 ||
			((above >> 16) & 0xFF) != 0x10)
		{
			std::printf("[FAIL] offset viewport pixels: inside=0x%08x below=0x%08x above=0x%08x\n",
						inside, below, above);
			return 1;
		}
		renderer.Device()->SetViewport(nullptr);

		// Frame 5: same-layout render pass reopen. Draw into the
		// swapchain, switch the colour target to a render-target texture and
		// back to the default target, then draw again. The swapchain pass is
		// reopened with LOAD on the same layout: the earlier quad must survive
		// (the dependency and same-layout barrier order the load after the
		// previous pass writes).
		ResetState(renderer, width, height);
		STATEMANAGER.BeginScene();
		renderer.Device()->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, kBackground, 1.0f, 0);
		renderer.DrawQuad(width * 0.10f, height * 0.10f, width * 0.45f, height * 0.45f, quadColor);
		LPDIRECT3DTEXTURE9 rtTexture = nullptr;
		LPDIRECT3DSURFACE9 rtSurface = nullptr;
		if (SUCCEEDED(renderer.Device()->CreateTexture(32, 32, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
													  D3DPOOL_DEFAULT, &rtTexture, nullptr)) &&
			rtTexture && SUCCEEDED(rtTexture->GetSurfaceLevel(0, &rtSurface)) && rtSurface)
		{
			renderer.Device()->SetRenderTarget(0, rtSurface);
			renderer.DrawQuad(0.0f, 0.0f, 32.0f, 32.0f, D3DCOLOR_ARGB(255, 40, 60, 220));
			renderer.Device()->SetRenderTarget(0, nullptr);
			D3DVIEWPORT9 defaultViewport = {0, 0, (DWORD)width, (DWORD)height, 0.0f, 1.0f};
			renderer.Device()->SetViewport(&defaultViewport);
			renderer.DrawQuad(width * 0.55f, height * 0.55f, width * 0.90f, height * 0.90f,
							  D3DCOLOR_ARGB(255, 60, 200, 90));
			rtSurface->Release();
			rtTexture->Release();
		}
		else
		{
			std::printf("[FAIL] could not create the render target texture\n");
			return 1;
		}
		STATEMANAGER.EndScene();
		std::vector<uint32_t> reopenPixels(static_cast<size_t>(width) * height);
		if (!backend.Readback(0, 0, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
							  reopenPixels.data()))
		{
			std::printf("[FAIL] Readback after the render target switch failed\n");
			return 1;
		}
		{
			// First quad (top-left, screen 27%,27% -> buffer row 73%) and second
			// quad (bottom-right, screen 72%,72% -> buffer row 28%).
			const uint32_t first = reopenPixels[static_cast<size_t>(height * 73 / 100) * width + width * 27 / 100];
			const uint32_t second = reopenPixels[static_cast<size_t>(height * 28 / 100) * width + width * 72 / 100];
			const uint32_t corner = reopenPixels[0];
			std::printf("[info] reopen first=0x%08x second=0x%08x corner=0x%08x\n", first, second, corner);
			if (((first >> 16) & 0xFF) != 220 || ((second >> 8) & 0xFF) != 200 ||
				((second >> 16) & 0xFF) != 60 || ((corner >> 16) & 0xFF) != 0x10)
			{
				std::printf("[FAIL] same-layout reopen lost the earlier pass (first=0x%08x second=0x%08x)\n",
							first, second);
				return 1;
			}
		}
		if (!presentFrame("frame 5 (same-layout reopen)"))
			return 1;

		std::printf("[PASS] presented 5 frames through the Vulkan swapchain (centre=0x%08x)\n", centre);
	}

	if (options.holdSeconds > 0 || options.visible)
	{
		const int hold = options.holdSeconds > 0 ? options.holdSeconds : 3;
		DrawScene(renderer, backend, width, height);
		backend.Present();
		std::printf("[info] holding the visible window for %d s\n", hold);
		Hold(backend, renderer, width, height, hold);
	}

	device.Destroy();
	SDL_DestroyWindow(window);
	Platform_ResetRenderBackend();
	SDL_Quit();
	if (eterbase::vk::VulkanRenderBackend::TeardownNormalCount() != 1 ||
		eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount() != 0 ||
		eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount() != 0 ||
		eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining() != 0)
	{
		std::printf("[FAIL] normal teardown counters: normal=%llu unproven=%llu lost=%llu pending=%zu\n",
					(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownNormalCount(),
					(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownUnprovenCount(),
					(unsigned long long)eterbase::vk::VulkanRenderBackend::TeardownDeviceLossCount(),
					eterbase::vk::VulkanRenderBackend::TeardownPendingItemsRemaining());
		return 1;
	}
	return 0;
}
