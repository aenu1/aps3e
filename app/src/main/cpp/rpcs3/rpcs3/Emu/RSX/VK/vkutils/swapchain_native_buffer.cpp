// Android专用:基于VK_ANDROID_native_buffer的交换链实现,见swapchain_native_buffer.h
#include "stdafx.h"

#ifdef ANDROID

#include "swapchain_native_buffer.h"

#include <dlfcn.h>
#include <unistd.h>
#include <cerrno>

namespace vk
{
	namespace
	{
		// 图像用途与RPCS3的WSI交换链保持一致(渲染目标+拷贝目标)
		constexpr VkImageUsageFlags SWAPCHAIN_IMAGE_USAGE =
			VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

		// GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE,驱动无usage查询时的兜底
		constexpr u64 GRALLOC_USAGE_FALLBACK = 0x100 | 0x1;

		// NDK未公开的ANativeWindow缓冲队列API(设备/system/lib64/libnativewindow.so有导出),
		// 运行时dlsym解析;AOSP loader即经此路径驱动BufferQueue
		int (*anw_dequeueBuffer)(ANativeWindow*, nbapi::anb**, int*) = nullptr;
		int (*anw_queueBuffer)(ANativeWindow*, nbapi::anb*, int) = nullptr;
		int (*anw_cancelBuffer)(ANativeWindow*, nbapi::anb*, int) = nullptr;
		int (*anw_setSwapInterval)(ANativeWindow*, int) = nullptr;
		void (*anw_setUsage)(ANativeWindow*, uint64_t) = nullptr;

		bool load_anw_api()
		{
			if (anw_dequeueBuffer)
				return true;

			void* handle = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
			if (!handle)
			{
				rsx_log.error("native buffer swapchain: dlopen libnativewindow.so failed (%s)", dlerror());
				return false;
			}

			anw_dequeueBuffer = reinterpret_cast<decltype(anw_dequeueBuffer)>(dlsym(handle, "ANativeWindow_dequeueBuffer"));
			anw_queueBuffer = reinterpret_cast<decltype(anw_queueBuffer)>(dlsym(handle, "ANativeWindow_queueBuffer"));
			anw_cancelBuffer = reinterpret_cast<decltype(anw_cancelBuffer)>(dlsym(handle, "ANativeWindow_cancelBuffer"));
			anw_setSwapInterval = reinterpret_cast<decltype(anw_setSwapInterval)>(dlsym(handle, "ANativeWindow_setSwapInterval"));
			anw_setUsage = reinterpret_cast<decltype(anw_setUsage)>(dlsym(handle, "ANativeWindow_setUsage"));

			if (!anw_dequeueBuffer || !anw_queueBuffer || !anw_cancelBuffer || !anw_setSwapInterval || !anw_setUsage)
			{
				rsx_log.error("native buffer swapchain: libnativewindow.so lacks buffer queue API");
				return false;
			}
			return true;
		}

