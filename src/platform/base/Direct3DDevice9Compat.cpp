// Direct3D 9 compatibility façade.
//
// State tracking and resource bookkeeping only: every OpenGL call lives
// behind the renderer seam in src/backends/gl/. The façade records D3D9
// state and hands the backend value snapshots; handles are opaque and all
// drawing goes through IRenderBackend::Draw.

#include <Neoeter/Platform/DirectXMathCompat.h>

// Force link ImageLoaderCompat.cpp from static libEterBase.a
void* g_pfnForceLinkImageLoader[] = {
	(void*)&Platform_GetImageInfo,
	(void*)&Platform_DecodeImage};

// The renderer, not the platform, selects this translation unit: the D3D9
// compatibility facade is backend-agnostic (desktop GL, Vulkan and GLES 3).
#if defined(OPENMT2_RENDERER_GL) || defined(OPENMT2_RENDERER_VK) || defined(OPENMT2_RENDERER_GLES)
#include <Neoeter/Platform/RenderBackend.h>
#include <algorithm>
#include <cstring>

namespace
{

	IRenderBackend& Backend()
	{
		return Platform_GetRenderBackend();
	}

	UINT PrimitiveCountToVertexCount(D3DPRIMITIVETYPE pt, UINT count)
	{
		switch (pt)
		{
			case D3DPT_POINTLIST:
				return count;
			case D3DPT_LINELIST:
				return count * 2;
			case D3DPT_LINESTRIP:
				return count + 1;
			case D3DPT_TRIANGLELIST:
				return count * 3;
			case D3DPT_TRIANGLESTRIP:
				return count + 2;
			case D3DPT_TRIANGLEFAN:
				return count + 2;
			default:
				return count * 3;
		}
	}

	void CopyMatrix(float (&dst)[16], const D3DXMATRIX& src)
	{
		std::memcpy(dst, &src, sizeof(float) * 16);
	}

	void CopyColor(float (&dst)[4], const D3DCOLORVALUE& src)
	{
		dst[0] = src.r;
		dst[1] = src.g;
		dst[2] = src.b;
		dst[3] = src.a;
	}

	void CopyVector(float (&dst)[3], const D3DVECTOR& src)
	{
		dst[0] = src.x;
		dst[1] = src.y;
		dst[2] = src.z;
	}

} // namespace

// =============================================================
// IDirect3DTexture9 Implementation
// =============================================================

IDirect3DTexture9::IDirect3DTexture9(UINT w, UINT h, D3DFORMAT fmt, UINT /*levels*/, bool bDepthTexture)
	: m_width(w ? w : 1), m_height(h ? h : 1), m_format(fmt), m_handle{0, 0}, m_dirty(false), m_bDepthTexture(bDepthTexture)
{
	if (!m_bDepthTexture)
	{
		size_t sz = GetLevelDataSize(0);
		m_data.resize(sz ? sz : 4, 0);
	}
}

IDirect3DTexture9::~IDirect3DTexture9()
{
	if (m_handle.IsValid())
	{
		Backend().Destroy(m_handle);
		m_handle = RenderHandle{0, 0};
	}
}

RenderHandle IDirect3DTexture9::GetTextureHandle()
{
	if (!m_handle.IsValid())
	{
		if (m_bDepthTexture)
			m_handle = Backend().CreateDepthTexture(m_width, m_height);
		else if (!m_data.empty())
		{
			// A failed upload must not publish an allocated-but-unusable
			// handle: the texture stays unbound (handle 0) until an UnlockRect
			// retry succeeds.
			if (!UploadToBackend())
				return RenderHandle{0, 0};
		}
	}
	return m_handle;
}

size_t IDirect3DTexture9::GetLevelDataSize(UINT level) const
{
	UINT mipW = std::max(1u, m_width >> level);
	UINT mipH = std::max(1u, m_height >> level);
	if (m_format == D3DFMT_DXT1)
	{
		return (size_t)std::max(1u, (mipW + 3) / 4) * std::max(1u, (mipH + 3) / 4) * 8;
	}
	if (m_format == D3DFMT_DXT3 || m_format == D3DFMT_DXT5)
	{
		return (size_t)std::max(1u, (mipW + 3) / 4) * std::max(1u, (mipH + 3) / 4) * 16;
	}
	if (m_format == D3DFMT_A4R4G4B4 || m_format == D3DFMT_A1R5G5B5 || m_format == D3DFMT_R5G6B5)
	{
		return (size_t)mipW * mipH * 2;
	}
	return (size_t)mipW * mipH * 4;
}

INT IDirect3DTexture9::GetPitch(UINT level) const
{
	UINT mipW = std::max(1u, m_width >> level);
	if (m_format == D3DFMT_DXT1) return (INT)(std::max(1u, (mipW + 3) / 4) * 8);
	if (m_format == D3DFMT_DXT3 || m_format == D3DFMT_DXT5) return (INT)(std::max(1u, (mipW + 3) / 4) * 16);
	if (m_format == D3DFMT_A4R4G4B4 || m_format == D3DFMT_A1R5G5B5 || m_format == D3DFMT_R5G6B5) return (INT)(mipW * 2);
	return (INT)(mipW * 4);
}

HRESULT IDirect3DTexture9::LockRect(UINT Level, D3DLOCKED_RECT* pLockedRect, const RECT*, DWORD)
{
	if (!pLockedRect) return E_INVALIDARG;
	if (Level == 0)
	{
		size_t sz = GetLevelDataSize(0);
		if (m_data.size() < sz) m_data.resize(sz, 0);
		pLockedRect->Pitch = GetPitch(0);
		pLockedRect->pBits = m_data.data();
	}
	else
	{
		size_t sz = GetLevelDataSize(Level);
		auto& mip = m_mipLevels[Level];
		if (mip.size() < sz) mip.resize(sz, 0);
		pLockedRect->Pitch = GetPitch(Level);
		pLockedRect->pBits = mip.data();
	}
	m_dirty = true;
	return S_OK;
}

