#pragma once

// Renderer seam.
//
// The contract between the Direct3D 9 compatibility façade
// (src/Direct3DDevice9Compat.cpp) and a rendering backend. The GL backend in
// src/backends/gl/ is the only place in EterBase allowed to call gl*;
// resources are named by opaque RenderHandle values, and the façade only
// ever hands the backend state snapshots through a single Draw() entry
// point.
//
// The seam is deliberately pass-through: D3D9 enum values (D3DRS_*, D3DTSS_*,
// D3DFMT_*, …) are carried verbatim in the snapshot and translated inside the
// backend. The D3D9 façade is the only stable contract above the seam, so
// translation lives below it where a Vulkan backend will need the same
// information in its pipeline-state key.

#include <cstddef>
#include <cstdint>

// Capability queries replace #ifdef feature tests. A backend reports what
// this particular device/driver supports; the façade and the game above it must
// ask instead of assuming.
struct RenderCaps
{
		uint32_t maxTextureSize;
		bool dxt1;
		bool dxt5;
		bool twoSidedStencil;
		bool separateAlphaBlend;
		bool fixedFunction;
		// D3DFILL_WIREFRAME / D3DFILL_POINT polygon fill. False on backends whose
		// API has no polygon mode (OpenGL ES) or where the device feature is
		// absent (Vulkan fillModeNonSolid); those backends log the ignored state
		// once and draw solid. Per-vertex point size (D3DFVF_PSIZE) is not
		// expressible in any fixed-function path here and is skipped in the
		// vertex layouts (no client draw uses it): documented API exception.
		bool fillModeNonSolid;
};

// Opaque backend-owned resource name. Vulkan handles are not integers, so the
// façade never inspects `id`; `generation` lets the backend detect a stale
// handle after a slot is recycled.
struct RenderHandle
{
		uint32_t id;
		uint32_t generation;

		bool IsValid() const { return id != 0; }
};

// Number of texture stages the D3D9 fixed-function emulation models. The GL
// backend only *applies* the first two (matching the pre-seam renderer); the
// remaining slots are carried so a synthesising backend can key on them.
enum : uint32_t
{
	kRenderMaxTextureStages = 8,
	kRenderMaxLights = 8
};

struct RenderLight
{
		bool enabled;
		uint32_t type;
		float position[3];
		float direction[3];
		float ambient[4];
		float diffuse[4];
		float specular[4];
		float range;
		float falloff;
		float theta;
		float phi;
		float attenuation[3];
};

struct RenderMaterial
{
		float ambient[4];
		float diffuse[4];
		float specular[4];
		float emissive[4];
		float power;
};

// A full fixed-function snapshot. It is a value type on purpose: the backend
// must be able to derive its pipeline state from the snapshot alone, and a
// Vulkan backend will hash it into its PSO cache.
struct DepthOfFieldParams
{
		float nearZ;
		float farZ;
		float focusDistance;
		float focusRange;
		float blurRadius;
};

struct RenderState
{
		struct TextureStage
		{
				uint32_t colorOp;
				uint32_t colorArg0;
				uint32_t colorArg1;
				uint32_t colorArg2;
				uint32_t alphaOp;
				uint32_t alphaArg0;
				uint32_t alphaArg1;
				uint32_t alphaArg2;
				uint32_t resultArg;
				uint32_t texCoordIndex;		// D3DTSS_TEXCOORDINDEX (low word) | TCI mode (high word)
				uint32_t texTransformFlags; // D3DTSS_TEXTURETRANSFORMFLAGS
		};

		struct SamplerStage
		{
				uint32_t addressU;
				uint32_t addressV;
				uint32_t minFilter;
				uint32_t magFilter;
				uint32_t mipFilter;
				uint32_t borderColor;
		};

