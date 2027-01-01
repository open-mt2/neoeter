// ============================================================================
// test_render_caps.cpp - renderer capability honesty
// ============================================================================
// The D3D9 façade and the engine may query IRenderBackend::Caps() to decide
// which fixed-function states are available. This test pins what each backend
// actually implements today:
//   - stencil buffers are never allocated (depth16 on GL/GLES, D32_SFLOAT on
//     Vulkan) and the seam carries no stencil test state, so twoSidedStencil
//     must be false everywhere (it used to be true on GL);
//   - separate alpha blend is not in the seam: separateAlphaBlend false;
//   - D3DFILL_WIREFRAME/POINT support is reported truthfully (GL true;
//     GLES false: OpenGL ES has no polygon mode);
//   - fixedFunction: GL true (native fixed-function pipeline), shader-based
//     backends false.
// Caps are also printed so the evidence run keeps the full struct.

#include <Neoeter/Platform/RenderBackend.h>

#if defined(OPENMT2_RENDERER_VK)
#include <support/OffscreenVK.h>
#elif defined(OPENMT2_RENDERER_GLES)
#include <support/OffscreenGL.h>
#else
#include <support/OffscreenGL.h>
#endif
#include <support/TestAssert.h>

#include <cstdio>
#include <string>

int main()
{
	// Same offscreen harness as test_render_golden: the GL/GLES backends need
	// the surfaceless EGL context, the Vulkan backend its offscreen device.
#if defined(OPENMT2_RENDERER_VK)
	render::OffscreenVK target;
#else
	render::OffscreenGL target;
#endif
	std::string error;
	if (!target.Create(16, 16, &error))
	{
		std::fprintf(stderr, "[FAIL] cannot create the offscreen target: %s\n", error.c_str());
		return 1;
	}

	IRenderBackend& backend = Platform_GetRenderBackend();
	const RenderCaps caps = backend.Caps();
	std::printf("[info] caps maxTextureSize=%u dxt1=%d dxt5=%d twoSidedStencil=%d "
				"separateAlphaBlend=%d fixedFunction=%d fillModeNonSolid=%d\n",
				caps.maxTextureSize, (int)caps.dxt1, (int)caps.dxt5, (int)caps.twoSidedStencil,
				(int)caps.separateAlphaBlend, (int)caps.fixedFunction, (int)caps.fillModeNonSolid);

	TEST_SECTION("caps: texture limits and DXT");
	TEST_ASSERT(caps.maxTextureSize >= 2048);
	TEST_ASSERT(caps.dxt1 == caps.dxt5);

	TEST_SECTION("caps: no stencil storage and no separate alpha blend anywhere");
	TEST_ASSERT(!caps.twoSidedStencil);
	TEST_ASSERT(!caps.separateAlphaBlend);

	TEST_SECTION("caps: fill mode support matches the API");
#if defined(OPENMT2_RENDERER_GLES)
	TEST_ASSERT(!caps.fillModeNonSolid); // ES has no polygon mode
	TEST_ASSERT(!caps.fixedFunction);
#elif defined(OPENMT2_RENDERER_VK)
	TEST_ASSERT(!caps.fixedFunction);
	// fillModeNonSolid mirrors VkPhysicalDeviceFeatures::fillModeNonSolid: the
	// pinned lavapipe test device supports it (the fill_wireframe scene draws
	// real edges on it).
	TEST_ASSERT(caps.fillModeNonSolid);
#else
	TEST_ASSERT(caps.fillModeNonSolid); // glPolygonMode(LINE/POINT)
	TEST_ASSERT(caps.fixedFunction);   // the fixed-function reference
#endif

	target.Destroy();
	TEST_PASS("caps are truthful and consistent with the implemented states");
	return 0;
}