HRESULT IDirect3DTexture9::UnlockRect(UINT)
{
	// Honest failure: a rejected upload leaves the texture dirty so a
	// later UnlockRect retries, and the HRESULT reports E_FAIL.
	return UploadToBackend() ? S_OK : E_FAIL;
}

bool IDirect3DTexture9::UploadLevelToBackend(UINT level, const BYTE* pBytes, size_t dataSize)
{
	if (!pBytes || dataSize <= 0) return false;
	UINT mipW = std::max(1u, m_width >> level);
	UINT mipH = std::max(1u, m_height >> level);
	return Backend().UploadTextureLevel(m_handle, level, (uint32_t)m_format, mipW, mipH, pBytes, dataSize);
}

void IDirect3DTexture9::Fill(const DWORD color)
{
	if (m_bDepthTexture)
		return;
	if (m_format == D3DFMT_DXT1 || m_format == D3DFMT_DXT3 || m_format == D3DFMT_DXT5)
		return;
	if (GetFormatBytesPerPixel(m_format) == 2)
	{
		WORD v = (WORD)(color & 0xFFFF);
		for (size_t i = 0; i + 1 < m_data.size(); i += 2)
		{
			m_data[i] = (BYTE)(v & 0xFF);
			m_data[i + 1] = (BYTE)(v >> 8);
		}
	}
	else
	{
		for (size_t i = 0; i + 3 < m_data.size(); i += 4)
		{
			m_data[i] = (BYTE)(color & 0xFF);
			m_data[i + 1] = (BYTE)((color >> 8) & 0xFF);
			m_data[i + 2] = (BYTE)((color >> 16) & 0xFF);
			m_data[i + 3] = (BYTE)((color >> 24) & 0xFF);
		}
	}
	m_dirty = true;
}

bool IDirect3DTexture9::UploadToBackend()
{
	if (m_bDepthTexture) return true;
	if (m_data.empty()) return true;
	if (!m_handle.IsValid())
	{
		m_handle = Backend().CreateTexture();
	}
	if (!m_handle.IsValid())
	{
		// Keep m_dirty: a failed handle creation is retried on the next unlock.
		std::fprintf(stderr, "[D3D] texture upload failed: no backend texture handle\n");
		return false;
	}

	// Upload Level 0
	bool ok = UploadLevelToBackend(0, m_data.data(), m_data.size());

	// Upload any other mip levels
	UINT maxLevel = 0;
	for (const auto& kv : m_mipLevels)
	{
		UINT level = kv.first;
		if (level > 0 && !kv.second.empty())
		{
			if (ok)
				ok = UploadLevelToBackend(level, kv.second.data(), kv.second.size());
			if (level > maxLevel) maxLevel = level;
		}
	}

	if (ok)
		ok = Backend().FinalizeTexture(m_handle, maxLevel);
	if (ok)
	{
		m_dirty = false;
		return true;
	}
	// Keep m_dirty so a later UnlockRect retries, and drop the backend handle so
	// an allocated-but-unusable name is never published.
	Backend().Destroy(m_handle);
	m_handle = RenderHandle{0, 0};
	return false;
}

size_t IDirect3DTexture9::GetFormatBytesPerPixel(D3DFORMAT fmt)
{
	if (fmt == D3DFMT_DXT1) return 1;
	if (fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT5) return 1;
	if (fmt == D3DFMT_A4R4G4B4 || fmt == D3DFMT_A1R5G5B5 || fmt == D3DFMT_R5G6B5) return 2;
	return 4;
}

HRESULT IDirect3DTexture9::GetSurfaceLevel(UINT, IDirect3DSurface9** ppSurfaceLevel)
{
	if (!ppSurfaceLevel) return E_INVALIDARG;
	*ppSurfaceLevel = new IDirect3DSurface9(m_width, m_height, this);
	return S_OK;
}

// =============================================================
// IDirect3DSurface9 Implementation
// =============================================================

IDirect3DSurface9::IDirect3DSurface9(UINT w, UINT h, IDirect3DTexture9* pTexture,
									 bool bDepthStencil, bool bDefault)
	: m_width(w ? w : 1), m_height(h ? h : 1),
	  m_texture(pTexture), m_bDepthStencil(bDepthStencil), m_bDefault(bDefault),
	  m_depthStencil{0, 0}
{
	// Only plain CPU surfaces need backing storage (LockRect / GetDesc users).
	// Colour render-target surfaces and depth-stencil surfaces live on the GPU.
	if (!m_bDepthStencil && !m_texture)
		m_data.resize((size_t)m_width * m_height * 4, 0);
}

IDirect3DSurface9::~IDirect3DSurface9()
{
	if (m_depthStencil.IsValid())
	{
		Backend().Destroy(m_depthStencil);
		m_depthStencil = RenderHandle{0, 0};
	}
}

RenderHandle IDirect3DSurface9::GetDepthStencil()
{
	if (!m_depthStencil.IsValid())
	{
		m_depthStencil = Backend().CreateDepthStencil(m_width, m_height);
	}
	return m_depthStencil;
}

// =============================================================
// IDirect3DDevice9 Implementation
// =============================================================