		// 按图形+计算能力挑选队列族
		u32 pick_queue_family(physical_device& gpu, VkQueueFlags desired)
		{
			const u32 count = gpu.get_queue_count();
			u32 fallback = umax;
			for (u32 i = 0; i < count; ++i)
			{
				const auto flags = gpu.get_queue_properties(i).queueFlags;
				if ((flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
					return i;
				if (fallback == umax && (flags & desired) == desired)
					fallback = i;
			}
			ensure(fallback != umax, "no usable queue family");
			return fallback;
		}
	}

	swapchain_native_buffer::swapchain_native_buffer(physical_device& gpu, display_handle_t window_handle_)
		: WSI_swapchain_base(gpu,
			pick_queue_family(gpu, VK_QUEUE_GRAPHICS_BIT),      // present队列:本交换链经queueBuffer上屏,用图形队列
			pick_queue_family(gpu, VK_QUEUE_GRAPHICS_BIT),
			pick_queue_family(gpu, VK_QUEUE_TRANSFER_BIT),
			VK_FORMAT_R8G8B8A8_UNORM)   // RGBA:与游戏RSX渲染字节序一致;panvk blit不做RGBA->BGRA swizzle,用BGRA会R/B互换
	{
		window_handle = window_handle_;

		// 驱动侧native buffer入口(设备级,经vkGetDeviceProcAddr解析)
		_vkAcquireImageANDROID = reinterpret_cast<nbapi::PFN_vkAcquireImageANDROID>(_vkGetDeviceProcAddr(dev, "vkAcquireImageANDROID"));
		_vkQueueSignalReleaseImageANDROID = reinterpret_cast<nbapi::PFN_vkQueueSignalReleaseImageANDROID>(_vkGetDeviceProcAddr(dev, "vkQueueSignalReleaseImageANDROID"));
		_vkGetSwapchainGrallocUsageANDROID = reinterpret_cast<nbapi::PFN_vkGetSwapchainGrallocUsageANDROID>(_vkGetDeviceProcAddr(dev, "vkGetSwapchainGrallocUsageANDROID"));
		_vkGetSwapchainGrallocUsage2ANDROID = reinterpret_cast<nbapi::PFN_vkGetSwapchainGrallocUsage2ANDROID>(_vkGetDeviceProcAddr(dev, "vkGetSwapchainGrallocUsage2ANDROID"));

		m_window = std::get<ANativeWindow*>(window_handle_);
		if (m_window)
		{
			ANativeWindow_acquire(m_window);
			m_window_acquired = true;
		}

		rsx_log.notice("native buffer swapchain: acquire=%p release=%p usage2=%p",
			reinterpret_cast<void*>(_vkAcquireImageANDROID),
			reinterpret_cast<void*>(_vkQueueSignalReleaseImageANDROID),
			reinterpret_cast<void*>(_vkGetSwapchainGrallocUsage2ANDROID));
	}

	swapchain_native_buffer::~swapchain_native_buffer()
	{
		destroy(false);
	}

	int swapchain_native_buffer::hal_format_of(VkFormat format)
	{
		// WINDOW_FORMAT_RGBA_8888=1 / BGRA_8888=2,按内存字节序对应
		switch (format)
		{
		case VK_FORMAT_R8G8B8A8_UNORM:
		case VK_FORMAT_R8G8B8A8_SRGB:
			return 1;
		case VK_FORMAT_B8G8R8A8_UNORM:
		case VK_FORMAT_B8G8R8A8_SRGB:
		default:
			return 2;
		}
	}

	int swapchain_native_buffer::dequeue_image()
	{
		nbapi::anb* buffer = nullptr;
		int fence_fd = -1;
		const int deque_rc = anw_dequeueBuffer(m_window, &buffer, &fence_fd);
		if (deque_rc != 0 || !buffer)
		{
			if (fence_fd >= 0)
				close(fence_fd);
			rsx_log.error("native buffer swapchain: dequeueBuffer rc=%d", deque_rc);
			return -1;
		}

		// BufferQueue按指针复用缓冲:已见过的buffer沿用其VkImage,只更新fence
		for (u32 i = 0; i < m_images.size(); ++i)
		{
			if (m_images[i].buffer == buffer)
			{
				auto& s = m_images[i];
				if (s.fence_fd >= 0)
					close(s.fence_fd);
				s.fence_fd = fence_fd;
				s.dequeued = true;
				s.acquired = false;
				return static_cast<int>(i);
			}
		}

		// 新buffer:创建绑定的VkImage(驱动侧自动导入gralloc内存)
		rsx_log.notice("native buffer swapchain: dequeued anb=%p %dx%d stride=%d fmt=%d usage=0x%llx handle=%p",
			reinterpret_cast<void*>(buffer), buffer->width, buffer->height, buffer->stride, buffer->format,
			static_cast<unsigned long long>(buffer->usage), buffer->handle);
		nbapi::native_buffer_android nb = {};
		nb.sType = nbapi::STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID;
		nb.handle = buffer->handle;
		nb.stride = buffer->stride;
		nb.format = buffer->format;
		nb.usage = static_cast<int>(buffer->usage);
		nb.usage3 = buffer->usage;

		VkImageCreateInfo create_info = {};
		create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		create_info.pNext = &nb;
		create_info.imageType = VK_IMAGE_TYPE_2D;
		create_info.format = m_surface_format;
		create_info.extent = { m_width, m_height, 1 };
		create_info.mipLevels = 1;
		create_info.arrayLayers = 1;
		create_info.samples = VK_SAMPLE_COUNT_1_BIT;
		create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
		create_info.usage = SWAPCHAIN_IMAGE_USAGE;
		create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		VkImage image = VK_NULL_HANDLE;
		if (_vkCreateImage(dev, &create_info, nullptr, &image) != VK_SUCCESS)
		{
			if (fence_fd >= 0)
				close(fence_fd);
			anw_cancelBuffer(m_window, buffer, -1);
			rsx_log.error("native buffer swapchain: vkCreateImage(native buffer) failed");
			return -1;
		}

		m_images.push_back({ image, buffer, fence_fd, true, false });

		// 关键:同步登记到基类的swapchain_images,flip经get_image(index)取像;
		// 漏加会导致下标越界读到野指针,vkCreateImageView在驱动内崩溃
		swapchain_image_WSI registered = {};
		registered.value = image;
		swapchain_images.push_back(registered);

		return static_cast<int>(m_images.size() - 1);
	}

	void swapchain_native_buffer::destroy_images()
	{
		for (auto& s : m_images)
		{
			if (s.value)
				_vkDestroyImage(dev, s.value, nullptr);
			if (s.dequeued && s.buffer)
				anw_cancelBuffer(m_window, s.buffer, -1);
			if (s.fence_fd >= 0)
				close(s.fence_fd);
		}
		m_images.clear();
		swapchain_images.clear();
	}

	void swapchain_native_buffer::init_swapchain_images(render_device& /*dev*/, u32 /*preferred_count*/)
	{
		swapchain_images.resize(m_images.size());
		for (u32 i = 0; i < m_images.size(); ++i)
			swapchain_images[i].value = m_images[i].value;
	}

	bool swapchain_native_buffer::init()
	{
		if (!m_window || m_width == 0 || m_height == 0 || !_vkQueueSignalReleaseImageANDROID)
			return false;

		if (!load_anw_api())
			return false;

		// 尺寸/格式变化时重建
		destroy_images();

		// gralloc用量协商:告知驱动交换链图像用途,取得缓冲分配所需的usage
		u64 usage64 = GRALLOC_USAGE_FALLBACK;
		if (_vkGetSwapchainGrallocUsage2ANDROID)
		{
			u64 consumer = 0, producer = 0;
			if (_vkGetSwapchainGrallocUsage2ANDROID(dev, m_surface_format, SWAPCHAIN_IMAGE_USAGE, 0, &consumer, &producer) == VK_SUCCESS)
				usage64 = consumer | producer;
		}
		else if (_vkGetSwapchainGrallocUsageANDROID)
		{
			int usage32 = 0;
			if (_vkGetSwapchainGrallocUsageANDROID(dev, m_surface_format, SWAPCHAIN_IMAGE_USAGE, &usage32) == VK_SUCCESS)
				usage64 = static_cast<u64>(static_cast<s64>(usage32)); // AOSP约定:gralloc0 usage符号扩展到64位
		}

		// MTK(Helio G85)分配器:GPU用量(HW_RENDER/TEXTURE)→AFBC压缩(花屏);CPU用量(SW_*)
		// →线性但被CPU缓存(GPU写留GPU cache,合成器读主存→周期黑屏/颜色错)。
		// 故只用纯显示用量composer+framebuffer+NO_AFBC,不带GPU/CPU位:线性且非缓存。
		// GPU仍可经VkImage的COLOR_ATTACHMENT用途渲染(gralloc用量只决定分配布局/缓存属性)
		usage64 = nbapi::GRALLOC_USAGE_HW_COMPOSER | nbapi::GRALLOC_USAGE_HW_FRAMEBUFFER |
			nbapi::MALI_GRALLOC_USAGE_NO_AFBC;
		rsx_log.notice("native buffer swapchain: request gralloc usage=0x%llx", static_cast<unsigned long long>(usage64));

		auto* w = reinterpret_cast<nbapi::anw*>(m_window);
		// connect前先设usage:部分BufferQueue实现在connect时锁存用量
		anw_setUsage(m_window, usage64);
		w->perform(w, nbapi::NATIVE_WINDOW_SET_USAGE, static_cast<int>(usage64));
		w->perform(w, nbapi::NATIVE_WINDOW_SET_USAGE64, usage64);

		// 以GPU API身份连接BufferQueue(AOSP loader在swapchain创建时同样操作),
		// 否则dequeueBuffer会被拒绝(EACCES)
		if (!m_api_connected)
		{
			const int rc = w->perform(w, nbapi::NATIVE_WINDOW_API_CONNECT, nbapi::NATIVE_WINDOW_API_EGL);
			rsx_log.notice("native buffer swapchain: API_CONNECT rc=%d magic=0x%x", rc, static_cast<unsigned>(w->magic));
			if (rc != 0)
			{
				rsx_log.error("native buffer swapchain: NATIVE_WINDOW_API_CONNECT failed (%d)", rc);
				return false;
			}
			m_api_connected = true;
		}

		// connect后再设一次,覆盖可能的默认值
		anw_setUsage(m_window, usage64);
		w->perform(w, nbapi::NATIVE_WINDOW_SET_USAGE, static_cast<int>(usage64));
		w->perform(w, nbapi::NATIVE_WINDOW_SET_USAGE64, usage64);
		const int geom_rc = ANativeWindow_setBuffersGeometry(m_window, static_cast<int32_t>(m_width), static_cast<int32_t>(m_height), hal_format_of(m_surface_format));
		rsx_log.notice("native buffer swapchain: setBuffersGeometry rc=%d", geom_rc);
		const int si_rc = anw_setSwapInterval(m_window, 1);
		rsx_log.notice("native buffer swapchain: setSwapInterval(1) rc=%d", si_rc);
		// 修复G715周期黑屏:显示动态切刷新率(60/90/120/144Hz)致ANB非阻塞present缓冲欠载黑屏。
		// 设帧率提示=120锁定显示刷新率,与帧限Auto(=显示刷新率)的呈现率匹配,避免切换欠载。
		{
			using PFN_setFrameRate = void(*)(ANativeWindow*, float, int8_t, int8_t);
			auto p_setFrameRate = reinterpret_cast<PFN_setFrameRate>(dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate"));
			if (p_setFrameRate)
			{
				// compatibility=1(FIXED_SOURCE):告知SF源帧率固定,锁定匹配刷新率不动态降频
				p_setFrameRate(m_window, 120.0f, 1, 0);
				rsx_log.notice("native buffer swapchain: setFrameRate=120 fixed-source");
			}
		}
		// 上下颠倒由VKPresent的源图翻转blit纠正(present_flips_y),
		// BLAST不支持NATIVE_WINDOW_SET_BUFFERS_TRANSFORM(返回ENOSYS),故不走transform

		// 预取3个缓冲建立图像池(三缓冲;实测四缓冲预取过多反致SF缺缓冲黑屏加重)
		for (int i = 0; i < 3; ++i)
		{
			if (dequeue_image() < 0)
				return false;
		}

		init_swapchain_images(dev, 0);
		rsx_log.notice("native buffer swapchain: %u images ready (%ux%u)", static_cast<u32>(m_images.size()), m_width, m_height);
		return true;
	}

	VkResult swapchain_native_buffer::acquire_next_swapchain_image(VkSemaphore semaphore, u64 /*timeout*/, u32* result)
	{
		int slot = -1;
		for (u32 i = 0; i < m_images.size(); ++i)
		{
			if (m_images[i].dequeued && !m_images[i].acquired)
			{
				slot = static_cast<int>(i);
				break;
			}
		}

		if (slot < 0)
		{
			// 无空闲图像:dequeue阻塞等待BufferQueue回收(自带FIFO背压)
			slot = dequeue_image();
			if (slot < 0)
				return VK_ERROR_OUT_OF_DATE_KHR;
		}

		auto& s = m_images[slot];
		VkResult rc = VK_SUCCESS;
		if (_vkAcquireImageANDROID)
		{
			// dequeue fence导入信号量,等缓冲真正可用;驱动接管fd(即使失败)
			rc = _vkAcquireImageANDROID(dev, s.value, s.fence_fd, semaphore, VK_NULL_HANDLE);
		}
		else if (s.fence_fd >= 0)
		{
			close(s.fence_fd);
		}
		s.fence_fd = -1;

		if (rc != VK_SUCCESS)
			return rc;

		s.acquired = true;
		*result = static_cast<u32>(slot);
		return VK_SUCCESS;
	}

	VkResult swapchain_native_buffer::present(VkSemaphore semaphore, u32 image)
	{
		if (image >= m_images.size())
			return VK_ERROR_OUT_OF_DATE_KHR;

		auto& s = m_images[image];

		// 呈现等待信号量交给驱动,由其导出native fence;fd所有权转交BufferQueue
		VkSemaphore wait_sems[1] = { semaphore };
		const u32 wait_count = (semaphore != VK_NULL_HANDLE) ? 1u : 0u;
		int fence_fd = -1;
		VkResult rc = _vkQueueSignalReleaseImageANDROID(dev.get_present_queue(), wait_count, wait_count ? wait_sems : nullptr, s.value, &fence_fd);
		if (rc != VK_SUCCESS)
		{
			if (fence_fd >= 0)
				close(fence_fd);
			return rc;
		}

		if (anw_queueBuffer(m_window, s.buffer, fence_fd) != 0)
		{
			// BufferQueue未接管fd时自行关闭
			if (fence_fd >= 0)
				close(fence_fd);
			return VK_ERROR_OUT_OF_DATE_KHR;
		}

		s.dequeued = false;
		s.acquired = false;
		return VK_SUCCESS;
	}

	void swapchain_native_buffer::create(display_handle_t& handle)
	{
		// surface丢失后重挂窗口
		destroy_images();
		window_handle = handle;
		m_window = std::get<ANativeWindow*>(window_handle);
		if (m_window)
		{
			ANativeWindow_acquire(m_window);
			m_window_acquired = true;
		}
	}

	void swapchain_native_buffer::destroy(bool full)
	{
		destroy_images();

		if (m_api_connected && m_window)
		{
			auto* w = reinterpret_cast<nbapi::anw*>(m_window);
			w->perform(w, nbapi::NATIVE_WINDOW_API_DISCONNECT, nbapi::NATIVE_WINDOW_API_EGL);
			m_api_connected = false;
		}

		if (m_window_acquired && m_window)
		{
			ANativeWindow_release(m_window);
			m_window_acquired = false;
		}

		if (full && dev)
		{
			dev.destroy();
		}
	}
}

#endif // ANDROID
