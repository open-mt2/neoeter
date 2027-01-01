#pragma once

// ============================================================================
// OffscreenVK.h - offscreen target for the headless render goldens (Vulkan)
// ============================================================================
// The Vulkan backend owns its offscreen colour/depth images and exposes them
// through IRenderBackend::Readback(); this helper only drives the size and
// converts the readback into the top-down RGBA image the PNG writer expects.

#include <string>

#include "support/Png.h"

namespace render
{

	class OffscreenVK
	{
		public:
			OffscreenVK();
			~OffscreenVK();

			OffscreenVK(const OffscreenVK&) = delete;
			OffscreenVK& operator=(const OffscreenVK&) = delete;

			bool Create(int width, int height, std::string* error);
			void Destroy();

			bool Capture(Image* image, std::string* error);

			int Width() const { return m_width; }
			int Height() const { return m_height; }
			const std::string& Renderer() const { return m_renderer; }

		private:
			int m_width = 0;
			int m_height = 0;
			std::string m_renderer;
	};

} // namespace render