IDirect3DDevice9::IDirect3DDevice9()
	: m_pIndexBuffer(nullptr),
	  m_textureFactor(0xFFFFFFFF), m_lighting(0), m_colorVertex(0), m_ambient(0),
	  m_specularEnable(false),
	  m_fogEnable(false), m_fogColor(0), m_fogVertexMode(D3DFOG_NONE), m_fogTableMode(D3DFOG_NONE),
	  m_fogStart(0.0f), m_fogEnd(0.0f), m_fogDensity(1.0f), m_rangeFogEnable(false),
	  m_inRenderTarget(false), m_renderTargetFailed(false), m_fvf(D3DFVF_XYZ),
	  m_srcBlend(D3DBLEND_SRCALPHA), m_destBlend(D3DBLEND_INVSRCALPHA),
	  m_zEnable(false), m_zWriteEnable(true), m_zFunc(D3DCMP_LESSEQUAL),
	  m_alphaBlendEnable(false), m_alphaTestEnable(false),
	  m_alphaRef(0), m_alphaFunc(D3DCMP_ALWAYS),
	  m_cullMode(D3DCULL_CCW), m_fillMode(D3DFILL_SOLID),
	  m_scissorTest(false), m_scissorRect{0, 0, 0, 0}, m_colorWriteEnable(0xF)
{
	std::memset(&m_viewport, 0, sizeof(m_viewport));
	m_viewport.MaxZ = 1.0f;
	std::memset(&m_material, 0, sizeof(m_material));
	m_material.Diffuse.r = m_material.Diffuse.g = m_material.Diffuse.b = m_material.Diffuse.a = 1.0f;
	m_material.Ambient.r = m_material.Ambient.g = m_material.Ambient.b = m_material.Ambient.a = 1.0f;
	std::memset(m_lights, 0, sizeof(m_lights));
	for (int i = 0; i < 8; ++i)
	{
		m_lightEnabled[i] = false;
		m_boundTextures[i] = nullptr;
		m_texTransformFlags[i] = D3DTTFF_DISABLE;
		m_texCoordIndex[i] = (DWORD)i;
		m_samplerStates[i].addressU = D3DTADDRESS_WRAP;
		m_samplerStates[i].addressV = D3DTADDRESS_WRAP;
		m_samplerStates[i].minFilter = D3DTEXF_LINEAR;
		m_samplerStates[i].magFilter = D3DTEXF_LINEAR;
		m_samplerStates[i].mipFilter = D3DTEXF_LINEAR;
		m_samplerStates[i].borderColor = 0;
		m_texStageStates[i].colorOp = (i == 0) ? D3DTOP_MODULATE : D3DTOP_DISABLE;
		m_texStageStates[i].colorArg0 = D3DTA_CURRENT;
		m_texStageStates[i].colorArg1 = D3DTA_TEXTURE;
		m_texStageStates[i].colorArg2 = D3DTA_CURRENT;
		m_texStageStates[i].alphaOp = (i == 0) ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
		m_texStageStates[i].alphaArg0 = D3DTA_CURRENT;
		m_texStageStates[i].alphaArg1 = D3DTA_TEXTURE;
		m_texStageStates[i].alphaArg2 = D3DTA_CURRENT;
		m_texStageStates[i].resultArg = 0;
	}
	for (int i = 0; i < 512; ++i) D3DXMatrixIdentity(&m_transforms[i]);
}

IDirect3DDevice9::~IDirect3DDevice9()
{
	// Rendering resources are owned by the backend and released by their own
	// destructors; the device holds no GL object any more.
}

HRESULT IDirect3DDevice9::BeginScene()
{
	return Backend().BeginFrame() ? S_OK : E_FAIL;
}

HRESULT IDirect3DDevice9::EndScene()
{
	// Presentation is owned by the window layer (CMSWindow::Present calls
	// IRenderBackend::Present); EndScene only closes the recorded frame.
	return S_OK;
}

// Direct3D applies a texture stage's colour operation even when no texture is
// bound to that stage (an unbound texture behaves as opaque white). The GL
// fixed-function pipeline instead disables texturing entirely, so the stage
// result has to be folded into the primary colour. This matters for the
// character shadow map pass, which draws untextured geometry with
// COLOROP = SELECTARG1 and COLORARG1 = TFACTOR (a flat grey silhouette).
bool IDirect3DDevice9::ComputeUntexturedStage0Color(const float* current, float* out) const
{
	if (m_boundTextures[0])
		return false;

	const TextureStageState& ss = m_texStageStates[0];
	if (ss.colorOp == D3DTOP_DISABLE)
		return false;

	auto readArg = [&](DWORD arg, float* v)
	{
		switch (arg & D3DTA_SELECTMASK)
		{
			case D3DTA_TFACTOR:
				v[0] = ((m_textureFactor >> 16) & 0xFF) / 255.0f;
				v[1] = ((m_textureFactor >> 8) & 0xFF) / 255.0f;
				v[2] = (m_textureFactor & 0xFF) / 255.0f;
				v[3] = ((m_textureFactor >> 24) & 0xFF) / 255.0f;
				break;
			case D3DTA_TEXTURE:
				// Unbound texture reads as opaque white.
				v[0] = v[1] = v[2] = v[3] = 1.0f;
				break;
			default:
				v[0] = current[0];
				v[1] = current[1];
				v[2] = current[2];
				v[3] = current[3];
				break;
		}
		if (arg & D3DTA_COMPLEMENT)
		{
			v[0] = 1.0f - v[0];
			v[1] = 1.0f - v[1];
			v[2] = 1.0f - v[2];
			v[3] = 1.0f - v[3];
		}
		if (arg & D3DTA_ALPHAREPLICATE)
		{
			v[0] = v[1] = v[2] = v[3];
		}
	};

	float a1[4], a2[4];
	readArg(ss.colorArg1, a1);
	readArg(ss.colorArg2, a2);

	switch (ss.colorOp)
	{
		case D3DTOP_SELECTARG1:
			for (int i = 0; i < 4; ++i) out[i] = a1[i];
			break;
		case D3DTOP_SELECTARG2:
			for (int i = 0; i < 4; ++i) out[i] = a2[i];
			break;
		case D3DTOP_ADD:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] + a2[i];
			break;
		case D3DTOP_ADDSIGNED:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] + a2[i] - 0.5f;
			break;
		case D3DTOP_SUBTRACT:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] - a2[i];
			break;
		case D3DTOP_MODULATE2X:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] * a2[i] * 2.0f;
			break;
		case D3DTOP_MODULATE4X:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] * a2[i] * 4.0f;
			break;
		case D3DTOP_BLENDTEXTUREALPHA:
			// Unbound texture alpha is 1: the result is ARG2.
			for (int i = 0; i < 4; ++i) out[i] = a2[i];
			break;
		case D3DTOP_BLENDDIFFUSEALPHA:
		case D3DTOP_BLENDCURRENTALPHA:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] + (a2[i] - a1[i]) * current[3];
			break;
		case D3DTOP_BLENDFACTORALPHA:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] + (a2[i] - a1[i]) * current[3];
			break;
		case D3DTOP_MODULATE:
		default:
			for (int i = 0; i < 4; ++i) out[i] = a1[i] * a2[i];
			break;
	}

	for (int i = 0; i < 4; ++i)
	{
		if (out[i] < 0.0f) out[i] = 0.0f;
		if (out[i] > 1.0f) out[i] = 1.0f;
	}
	return true;
}

