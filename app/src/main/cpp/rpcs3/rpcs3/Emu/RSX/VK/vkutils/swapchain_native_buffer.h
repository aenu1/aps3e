#pragma once

// Android专用:基于VK_ANDROID_native_buffer的交换链实现(方案B)
//
// 背景:mali-panvk等Mesa驱动不提供VK_KHR_swapchain(android上WSI本是系统loader
// 实现的),本类在进程内复刻AOSP loader(frameworks/native/vulkan)的swapchain
// 逻辑:SurfaceView的ANativeWindow -> dequeueBuffer取得gralloc缓冲 ->
// vkCreateImage挂VkNativeBufferANDROID -> acquire/release经驱动的
// vkAcquireImageANDROID/vkQueueSignalReleaseImageANDROID传递fence ->
// queueBuffer上屏。对RPCS3其余代码表现为一个普通的swapchain_base。
// 契约定义与驱动侧(mesa src/vulkan/runtime/vk_android.c,spec version 11)对齐。

#ifdef ANDROID

#include "swapchain_core.h"
#include <android/native_window.h>

namespace vk
{
	// VK_ANDROID_native_buffer 契约(隐藏扩展,公共头不提供,按驱动侧定义复刻)
	namespace nbapi
	{
		// sType = 1000000000 + 1000*(扩展号11-1) + 0,与mesa vk_android_native_buffer.h一致
		constexpr VkStructureType STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID = static_cast<VkStructureType>(1000010000);
		constexpr const char* EXTENSION_NAME = "VK_ANDROID_native_buffer";

		// ANativeWindowBuffer的稳定ABI布局(system/window.h,NDK不公开定义)
		// 注意:开头是56字节的android_native_base_t(magic/version/引用计数),
		// 然后才是width等字段
		struct anb
		{
			// android_native_base_t common
			int cb_magic;
			int cb_version;
			void* cb_reserved[4];
			void (*cb_incRef)(void*);
			void (*cb_decRef)(void*);
			// ANativeWindowBuffer本体
			int width;
			int height;
			int stride;
			int format;             // HAL像素格式
			int usage_deprecated;   // @72,旧32位usage
			void* reserved[1];      // @80,uintptr_t占位(现代布局在usage之前)
			u64 usage;              // @88,真正的64位gralloc用量
			const void* handle;     // @96,gralloc buffer_handle_t
			void* reserved_proc[7];
		};

		// ANativeWindow的稳定ABI布局(到perform为止,system/window.h)
		// 仅用于调用perform(NATIVE_WINDOW_API_CONNECT),即AOSP loader在
		// vkCreateSwapchainKHR前完成的GPU API连接;不连接则dequeueBuffer返回EACCES
		struct anw
		{
			// android_native_base_t common
			int magic;
			int version;
			void* reserved[4];
			void (*incRef)(void*);
			void (*decRef)(void*);
			// ANativeWindow本体
			const u32 flags;
			const int minSwapInterval;
			const int maxSwapInterval;
			const float xdpi;
			const float ydpi;
			intptr_t oem[4];
			int (*setSwapInterval)(anw*, int);
			int (*dequeueBuffer_DEPRECATED)(anw*, void**);
			int (*lockBuffer_DEPRECATED)(anw*, void*);
			int (*queueBuffer_DEPRECATED)(anw*, void*);
			int (*query)(const anw*, int, int*);
			int (*perform)(anw*, int, ...);
		};

		// system/window.h 的perform命令码与API类型。
		// vulkan与EGL共用GPU生产者槽位(AOSP loader即以NATIVE_WINDOW_API_EGL连接),
		// 本平台头文件定义: EGL=1, CPU=2, MEDIA=3, CAMERA=4(0无效,实测返回EINVAL)
		constexpr int NATIVE_WINDOW_API_CONNECT = 13;
		constexpr int NATIVE_WINDOW_API_DISCONNECT = 14;
		constexpr int NATIVE_WINDOW_API_EGL = 1;
		constexpr int NATIVE_WINDOW_SET_USAGE = 6;
		constexpr int NATIVE_WINDOW_SET_USAGE64 = 30;

