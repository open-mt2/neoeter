#include "support/OffscreenVK.h"

#include <Neoeter/Platform/RenderBackend.h>

#include <cstdint>
#include <vector>

namespace render
{

	OffscreenVK::OffscreenVK() = default;

	OffscreenVK::~OffscreenVK()
	{
		Destroy();
	}

	bool OffscreenVK::Create(int width, int height, std::string* error)
	{
		if (width <= 0 || height <= 0)
		{
			if (error)
				*error = "invalid offscreen target size";
			return false;
		}

		// Caps() forces the backend to create its Vulkan device.
		const RenderCaps caps = Platform_GetRenderBackend().Caps();
		if (caps.maxTextureSize == 0)
		{
			if (error)
				*error = "Vulkan backend failed to initialize";
			return false;
		}

		m_width = width;
		m_height = height;
		m_renderer = "Vulkan (offscreen)";
		return true;
	}

	void OffscreenVK::Destroy()
	{
		m_width = 0;
		m_height = 0;
		m_renderer.clear();
	}

	bool OffscreenVK::Capture(Image* image, std::string* error)
	{
		if (!image || m_width <= 0 || m_height <= 0)
		{
			if (error)
				*error = "offscreen target is not initialized";
			return false;
		}

		std::vector<uint32_t> argb(static_cast<std::size_t>(m_width) * m_height);
		if (!Platform_GetRenderBackend().Readback(0, 0, static_cast<uint32_t>(m_width),
												  static_cast<uint32_t>(m_height), argb.data()))
		{
			if (error)
				*error = "Vulkan readback failed";
			return false;
		}

		// Readback returns raw bottom-up rows (GL convention, like glReadPixels);
		// the PNG writer expects top-down, so flip the rows.
		image->width = m_width;
		image->height = m_height;
		image->rgba.resize(argb.size() * 4);
		const std::size_t rowBytes = static_cast<std::size_t>(m_width) * 4;
		for (int y = 0; y < m_height; ++y)
		{
			const uint32_t* source = argb.data() + static_cast<std::size_t>(m_height - 1 - y) * m_width;
			uint8_t* dest = image->rgba.data() + static_cast<std::size_t>(y) * rowBytes;
			for (int x = 0; x < m_width; ++x)
			{
				const uint32_t pixel = source[x];
				dest[x * 4 + 0] = static_cast<uint8_t>((pixel >> 16) & 0xFF);
				dest[x * 4 + 1] = static_cast<uint8_t>((pixel >> 8) & 0xFF);
				dest[x * 4 + 2] = static_cast<uint8_t>(pixel & 0xFF);
				dest[x * 4 + 3] = static_cast<uint8_t>((pixel >> 24) & 0xFF);
			}
		}
		return image->Valid();
	}

} // namespace render