void IDirect3DDevice9::FillRenderState(RenderState& state) const
{
	std::memset(&state, 0, sizeof(state));

	state.fvf = m_fvf;
	state.viewportWidth = m_viewport.Width;
	state.viewportHeight = m_viewport.Height;
	state.zEnable = m_zEnable;
	state.zWriteEnable = m_zWriteEnable;
	state.zFunc = m_zFunc;
	state.alphaBlendEnable = m_alphaBlendEnable;
	state.srcBlend = m_srcBlend;
	state.destBlend = m_destBlend;
	state.alphaTestEnable = m_alphaTestEnable;
	state.alphaRef = m_alphaRef;
	state.alphaFunc = m_alphaFunc;
	state.cullMode = m_cullMode;
	state.fillMode = m_fillMode;
	state.scissorTest = m_scissorTest;
	state.scissor[0] = (int32_t)m_scissorRect.left;
	state.scissor[1] = (int32_t)m_scissorRect.top;
	state.scissor[2] = (int32_t)(m_scissorRect.right - m_scissorRect.left);
	state.scissor[3] = (int32_t)(m_scissorRect.bottom - m_scissorRect.top);
	state.colorWriteEnable = m_colorWriteEnable;
	state.fogEnable = m_fogEnable;
	state.fogColor = m_fogColor;
	state.fogVertexMode = m_fogVertexMode;
	state.fogTableMode = m_fogTableMode;
	state.fogStart = m_fogStart;
	state.fogEnd = m_fogEnd;
	state.fogDensity = m_fogDensity;
	state.rangeFogEnable = m_rangeFogEnable;
	state.textureFactor = m_textureFactor;
	state.lighting = m_lighting;
	state.colorVertex = m_colorVertex;
	state.ambient = m_ambient;
	state.specularEnable = m_specularEnable;
	state.inRenderTarget = m_inRenderTarget;

	state.material.power = m_material.Power;
	CopyColor(state.material.ambient, m_material.Ambient);
	CopyColor(state.material.diffuse, m_material.Diffuse);
	CopyColor(state.material.specular, m_material.Specular);
	CopyColor(state.material.emissive, m_material.Emissive);

	for (uint32_t i = 0; i < kRenderMaxLights; ++i)
	{
		RenderLight& out = state.lights[i];
		const D3DLIGHT9& in = m_lights[i];
		out.enabled = m_lightEnabled[i];
		out.type = static_cast<uint32_t>(in.Type);
		CopyVector(out.position, in.Position);
		CopyVector(out.direction, in.Direction);
		CopyColor(out.ambient, in.Ambient);
		CopyColor(out.diffuse, in.Diffuse);
		CopyColor(out.specular, in.Specular);
		out.range = in.Range;
		out.falloff = in.Falloff;
		out.theta = in.Theta;
		out.phi = in.Phi;
		out.attenuation[0] = in.Attenuation0;
		out.attenuation[1] = in.Attenuation1;
		out.attenuation[2] = in.Attenuation2;
	}

	for (uint32_t stage = 0; stage < kRenderMaxTextureStages; ++stage)
	{
		IDirect3DTexture9* texture = m_boundTextures[stage];
		state.textures[stage] = texture ? texture->GetTextureHandle() : RenderHandle{0, 0};
		state.textureHasMips[stage] = texture ? texture->HasMipMaps() : false;

		const TextureStageState& ss = m_texStageStates[stage];
		state.stages[stage].colorOp = ss.colorOp;
		state.stages[stage].colorArg0 = ss.colorArg0;
		state.stages[stage].colorArg1 = ss.colorArg1;
		state.stages[stage].colorArg2 = ss.colorArg2;
		state.stages[stage].alphaOp = ss.alphaOp;
		state.stages[stage].alphaArg0 = ss.alphaArg0;
		state.stages[stage].alphaArg1 = ss.alphaArg1;
		state.stages[stage].alphaArg2 = ss.alphaArg2;
		state.stages[stage].resultArg = ss.resultArg;
		state.stages[stage].texCoordIndex = m_texCoordIndex[stage];
		state.stages[stage].texTransformFlags = m_texTransformFlags[stage];

		state.samplers[stage].addressU = m_samplerStates[stage].addressU;
		state.samplers[stage].addressV = m_samplerStates[stage].addressV;
		state.samplers[stage].minFilter = m_samplerStates[stage].minFilter;
		state.samplers[stage].magFilter = m_samplerStates[stage].magFilter;
		state.samplers[stage].mipFilter = m_samplerStates[stage].mipFilter;
		state.samplers[stage].borderColor = m_samplerStates[stage].borderColor;

		CopyMatrix(state.textureMatrices[stage], m_transforms[D3DTS_TEXTURE0 + stage]);
	}

	CopyMatrix(state.projection, m_transforms[D3DTS_PROJECTION]);
	CopyMatrix(state.view, m_transforms[D3DTS_VIEW]);
	CopyMatrix(state.world, m_transforms[D3DTS_WORLD]);
}