		// gralloc用量位(system/hardware/gralloc.h)。MTK分配器对纯GPU缓冲返回AFBC,
		// 必须带composer(或CPU)用量才分配线性缓冲,否则panvk按线性导入会花屏
		constexpr u64 GRALLOC_USAGE_HW_TEXTURE = 0x100;
		constexpr u64 GRALLOC_USAGE_HW_RENDER = 0x200;
		constexpr u64 GRALLOC_USAGE_HW_COMPOSER = 0x800;
		constexpr u64 GRALLOC_USAGE_HW_FRAMEBUFFER = 0x800;
		constexpr u64 GRALLOC_USAGE_SW_READ_RARELY = 0x2;
		constexpr u64 GRALLOC_USAGE_SW_WRITE_RARELY = 0x20;
		constexpr u64 MALI_GRALLOC_USAGE_NO_AFBC = 1ull << 29;

		// VkNativeBufferANDROID(spec version 11的字段集合;驱动侧只读handle/stride/format)
		struct native_buffer_android
		{
			VkStructureType sType;
			const void* pNext;
			const void* handle;
			int stride;
			int format;
			int usage;
			u64 consumer;   // usage2,已废弃
			u64 producer;   // usage2,已废弃
			u64 usage3;
			void* ahb;
		};

		using PFN_vkAcquireImageANDROID = VkResult(VKAPI_PTR*)(VkDevice, VkImage, int, VkSemaphore, VkFence);
		using PFN_vkQueueSignalReleaseImageANDROID = VkResult(VKAPI_PTR*)(VkQueue, u32, const VkSemaphore*, VkImage, int*);
		using PFN_vkGetSwapchainGrallocUsageANDROID = VkResult(VKAPI_PTR*)(VkDevice, VkFormat, VkImageUsageFlags, int*);
		using PFN_vkGetSwapchainGrallocUsage2ANDROID = VkResult(VKAPI_PTR*)(VkDevice, VkFormat, VkImageUsageFlags, u32, u64*, u64*);
	}

	class swapchain_native_buffer : public WSI_swapchain_base
	{
		ANativeWindow* m_window = nullptr;
		bool m_window_acquired = false;
		bool m_api_connected = false;

		// 交换链图像槽位:buffer在应用手里(dequeued)且未被acquire时可供渲染
		struct image_state_t
		{
			VkImage value = VK_NULL_HANDLE;
			nbapi::anb* buffer = nullptr;   // 最近一次dequeue到的ANativeWindowBuffer
			int fence_fd = -1;              // dequeue返回的fence,acquire时交驱动接管
			bool dequeued = false;          // buffer当前在应用手里
			bool acquired = false;          // 已交给RPCS3帧上下文
		};
		std::vector<image_state_t> m_images;

		nbapi::PFN_vkAcquireImageANDROID _vkAcquireImageANDROID = nullptr;
		nbapi::PFN_vkQueueSignalReleaseImageANDROID _vkQueueSignalReleaseImageANDROID = nullptr;
		nbapi::PFN_vkGetSwapchainGrallocUsageANDROID _vkGetSwapchainGrallocUsageANDROID = nullptr;
		nbapi::PFN_vkGetSwapchainGrallocUsage2ANDROID _vkGetSwapchainGrallocUsage2ANDROID = nullptr;

		// dequeue一个buffer(按指针识别复用已有VkImage),返回槽位下标,失败返回-1
		int dequeue_image();
		void destroy_images();
		static int hal_format_of(VkFormat format);

	public:
		swapchain_native_buffer(physical_device& gpu, display_handle_t window_handle);
		~swapchain_native_buffer() override;

		void create(display_handle_t& handle) override;
		void destroy(bool full = true) override;
		using WSI_swapchain_base::init;
		bool init() override;

		VkResult acquire_next_swapchain_image(VkSemaphore semaphore, u64 timeout, u32* result) override;
		VkResult present(VkSemaphore semaphore, u32 image) override;

		void end_frame(command_buffer& /*cmd*/, u32 /*index*/) override
		{}

		VkImage get_image(u32 index) override
		{
			return swapchain_images[index].value;
		}

		VkImageLayout get_optimal_present_layout() const override
		{
			return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		}

		// 纯显示用量(composer+framebuffer)缓冲扫描出原点与渲染原点一致,无需翻转。
		// (曾用CPU用量缓冲需翻转,但其被CPU缓存导致GPU写不刷主存→周期黑屏/颜色错,已弃用)
		bool present_flips_y() const override
		{
			return false;
		}

	protected:
		void init_swapchain_images(render_device& dev, u32 preferred_count) override;
	};
}

#endif // ANDROID
