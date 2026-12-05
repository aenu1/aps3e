#pragma once

#include "swapchain_core.h"

extern VkInstance vk_instance;

namespace vk
{
#if defined(ANDROID)
	using swapchain_ANDROID = native_swapchain_base;
	using swapchain_NATIVE = swapchain_ANDROID;

	[[maybe_unused]] static
	VkSurfaceKHR make_WSI_surface(VkInstance /*instance*/, display_handle_t window_handle, WSI_config* /*config*/)
	{
		VkSurfaceKHR result = VK_NULL_HANDLE;

		if (vk::mesa_headless_surface_mode())
		{
			// mali(panvk)等Mesa驱动无android WSI:用headless surface让渲染管线可跑(帧不上屏)
			auto create_headless_surface = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
				_vkGetInstanceProcAddr(vk_instance, "vkCreateHeadlessSurfaceEXT"));
			if (!create_headless_surface)
				return VK_NULL_HANDLE;  // 外层create_swapchain的检查点会显示surface为空
			VkHeadlessSurfaceCreateInfoEXT create_info = {};
			create_info.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
			CHECK_RESULT(create_headless_surface(vk_instance, &create_info, nullptr, &result));
			return result;
		}

		VkAndroidSurfaceCreateInfoKHR createInfo = {};
		createInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
		createInfo.window = std::get<ANativeWindow *>(window_handle);

		CHECK_RESULT(_vkCreateAndroidSurfaceKHR(vk_instance, &createInfo, nullptr, &result));
		return result;
	}
#endif
}
