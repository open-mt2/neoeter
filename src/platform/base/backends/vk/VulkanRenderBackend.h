#pragma once

// Vulkan backend (experimental).
//
// Implements the same IRenderBackend seam as the desktop GL and GLES backends.
// The D3D9 compatibility façade above the seam is unchanged; the RenderState
// snapshot is translated into a Vulkan pipeline + one GLSL 450 shader pair
// (compiled to SPIR-V at build time) that emulates the fixed-function stage.
//
// Scope: the fixed-function subset the golden scenes exercise, rendered either
// to a backend-owned offscreen target (Readback()) or, when the window layer
// attaches a surface, to a swapchain presented in Present(). See
// docs/vulkan-backend.md for the results and the gap list.

#include <Neoeter/Platform/RenderBackend.h>

#include <cstddef>
#include <cstdint>

namespace eterbase
{
	namespace vk
	{

		class VulkanRenderBackend final : public IRenderBackend
		{
			public:
				VulkanRenderBackend();
				~VulkanRenderBackend() override;

				RenderCaps Caps() const override;

				RenderHandle CreateTexture() override;
				RenderHandle CreateDepthStencil(uint32_t width, uint32_t height) override;
				RenderHandle CreateDepthTexture(uint32_t width, uint32_t height) override;
				void Destroy(RenderHandle handle) override;

				bool UploadTextureLevel(RenderHandle texture, uint32_t level, uint32_t format,
										uint32_t width, uint32_t height, const void* data,
										size_t size) override;
				bool FinalizeTexture(RenderHandle texture, uint32_t maxLevel) override;
				uintptr_t GetNativeTexture(RenderHandle texture) override;

				void BindDefaultRenderTarget() override;
				void BindRenderTarget(RenderHandle colorTexture) override;
				void BindDepthStencil(RenderHandle depthStencil) override;
				void BindDepthTexture(RenderHandle depthTexture) override;
				bool PostProcessDepthOfField(RenderHandle colorTexture, RenderHandle depthTexture,
											 const DepthOfFieldParams& params,
											 uint32_t width, uint32_t height) override;
				void SetViewport(int32_t x, int32_t y, uint32_t width, uint32_t height) override;
				bool Clear(uint32_t flags, uint32_t color, float z, uint32_t stencil) override;

				bool BeginFrame() override;
				bool Present() override;

				// Presentation surface (optional). The window layer creates the native
				// surface (a VkSurfaceKHR for this backend) and hands it over; the
				// backend then renders into the swapchain and presents in Present().
				// `extensions` are the instance extensions the window system needs.
				void* GetNativeInstance(const char* const* extensions, uint32_t count) override;
				bool AttachSurface(void* nativeSurface, uint32_t width, uint32_t height) override;

				void BindStageTexture(uint32_t stage, RenderHandle texture) override;
				void ApplyState(const RenderState& state) override;
				bool Draw(const DrawCall& call) override;

				bool Readback(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
							  uint32_t* outArgb) override;

				// Test diagnostics: pending-destroy flush accounting.
				uint64_t PendingDestroyFlushedCount() const;
				size_t PendingDestroyPendingCount() const;
				// One-time submission lifetime counters.
				uint64_t OneTimeBuffersLeakedCount() const;
				uint64_t OneTimeBuffersFreedCount() const;
				// Upload/finalize terminal-latch and quarantine diagnostics.
				size_t QuarantinePendingCount() const;
				static uint64_t QuarantineRetiredCount();
				uint64_t UploadStagingWriteCount() const;
				uint64_t UploadStagingReallocCount() const;
				uintptr_t UploadStagingBufferHandle() const;
				uint64_t OneTimeSubmitCount() const;
				// Teardown classification counters, static so they remain
				// observable after Platform_ResetRenderBackend().
				static uint64_t TeardownNormalCount();
				static uint64_t TeardownDeviceLossCount();
				static uint64_t TeardownUnprovenCount();
				static size_t TeardownPendingItemsRemaining();

				// Retained-quarantine ownership: an unproven teardown
				// moves the backend owner (device, children and pending-destroy
				// tuples) into a process-lifetime registry instead of deleting
				// it, so a later proven wait can still drain it.
				static size_t RetainedQuarantineOwnerCount();
				static size_t RetainedQuarantinePendingCount();
				static uintptr_t RetainedQuarantineDevice();
				static uintptr_t RetainedQuarantineImage();
				static size_t DrainRetainedQuarantine();

			private:
				bool DrawOnce(const DrawCall& call, const RenderState& state, bool writeAlpha);

				struct Impl;
				Impl* m_impl = nullptr;
				// Zero-initialized head of the process-lifetime retained-quarantine
				// list. Owners link intrusively, so the handoff on the
				// unproven-teardown path performs no allocation and cannot throw.
				static Impl*& RetainedHead();
		};

	} // namespace vk
} // namespace eterbase
