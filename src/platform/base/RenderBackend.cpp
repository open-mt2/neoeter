// Backend selection.
//
// The backend is chosen at configure time: one binary per backend, no runtime
// #if maze. OPENMT2_RENDERER_GL selects the desktop OpenGL backend,
// OPENMT2_RENDERER_VK the Vulkan backend, OPENMT2_RENDERER_GLES the OpenGL ES 3
// backend; the build defines exactly one.

#include <Neoeter/Platform/RenderBackend.h>

namespace
{
	int gs_lightingDisabledDepth = 0;
}

void Platform_PushLightingDisabled()
{
	++gs_lightingDisabledDepth;
}

void Platform_PopLightingDisabled()
{
	if (gs_lightingDisabledDepth > 0)
		--gs_lightingDisabledDepth;
}

bool Platform_IsLightingDisabled()
{
	return gs_lightingDisabledDepth > 0;
}

#if defined(OPENMT2_RENDERER_GL)

#include "backends/gl/GLRenderBackend.h"

static eterbase::gl::GLRenderBackend* gs_renderBackend = nullptr;

IRenderBackend& Platform_GetRenderBackend()
{
	// GL state is process-wide, so the backend is too. Construction performs no
	// GL call, which keeps headless tests that never draw independent of a
	// context.
	if (!gs_renderBackend)
		gs_renderBackend = new eterbase::gl::GLRenderBackend();
	return *gs_renderBackend;
}

void Platform_ResetRenderBackend()
{
	delete gs_renderBackend;
	gs_renderBackend = nullptr;
}

#elif defined(OPENMT2_RENDERER_VK)

#include "backends/vk/VulkanRenderBackend.h"

static eterbase::vk::VulkanRenderBackend* gs_renderBackend = nullptr;

IRenderBackend& Platform_GetRenderBackend()
{
	if (!gs_renderBackend)
		gs_renderBackend = new eterbase::vk::VulkanRenderBackend();
	return *gs_renderBackend;
}

void Platform_ResetRenderBackend()
{
	delete gs_renderBackend;
	gs_renderBackend = nullptr;
}

#elif defined(OPENMT2_RENDERER_GLES)

#include "backends/gles/GLESRenderBackend.h"

static eterbase::gles::GLESRenderBackend* gs_renderBackend = nullptr;

IRenderBackend& Platform_GetRenderBackend()
{
	if (!gs_renderBackend)
		gs_renderBackend = new eterbase::gles::GLESRenderBackend();
	return *gs_renderBackend;
}

void Platform_ResetRenderBackend()
{
	delete gs_renderBackend;
	gs_renderBackend = nullptr;
}

#endif // OPENMT2_RENDERER_GL || OPENMT2_RENDERER_VK || OPENMT2_RENDERER_GLES