		// Render states.
		uint32_t fvf;
		uint32_t viewportWidth;
		uint32_t viewportHeight;
		bool zEnable;
		bool zWriteEnable;
		uint32_t zFunc;
		bool alphaBlendEnable;
		uint32_t srcBlend;
		uint32_t destBlend;
		bool alphaTestEnable;
		uint32_t alphaRef;
		uint32_t alphaFunc;
		uint32_t cullMode;
		uint32_t fillMode;
		// D3DRS_SCISSORTESTENABLE / SetScissorRect: x, y, width, height in
		// the same target convention as the viewport (bottom-left origin for
		// GL/GLES and for the Vulkan offscreen target; the Vulkan presenting
		// path converts to its top-down framebuffer rows). Backends clamp the
		// rect to the target (negative / oversized rects are valid input).
		bool scissorTest;
		int32_t scissor[4];
		// D3DRS_COLORWRITEENABLE: bit 0 R, 1 G, 2 B, 3 A (D3DCOLORWRITEENABLE_*).
		uint32_t colorWriteEnable;
		bool fogEnable;
		uint32_t fogColor;
		uint32_t fogVertexMode;
		uint32_t fogTableMode;
		float fogStart;
		float fogEnd;
		float fogDensity;
		// D3DRS_RANGEFOGENABLE: with vertex fog (FOGTABLEMODE == NONE) the fog
		// distance is the eye-space radial distance (length) instead of |z|;
		// table fog ignores it, as in D3D9.
		bool rangeFogEnable;
		uint32_t textureFactor;
		uint32_t lighting;
		// Carried from D3DRS_COLORVERTEX. The D3D material-source render
		// states (DIFFUSE/AMBIENT/SPECULAR/EMISSIVE/SPECULARMATERIALSOURCE)
		// are not part of the seam, so backends do not switch the lit
		// material to vertex colours; the client's COLORVERTEX sites are the
		// unlit water pass (MapOutdoorWater.cpp:45) and SpeedTree (which keeps
		// D3DMCS_MATERIAL), so the state has no observable effect today.
		uint32_t colorVertex;
		uint32_t ambient;
		bool specularEnable;
		RenderMaterial material;
		RenderLight lights[kRenderMaxLights];

		// Render targets: the client's D3D render-target textures are stored top
		// row first, so the backend flips clip-space Y while this is set.
		bool inRenderTarget;

		RenderHandle textures[kRenderMaxTextureStages];
		bool textureHasMips[kRenderMaxTextureStages];
		TextureStage stages[kRenderMaxTextureStages];
		SamplerStage samplers[kRenderMaxTextureStages];

		// Transforms (D3DTS_PROJECTION, D3DTS_VIEW, D3DTS_WORLD, D3DTS_TEXTURE0…).
		float projection[16];
		float view[16];
		float world[16];
		float textureMatrices[kRenderMaxTextureStages][16];
};

// One draw with the state it must execute against. Buffers stay CPU-side
// today: the client locks them immediately, so the seam passes resolved
// pointers plus the ranges a backend would need for a real vertex buffer.
struct DrawCall
{
		RenderState state;

		uint32_t primitiveType; // D3DPRIMITIVETYPE
		const void* vertexData; // stream 0, already offset by base vertex
		uint32_t stride;
		uint32_t fvf;

		uint32_t startVertex;  // first vertex for non-indexed draws
		uint32_t vertexCount;  // resolved vertex count
		const void* indexData; // null for non-indexed draws
		uint32_t indexCount;
		bool index32;

		int32_t baseVertex;
		uint32_t minVertexIndex;
		uint32_t numVertices;
		uint32_t startIndex;
		uint32_t primitiveCount;

		// Primary colour used when the FVF carries no diffuse channel.
		float primaryColor[4];
};

class IRenderBackend
{
	public:
		virtual ~IRenderBackend() = default;

		// Capabilities.
		virtual RenderCaps Caps() const = 0;

		// Resources. Names are opaque and backend-owned.
		virtual RenderHandle CreateTexture() = 0;
		virtual RenderHandle CreateDepthStencil(uint32_t width, uint32_t height) = 0;
		virtual RenderHandle CreateDepthTexture(uint32_t width, uint32_t height) = 0;
		virtual void Destroy(RenderHandle handle) = 0;

		// Uploads one mip level. `format` is a D3DFORMAT value; the backend owns the
		// format translation (DXT1/3/5, 16-bit expansion, BGRA). Returns false on
		// a rejected/failed upload (bad data, unsupported format, allocation or
		// copy failure) so the façade can surface E_FAIL and keep the texture
		// dirty for a retry.
		virtual bool UploadTextureLevel(RenderHandle texture, uint32_t level,
										uint32_t format, uint32_t width, uint32_t height,
										const void* data, size_t size) = 0;
		// Applies the mip/filter defaults a texture has before any sampler state.
		// False when the texture is unusable (image creation/upload failed).
		virtual bool FinalizeTexture(RenderHandle texture, uint32_t maxLevel) = 0;

		virtual uintptr_t GetNativeTexture(RenderHandle texture) = 0;

