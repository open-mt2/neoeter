#pragma once

// OpenGL backend.
//
// Everything in EterBase that touches an OpenGL symbol lives under
// src/backends/gl/. The class is a pass-through: it translates
// the D3D9 vocabulary of the snapshot into the fixed-function GL calls, in
// the same order.

#include <Neoeter/Platform/RenderBackend.h>

#include <vector>

namespace eterbase
{
	namespace gl
	{

		class GLRenderBackend final : public IRenderBackend
		{
			public:
				GLRenderBackend() = default;
				~GLRenderBackend() override;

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

				void BindStageTexture(uint32_t stage, RenderHandle texture) override;
				void ApplyState(const RenderState& state) override;
				bool Draw(const DrawCall& call) override;

				bool Readback(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
							  uint32_t* outArgb) override;

			private:
				enum class ResourceKind : uint32_t
				{
					Texture = 1,
					DepthStencil = 2,
					DepthTexture = 3
				};

				struct ResourceSlot
				{
						uint32_t glName = 0;
						uint32_t generation = 0;
						ResourceKind kind = ResourceKind::Texture;
						bool used = false;
						// A texture upload/allocation failed. Distinct from
						// a never-uploaded seam texture (glName 0, uploadFailed
						// false = documented no-op target): a failed allocation
						// bound as a colour target fails Clear/Draw.
						bool uploadFailed = false;
						uint32_t width = 0;
						uint32_t height = 0;
						};

				ResourceSlot* Lookup(RenderHandle handle, ResourceKind kind);
				void EnsureFramebuffer();
				void EnsureDefaultFramebuffer();
				void RefreshTargetValidity();
				bool EffectiveTargetFailed();
				// Records an upload/finalize result; a failure on the bound
				// colour texture latches the colour-invalid state at record
				// time, not only when a consumer polls uploadFailed.
				void NoteUploadResult(RenderHandle texture, ResourceSlot& slot, bool ok);
				void EnsureCaps() const;
				bool EnsureDepthOfFieldProgram();
				bool EnsureCombineProgram();
				void EnsureSamplerObjects();
				// Applies a snapshot and reports whether the state could be
				// established (false when the combine shader is required but
				// unavailable: the draw that would have used it fails instead of
				// silently skipping the D3DTOP combines).
				bool ApplyStateChecked(const RenderState& state);

				std::vector<ResourceSlot> m_resources;
				uint32_t m_framebuffer = 0;
				uint32_t m_defaultFramebuffer = 0;
				bool m_defaultCaptured = false;
				// A seam texture with no storage is bound as the colour target:
				// the framebuffer is incomplete by construction and draws/clears
				// against it are the documented no-op (not a GL failure), so
				// they skip the GL calls and report success.
				bool m_targetNoop = false;
				// Bound colour target is invalid (failed allocation): Clear and
				// Draw return false and leave every target untouched.
				bool m_targetFailed = false;
				// Colour-invalid state (failed allocation/upload) is preserved
				// independently of attachment validity until an explicit
				// successful colour rebind: a depth bind or a FBO-completeness
				// refresh must not clear it.
				bool m_colorTargetFailed = false;
				RenderHandle m_boundColor{0, 0};
				uint32_t m_boundColorWidth = 0;
				uint32_t m_boundColorHeight = 0;
				uint32_t m_boundDepthWidth = 0;
				uint32_t m_boundDepthHeight = 0;
				mutable bool m_capsLoaded = false;
				mutable RenderCaps m_caps{};
				bool m_samplerInit = false;
				bool m_samplerObjects = false;
				uint32_t m_sampler[2] = {0, 0};
				mutable bool m_mirrorClampSupported = false;
				uint32_t m_dofProgram = 0;
				bool m_dofProgramTried = false;
				int m_dofSceneTexture = -1;
				int m_dofDepthTexture = -1;
				int m_dofTexelSize = -1;
				int m_dofNearZ = -1;
				int m_dofFarZ = -1;
				int m_dofFocusDistance = -1;
				int m_dofFocusRange = -1;
				int m_dofBlurRadius = -1;

				// Fragment-shader combine path for D3DTOP operations GL_COMBINE
				// cannot express exactly (the D3D formula table in the shader).
				uint32_t m_combineProgram = 0;
				bool m_combineProgramTried = false;
				int m_cStage0C = -1;
				int m_cStage0A = -1;
				int m_cStage1C = -1;
				int m_cStage1A = -1;
				int m_cTexFactor = -1;
				int m_cTex0 = -1;
				int m_cTex1 = -1;
				int m_cFogColor = -1;
				int m_cFogParams = -1;
				int m_cProjInv = -1;
				int m_cViewport = -1;
				int m_cFogRange = -1;
				int m_cDepthZeroToOne = -1;
				bool m_depthZeroToOne = false;
				int32_t m_viewportX = 0;
				int32_t m_viewportY = 0;
				uint32_t m_viewportW = 0;
				uint32_t m_viewportH = 0;
				bool m_combineFailureLogged = false;
		};

	} // namespace gl
} // namespace eterbase