HRESULT IDirect3DDevice9::SetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget)
{
	if (RenderTargetIndex != 0)
		return S_OK;

	// Default framebuffer (window back buffer).
	if (!pRenderTarget || pRenderTarget->IsDefault())
	{
		Backend().BindDefaultRenderTarget();
		m_inRenderTarget = false;
		m_renderTargetFailed = false;
		return S_OK;
	}

	if (pRenderTarget->IsDepthStencil())
		return S_OK;

	IDirect3DTexture9* pTexture = pRenderTarget->GetTexture();
	if (!pTexture)
	{
		Backend().BindDefaultRenderTarget();
		m_inRenderTarget = false;
		m_renderTargetFailed = false;
		return S_OK;
	}

	const RenderHandle handle = pTexture->GetTextureHandle();
	if (!handle.IsValid())
	{
		// Recognised texture whose lazy upload/allocation failed: do not
		// silently bind the default target (handle 0). Mark the bound target
		// invalid so Clear/Draw return E_FAIL and nothing else is touched.
		m_renderTargetFailed = true;
		m_inRenderTarget = false;
		return S_OK;
	}
	Backend().BindRenderTarget(handle);
	m_inRenderTarget = true;
	m_renderTargetFailed = false;
	return S_OK;
}

HRESULT IDirect3DDevice9::SetDepthStencilSurface(IDirect3DSurface9* pZStencilSurface)
{
	// The default depth buffer is owned by the window framebuffer.
	if (!pZStencilSurface || pZStencilSurface->IsDefault())
		return S_OK;

	if (!pZStencilSurface->IsDepthStencil())
		return S_OK;

	Backend().BindDepthStencil(pZStencilSurface->GetDepthStencil());
	m_inRenderTarget = true;
	return S_OK;
}

HRESULT IDirect3DDevice9::SetDepthTexture(IDirect3DTexture9* pDepthTexture)
{
	if (!pDepthTexture || !pDepthTexture->IsDepthTexture())
		return S_OK;

	Backend().BindDepthTexture(pDepthTexture->GetTextureHandle());
	m_inRenderTarget = true;
	return S_OK;
}

HRESULT IDirect3DDevice9::PostProcessDepthOfField(IDirect3DTexture9* pColorTexture, IDirect3DTexture9* pDepthTexture, const DepthOfFieldParams& params)
{
	if (!pColorTexture || !pDepthTexture)
		return E_INVALIDARG;
	if (m_renderTargetFailed)
		return E_FAIL;

	const bool bApplied = Backend().PostProcessDepthOfField(
		pColorTexture->GetTextureHandle(),
		pDepthTexture->GetTextureHandle(),
		params,
		m_viewport.Width,
		m_viewport.Height);

	return bApplied ? S_OK : E_FAIL;
}

HRESULT IDirect3DDevice9::Clear(DWORD /*Count*/, const RECT* /*pRects*/, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil)
{
	if (m_renderTargetFailed) return E_FAIL;
	return Backend().Clear((uint32_t)Flags, (uint32_t)Color, Z, (uint32_t)Stencil) ? S_OK : E_FAIL;
}