		// Render targets and frame. The Bind* entry points are best-effort and
		// return no status (D3D9's SetRenderTarget / SetDepthStencilSurface /
		// SetTexture accept an unknown or destroyed object as a no-op and
		// return S_OK): an unknown or destroyed handle restores the default
		// target and an unusable depth handle is ignored. A bound colour
		// texture with no storage (never uploaded) is a documented no-op
		// target: Clear and Draw succeed without touching another target. A
		// colour texture whose upload/allocation failed, a mip-chained colour
		// texture on Vulkan, or a colour/depth attachment size mismatch leave
		// the target invalid: Clear and Draw return false (façade E_FAIL) and
		// no other target is modified.
		virtual void BindDefaultRenderTarget() = 0;
		virtual void BindRenderTarget(RenderHandle colorTexture) = 0;
		virtual void BindDepthStencil(RenderHandle depthStencil) = 0;
		virtual void BindDepthTexture(RenderHandle depthTexture) = 0;
		virtual bool PostProcessDepthOfField(RenderHandle colorTexture, RenderHandle depthTexture,
											 const DepthOfFieldParams& params,
											 uint32_t width, uint32_t height) = 0;
		virtual void SetViewport(int32_t x, int32_t y, uint32_t width, uint32_t height) = 0;
		// Clears the whole bound target. D3D9's Count/pRects are ignored (the
		// façade clears the full target; no client draws with rects: documented
		// exception). D3DCLEAR_STENCIL is a no-op on every backend because no
		// depth attachment carries a stencil aspect (GL/GLES depth16, Vulkan
		// D32_SFLOAT) and Caps().twoSidedStencil is false. Returns false when
		// the backend could not record/clear or the bound target is invalid
		// (device, target setup, failed allocation or attachment mismatch),
		// which the façade surfaces as E_FAIL instead of dropping the clear.
		// A documented storage-less no-op target still returns true untouched.
		virtual bool Clear(uint32_t flags, uint32_t color, float z, uint32_t stencil) = 0;

		// False when the frame could not begin (device/target setup, swapchain
		// acquire failure); the façade surfaces E_FAIL from BeginScene.
		virtual bool BeginFrame() = 0;
		// False when the presented frame could not be submitted (submit/present
		// or wait failure); out-of-date swapchains are not failures. The window
		// layer owns presentation and calls this after EndScene (CMSWindow::
		// Present logs a false result); IDirect3DDevice9::EndScene only closes
		// the recorded frame and returns S_OK, because the window layer, not
		// the device, owns the swapchain.
		virtual bool Present() = 0;

		// Optional presentation surface. The window layer creates the native
		// surface (a VkSurfaceKHR for Vulkan) and hands it to the backend; the
		// backend then renders into the swapchain and presents in Present().
		// Backends without a swapchain keep the defaults. `extensions` are the
		// instance extensions the window system needs (e.g. VK_KHR_wayland_surface).
		virtual void* GetNativeInstance(const char* const* extensions, uint32_t count)
		{
			(void)extensions;
			(void)count;
			return nullptr;
		}
		virtual bool AttachSurface(void* nativeSurface, uint32_t width, uint32_t height)
		{
			(void)nativeSurface;
			(void)width;
			(void)height;
			return false;
		}

		// Binds a stage texture immediately, preserving the D3D9 façade's
		// SetTexture timing. Best-effort like SetTexture: an unknown handle
		// unbinds the stage, a stage the backend does not apply is ignored.
		virtual void BindStageTexture(uint32_t stage, RenderHandle texture) = 0;

		// Applies a full snapshot. The GL backend is immediate and issues the
		// corresponding GL state now; a compiled backend records the key instead.
		// Best-effort (void): when a snapshot cannot be established (e.g. a
		// required shader program is unavailable) the Draw() that uses it
		// reports the failure instead of rendering with partial state.
		virtual void ApplyState(const RenderState& state) = 0;

		// One draw. False when the backend could not record/execute the draw
		// (device, target, pipeline, descriptor or capacity failure); the façade
		// surfaces E_FAIL from DrawPrimitive* instead of dropping it silently.
		// An empty draw (no vertices) is not a failure.
		virtual bool Draw(const DrawCall& call) = 0;

		// The only readback entry point: screenshots and conformance.
		// Row order contract (all backends): raw bottom-up rows, starting at
		// the bottom-left of the frame, like glReadPixels. Callers that need
		// top-down images flip the rows themselves.
		virtual bool Readback(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
							  uint32_t* outArgb) = 0;
};

// Process-wide backend, selected at configure time. Created on first use
// so headless tests that never draw do not need a GL context.
IRenderBackend& Platform_GetRenderBackend();

// Destroys the process-wide backend. Tests call it before the window system
// shuts down so GPU resources are released while the display connection is
// still alive.
void Platform_ResetRenderBackend();

void Platform_PushLightingDisabled();
void Platform_PopLightingDisabled();
bool Platform_IsLightingDisabled();