HRESULT IDirect3DDevice9::SetViewport(const D3DVIEWPORT9* pViewport)
{
	if (pViewport)
	{
		m_viewport = *pViewport;
		Backend().SetViewport((int32_t)m_viewport.X, (int32_t)m_viewport.Y,
							  m_viewport.Width, m_viewport.Height);
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::SetRenderState(D3DRENDERSTATETYPE State, DWORD Value)
{
	switch (State)
	{
		case D3DRS_ALPHABLENDENABLE:
			m_alphaBlendEnable = (Value != 0);
			break;
		case D3DRS_SRCBLEND:
			m_srcBlend = Value;
			break;
		case D3DRS_DESTBLEND:
			m_destBlend = Value;
			break;
		case D3DRS_ZENABLE:
			m_zEnable = (Value != 0);
			break;
		case D3DRS_ZWRITEENABLE:
			m_zWriteEnable = (Value != 0);
			break;
		case D3DRS_ZFUNC:
			m_zFunc = Value;
			break;
		case D3DRS_ALPHATESTENABLE:
			m_alphaTestEnable = (Value != 0);
			break;
		case D3DRS_ALPHAREF:
			m_alphaRef = Value;
			break;
		case D3DRS_ALPHAFUNC:
			m_alphaFunc = Value;
			break;
		case D3DRS_CULLMODE:
			m_cullMode = Value;
			break;
		case D3DRS_FILLMODE:
			m_fillMode = Value;
			break;
		case D3DRS_SCISSORTESTENABLE:
			m_scissorTest = (Value != 0);
			break;
		case D3DRS_COLORWRITEENABLE:
			m_colorWriteEnable = Value & 0xFu;
			break;
		case D3DRS_TEXTUREFACTOR:
			m_textureFactor = Value;
			break;
		case D3DRS_LIGHTING:
			m_lighting = Value;
			break;
		case D3DRS_COLORVERTEX:
			m_colorVertex = Value;
			break;
		case D3DRS_AMBIENT:
			m_ambient = Value;
			break;
		case D3DRS_SPECULARENABLE:
			m_specularEnable = (Value != 0);
			break;
		case D3DRS_FOGENABLE:
			m_fogEnable = (Value != 0);
			break;
		case D3DRS_FOGCOLOR:
			m_fogColor = Value;
			break;
		case D3DRS_FOGVERTEXMODE:
			m_fogVertexMode = Value;
			break;
		case D3DRS_FOGTABLEMODE:
			m_fogTableMode = Value;
			break;
		case D3DRS_FOGSTART:
			std::memcpy(&m_fogStart, &Value, sizeof(float));
			break;
		case D3DRS_FOGEND:
			std::memcpy(&m_fogEnd, &Value, sizeof(float));
			break;
		case D3DRS_FOGDENSITY:
			std::memcpy(&m_fogDensity, &Value, sizeof(float));
			break;
		case D3DRS_RANGEFOGENABLE:
			m_rangeFogEnable = (Value != 0);
			break;
		default:
			break;
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::GetRenderState(D3DRENDERSTATETYPE State, DWORD* pValue)
{
	if (!pValue) return E_INVALIDARG;
	switch (State)
	{
		case D3DRS_ALPHABLENDENABLE:
			*pValue = m_alphaBlendEnable ? 1 : 0;
			break;
		case D3DRS_SRCBLEND:
			*pValue = m_srcBlend;
			break;
		case D3DRS_DESTBLEND:
			*pValue = m_destBlend;
			break;
		case D3DRS_ZENABLE:
			*pValue = m_zEnable ? 1 : 0;
			break;
		case D3DRS_ZWRITEENABLE:
			*pValue = m_zWriteEnable ? 1 : 0;
			break;
		case D3DRS_ZFUNC:
			*pValue = m_zFunc;
			break;
		case D3DRS_ALPHATESTENABLE:
			*pValue = m_alphaTestEnable ? 1 : 0;
			break;
		case D3DRS_ALPHAREF:
			*pValue = m_alphaRef;
			break;
		case D3DRS_ALPHAFUNC:
			*pValue = m_alphaFunc;
			break;
		case D3DRS_CULLMODE:
			*pValue = m_cullMode;
			break;
		case D3DRS_FILLMODE:
			*pValue = m_fillMode;
			break;
		case D3DRS_SCISSORTESTENABLE:
			*pValue = m_scissorTest ? 1 : 0;
			break;
		case D3DRS_COLORWRITEENABLE:
			*pValue = m_colorWriteEnable;
			break;
		case D3DRS_TEXTUREFACTOR:
			*pValue = m_textureFactor;
			break;
		case D3DRS_LIGHTING:
			*pValue = m_lighting;
			break;
		case D3DRS_COLORVERTEX:
			*pValue = m_colorVertex;
			break;
		case D3DRS_AMBIENT:
			*pValue = m_ambient;
			break;
		case D3DRS_SPECULARENABLE:
			*pValue = m_specularEnable ? 1 : 0;
			break;
		case D3DRS_FOGENABLE:
			*pValue = m_fogEnable ? 1 : 0;
			break;
		case D3DRS_FOGCOLOR:
			*pValue = m_fogColor;
			break;
		case D3DRS_FOGVERTEXMODE:
			*pValue = m_fogVertexMode;
			break;
		case D3DRS_FOGTABLEMODE:
			*pValue = m_fogTableMode;
			break;
		case D3DRS_FOGSTART:
			std::memcpy(pValue, &m_fogStart, sizeof(float));
			break;
		case D3DRS_FOGEND:
			std::memcpy(pValue, &m_fogEnd, sizeof(float));
			break;
		case D3DRS_FOGDENSITY:
			std::memcpy(pValue, &m_fogDensity, sizeof(float));
			break;
		case D3DRS_RANGEFOGENABLE:
			*pValue = m_rangeFogEnable ? 1 : 0;
			break;
		default:
			*pValue = 0;
			break;
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::SetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value)
{
	if (Stage < 8)
	{
		if (Type == D3DTSS_TEXTURETRANSFORMFLAGS)
		{
			m_texTransformFlags[Stage] = Value;
		}
		else if (Type == D3DTSS_TEXCOORDINDEX)
		{
			m_texCoordIndex[Stage] = Value;
		}
		else if (Type == D3DTSS_COLOROP)
		{
			m_texStageStates[Stage].colorOp = Value;
		}
		else if (Type == D3DTSS_COLORARG0)
		{
			m_texStageStates[Stage].colorArg0 = Value;
		}
		else if (Type == D3DTSS_COLORARG1)
		{
			m_texStageStates[Stage].colorArg1 = Value;
		}
		else if (Type == D3DTSS_COLORARG2)
		{
			m_texStageStates[Stage].colorArg2 = Value;
		}
		else if (Type == D3DTSS_ALPHAOP)
		{
			m_texStageStates[Stage].alphaOp = Value;
		}
		else if (Type == D3DTSS_ALPHAARG0)
		{
			m_texStageStates[Stage].alphaArg0 = Value;
		}
		else if (Type == D3DTSS_ALPHAARG1)
		{
			m_texStageStates[Stage].alphaArg1 = Value;
		}
		else if (Type == D3DTSS_ALPHAARG2)
		{
			m_texStageStates[Stage].alphaArg2 = Value;
		}
		else if (Type == D3DTSS_RESULTARG)
		{
			m_texStageStates[Stage].resultArg = Value;
		}
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::GetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD* pValue)
{
	if (!pValue) return E_INVALIDARG;
	if (Stage < 8)
	{
		if (Type == D3DTSS_TEXTURETRANSFORMFLAGS)
		{
			*pValue = m_texTransformFlags[Stage];
			return S_OK;
		}
		else if (Type == D3DTSS_TEXCOORDINDEX)
		{
			*pValue = m_texCoordIndex[Stage];
			return S_OK;
		}
		else if (Type == D3DTSS_COLOROP)
		{
			*pValue = m_texStageStates[Stage].colorOp;
			return S_OK;
		}
		else if (Type == D3DTSS_COLORARG0)
		{
			*pValue = m_texStageStates[Stage].colorArg0;
			return S_OK;
		}
		else if (Type == D3DTSS_COLORARG1)
		{
			*pValue = m_texStageStates[Stage].colorArg1;
			return S_OK;
		}
		else if (Type == D3DTSS_COLORARG2)
		{
			*pValue = m_texStageStates[Stage].colorArg2;
			return S_OK;
		}
		else if (Type == D3DTSS_ALPHAOP)
		{
			*pValue = m_texStageStates[Stage].alphaOp;
			return S_OK;
		}
		else if (Type == D3DTSS_ALPHAARG0)
		{
			*pValue = m_texStageStates[Stage].alphaArg0;
			return S_OK;
		}
		else if (Type == D3DTSS_ALPHAARG1)
		{
			*pValue = m_texStageStates[Stage].alphaArg1;
			return S_OK;
		}
		else if (Type == D3DTSS_ALPHAARG2)
		{
			*pValue = m_texStageStates[Stage].alphaArg2;
			return S_OK;
		}
		else if (Type == D3DTSS_RESULTARG)
		{
			*pValue = m_texStageStates[Stage].resultArg;
			return S_OK;
		}
	}
	*pValue = 0;
	return S_OK;
}

HRESULT IDirect3DDevice9::SetSamplerState(DWORD Stage, D3DSAMPLERSTATETYPE Type, DWORD Value)
{
	if (Stage < 8)
	{
		if (Type == D3DSAMP_ADDRESSU)
		{
			m_samplerStates[Stage].addressU = Value;
		}
		else if (Type == D3DSAMP_ADDRESSV)
		{
			m_samplerStates[Stage].addressV = Value;
		}
		else if (Type == D3DSAMP_MAGFILTER)
		{
			m_samplerStates[Stage].magFilter = Value;
		}
		else if (Type == D3DSAMP_MINFILTER)
		{
			m_samplerStates[Stage].minFilter = Value;
		}
		else if (Type == D3DSAMP_MIPFILTER)
		{
			m_samplerStates[Stage].mipFilter = Value;
		}
		else if (Type == D3DSAMP_BORDERCOLOR)
		{
			m_samplerStates[Stage].borderColor = Value;
		}
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::GetSamplerState(DWORD Stage, D3DSAMPLERSTATETYPE Type, DWORD* pValue)
{
	if (!pValue) return E_INVALIDARG;
	if (Stage < 8)
	{
		if (Type == D3DSAMP_ADDRESSU)
		{
			*pValue = m_samplerStates[Stage].addressU;
			return S_OK;
		}
		else if (Type == D3DSAMP_ADDRESSV)
		{
			*pValue = m_samplerStates[Stage].addressV;
			return S_OK;
		}
		else if (Type == D3DSAMP_MAGFILTER)
		{
			*pValue = m_samplerStates[Stage].magFilter;
			return S_OK;
		}
		else if (Type == D3DSAMP_MINFILTER)
		{
			*pValue = m_samplerStates[Stage].minFilter;
			return S_OK;
		}
		else if (Type == D3DSAMP_MIPFILTER)
		{
			*pValue = m_samplerStates[Stage].mipFilter;
			return S_OK;
		}
		else if (Type == D3DSAMP_BORDERCOLOR)
		{
			*pValue = m_samplerStates[Stage].borderColor;
			return S_OK;
		}
	}
	*pValue = 0;
	return S_OK;
}

HRESULT IDirect3DDevice9::SetLight(DWORD Index, const D3DLIGHT9* pLight)
{
	if (Index >= 8 || !pLight) return E_INVALIDARG;
	m_lights[Index] = *pLight;
	return S_OK;
}

HRESULT IDirect3DDevice9::GetLight(DWORD Index, D3DLIGHT9* pLight)
{
	if (Index >= 8 || !pLight) return E_INVALIDARG;
	*pLight = m_lights[Index];
	return S_OK;
}

HRESULT IDirect3DDevice9::LightEnable(DWORD Index, BOOL bEnable)
{
	if (Index >= 8) return E_INVALIDARG;
	m_lightEnabled[Index] = (bEnable != 0);
	return S_OK;
}

HRESULT IDirect3DDevice9::SetTexture(DWORD Stage, IDirect3DBaseTexture9* pTexture)
{
	if (Stage < 8)
	{
		m_boundTextures[Stage] = static_cast<IDirect3DTexture9*>(pTexture);
		RenderHandle handle{0, 0};
		if (m_boundTextures[Stage])
			handle = m_boundTextures[Stage]->GetTextureHandle();
		Backend().BindStageTexture(Stage, handle);
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::GetTexture(DWORD Stage, IDirect3DBaseTexture9** ppTexture)
{
	if (ppTexture && Stage < 8) *ppTexture = m_boundTextures[Stage];
	return S_OK;
}

HRESULT IDirect3DDevice9::DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount)
{
	if (m_renderTargetFailed) return E_FAIL;
	if (!m_streams[0].vb || !m_streams[0].vb->GetData()) return S_OK;

	UINT stride = m_streams[0].stride ? m_streams[0].stride : D3DXGetFVFVertexSize(m_fvf);
	if (!stride) stride = 24;
	const BYTE* vbData = (const BYTE*)m_streams[0].vb->GetData() + m_streams[0].offset;

	DrawCall call;
	FillRenderState(call.state);

	float primaryColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
	if (m_lighting && !(m_fvf & D3DFVF_DIFFUSE))
	{
		primaryColor[0] = m_material.Diffuse.r;
		primaryColor[1] = m_material.Diffuse.g;
		primaryColor[2] = m_material.Diffuse.b;
		primaryColor[3] = m_material.Diffuse.a;
	}
	if (!(m_fvf & D3DFVF_DIFFUSE))
	{
		float stageColor[4];
		if (ComputeUntexturedStage0Color(primaryColor, stageColor))
		{
			for (int i = 0; i < 4; ++i)
				primaryColor[i] = stageColor[i];
		}
	}

	call.primitiveType = (uint32_t)PrimitiveType;
	call.vertexData = vbData;
	call.stride = stride;
	call.fvf = m_fvf;
	call.startVertex = StartVertex;
	call.vertexCount = PrimitiveCountToVertexCount(PrimitiveType, PrimitiveCount);
	call.indexData = nullptr;
	call.indexCount = 0;
	call.index32 = false;
	call.baseVertex = 0;
	call.minVertexIndex = 0;
	call.numVertices = call.vertexCount;
	call.startIndex = 0;
	call.primitiveCount = PrimitiveCount;
	std::memcpy(call.primaryColor, primaryColor, sizeof(primaryColor));

	return Backend().Draw(call) ? S_OK : E_FAIL;
}

HRESULT IDirect3DDevice9::DrawIndexedPrimitive(D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex, UINT /*MinIndex*/, UINT NumVertices, UINT StartIndex, UINT PrimitiveCount)
{
	if (m_renderTargetFailed) return E_FAIL;
	if (!m_streams[0].vb || !m_pIndexBuffer) return S_OK;
	if (!m_streams[0].vb->GetData() || !m_pIndexBuffer->GetData()) return S_OK;

	UINT stride = m_streams[0].stride ? m_streams[0].stride : D3DXGetFVFVertexSize(m_fvf);
	if (!stride) stride = 24;
	const BYTE* vbData = (const BYTE*)m_streams[0].vb->GetData() + m_streams[0].offset + (BaseVertexIndex * stride);
	const WORD* ibData = (const WORD*)m_pIndexBuffer->GetData() + StartIndex;

	DrawCall call;
	FillRenderState(call.state);

	float primaryColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
	if (m_lighting && !(m_fvf & D3DFVF_DIFFUSE))
	{
		primaryColor[0] = m_material.Diffuse.r;
		primaryColor[1] = m_material.Diffuse.g;
		primaryColor[2] = m_material.Diffuse.b;
		primaryColor[3] = m_material.Diffuse.a;
	}
	if (!(m_fvf & D3DFVF_DIFFUSE))
	{
		float stageColor[4];
		if (ComputeUntexturedStage0Color(primaryColor, stageColor))
		{
			for (int i = 0; i < 4; ++i)
				primaryColor[i] = stageColor[i];
		}
	}

	call.primitiveType = (uint32_t)PrimitiveType;
	call.vertexData = vbData;
	call.stride = stride;
	call.fvf = m_fvf;
	call.startVertex = 0;
	call.vertexCount = PrimitiveCountToVertexCount(PrimitiveType, PrimitiveCount);
	call.indexData = ibData;
	call.indexCount = call.vertexCount;
	call.index32 = false;
	call.baseVertex = BaseVertexIndex;
	call.minVertexIndex = 0;
	call.numVertices = NumVertices;
	call.startIndex = StartIndex;
	call.primitiveCount = PrimitiveCount;
	std::memcpy(call.primaryColor, primaryColor, sizeof(primaryColor));

	return Backend().Draw(call) ? S_OK : E_FAIL;
}

HRESULT IDirect3DDevice9::DrawPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, const void* pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
	if (m_renderTargetFailed) return E_FAIL;
	if (!pVertexStreamZeroData) return S_OK;

	UINT stride = VertexStreamZeroStride ? VertexStreamZeroStride : D3DXGetFVFVertexSize(m_fvf);
	if (!stride) stride = 24;
	const BYTE* vbData = (const BYTE*)pVertexStreamZeroData;

	DrawCall call;
	FillRenderState(call.state);

	float primaryColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
	if (m_lighting && !(m_fvf & D3DFVF_DIFFUSE))
	{
		primaryColor[0] = m_material.Diffuse.r;
		primaryColor[1] = m_material.Diffuse.g;
		primaryColor[2] = m_material.Diffuse.b;
		primaryColor[3] = m_material.Diffuse.a;
	}
	if (!(m_fvf & D3DFVF_DIFFUSE))
	{
		float stageColor[4];
		if (ComputeUntexturedStage0Color(primaryColor, stageColor))
		{
			for (int i = 0; i < 4; ++i)
				primaryColor[i] = stageColor[i];
		}
	}

	call.primitiveType = (uint32_t)PrimitiveType;
	call.vertexData = vbData;
	call.stride = stride;
	call.fvf = m_fvf;
	call.startVertex = 0;
	call.vertexCount = PrimitiveCountToVertexCount(PrimitiveType, PrimitiveCount);
	call.indexData = nullptr;
	call.indexCount = 0;
	call.index32 = false;
	call.baseVertex = 0;
	call.minVertexIndex = 0;
	call.numVertices = call.vertexCount;
	call.startIndex = 0;
	call.primitiveCount = PrimitiveCount;
	std::memcpy(call.primaryColor, primaryColor, sizeof(primaryColor));

	return Backend().Draw(call) ? S_OK : E_FAIL;
}

HRESULT IDirect3DDevice9::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT /*MinVertexIndex*/, UINT NumVertexIndices, UINT PrimitiveCount, const void* pIndexData, D3DFORMAT IndexDataFormat, const void* pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
	if (m_renderTargetFailed) return E_FAIL;
	if (!pVertexStreamZeroData || !pIndexData) return S_OK;

	UINT stride = VertexStreamZeroStride ? VertexStreamZeroStride : D3DXGetFVFVertexSize(m_fvf);
	if (!stride) stride = 24;
	const BYTE* vbData = (const BYTE*)pVertexStreamZeroData;

	DrawCall call;
	FillRenderState(call.state);

	float primaryColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
	if (m_lighting && !(m_fvf & D3DFVF_DIFFUSE))
	{
		primaryColor[0] = m_material.Diffuse.r;
		primaryColor[1] = m_material.Diffuse.g;
		primaryColor[2] = m_material.Diffuse.b;
		primaryColor[3] = m_material.Diffuse.a;
	}
	if (!(m_fvf & D3DFVF_DIFFUSE))
	{
		float stageColor[4];
		if (ComputeUntexturedStage0Color(primaryColor, stageColor))
		{
			for (int i = 0; i < 4; ++i)
				primaryColor[i] = stageColor[i];
		}
	}

	call.primitiveType = (uint32_t)PrimitiveType;
	call.vertexData = vbData;
	call.stride = stride;
	call.fvf = m_fvf;
	call.startVertex = 0;
	call.vertexCount = PrimitiveCountToVertexCount(PrimitiveType, PrimitiveCount);
	call.indexData = pIndexData;
	call.indexCount = call.vertexCount;
	call.index32 = (IndexDataFormat == D3DFMT_INDEX32);
	call.baseVertex = 0;
	call.minVertexIndex = 0;
	call.numVertices = NumVertexIndices;
	call.startIndex = 0;
	call.primitiveCount = PrimitiveCount;
	std::memcpy(call.primaryColor, primaryColor, sizeof(primaryColor));

	return Backend().Draw(call) ? S_OK : E_FAIL;
}

#endif // OPENMT2_RENDERER_GL || OPENMT2_RENDERER_VK || OPENMT2_RENDERER_GLES
