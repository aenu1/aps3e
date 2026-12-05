#include "stdafx.h"
#include "VulkanAPI.h"

#include "Emu/system_config.h"
#include "vkutils/device.h"
#if __ANDROID__
#include "libadrenotools/include/adrenotools/priv.h"
#include "libadrenotools/include/adrenotools/driver.h"
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <vector>
#endif
#include <filesystem>

#define DEF_VK_FUNCTION
#include "VKPFNTable.h"
#undef DEF_VK_FUNCTION

// Global instance handle used by the android WSI surface creation
VkInstance vk_instance = VK_NULL_HANDLE;

namespace
{
#if __ANDROID__
    // android自定义驱动加载状态
    void* vk_lib_handle = nullptr;

    // mali(panvk)等Mesa系ICD直载模式:驱动不导出loader风格的全局vk*符号,
    // 只导出vk_icdGetInstanceProcAddr,基础符号表需按 全局->实例->设备 三级逐步解析
    bool vk_icd_mode = false;
    PFN_vkGetInstanceProcAddr vk_icd_gipa = nullptr;
    // mesa驱动无android WSI时为true:实例/交换链退用VK_EXT_headless_surface
    bool vk_icd_headless_surface = false;

    // panvk的headless WSI不播报VK_KHR_surface,以下实例级surface查询无法从驱动
    // 解析(规范上它们属于未启用的KHR_surface),这里合成实现以保证交换链路径可用。
    // 交换链本体(VK_KHR_swapchain/vkCreateSwapchainKHR等)是设备级扩展,panvk提供。
    VKAPI_ATTR VkResult VKAPI_CALL vk_headless_surface_support(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* pSupport)
    {
        if (pSupport) *pSupport = VK_TRUE;  // 简化:所有队列族视为支持呈现
        return VK_SUCCESS;
    }

    VKAPI_ATTR VkResult VKAPI_CALL vk_headless_surface_capabilities(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* pCaps)
    {
        if (!pCaps) return VK_SUCCESS;
        *pCaps = {};
        pCaps->minImageCount = 2;
        pCaps->maxImageCount = 8;
        pCaps->currentExtent = {0xFFFFFFFFu, 0xFFFFFFFFu};  // 未定义,由应用按窗口尺寸决定
        pCaps->minImageExtent = {1, 1};
        pCaps->maxImageExtent = {4096, 4096};
        pCaps->maxImageArrayLayers = 1;
        pCaps->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        pCaps->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        pCaps->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        pCaps->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        return VK_SUCCESS;
    }

    VKAPI_ATTR VkResult VKAPI_CALL vk_headless_surface_formats(VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkSurfaceFormatKHR* pFormats)
    {
        constexpr VkSurfaceFormatKHR fmts[] = {
            {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
            {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        };
        constexpr uint32_t total = sizeof(fmts) / sizeof(fmts[0]);
        if (!pFormats) { *pCount = total; return VK_SUCCESS; }
        const uint32_t n = (*pCount < total) ? *pCount : total;
        for (uint32_t i = 0; i < n; i++) pFormats[i] = fmts[i];
        *pCount = n;
        return n < total ? VK_INCOMPLETE : VK_SUCCESS;
    }

    VKAPI_ATTR VkResult VKAPI_CALL vk_headless_surface_present_modes(VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkPresentModeKHR* pModes)
    {
        if (!pModes) { *pCount = 1; return VK_SUCCESS; }
        if (*pCount) { pModes[0] = VK_PRESENT_MODE_FIFO_KHR; *pCount = 1; }
        return VK_SUCCESS;
    }

    // 按文件名判断是否为Mesa系ICD驱动(如mali-panvk的libvulkan_panfrost.so)
    bool vk_is_mesa_icd_name(const std::string& path)
    {
        std::string name = path;
        for (char& c : name)
            if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
        return name.find("panvk") != std::string::npos
            || name.find("panfrost") != std::string::npos;
    }

    void vk_try_preload(const std::string& abs_path)
    {
        if (!std::filesystem::exists(abs_path)) return;
        if (dlopen(abs_path.c_str(), RTLD_NOW | RTLD_LOCAL))
            rsx_log.notice("vk preload ok: %s", abs_path);
        else
            rsx_log.error("vk preload failed: %s (%s)", abs_path, dlerror());
    }

    // Mesa驱动的非公共依赖处理(与app层vkapi.cpp同策略):
    //  1) libhardware.so:预载应用自带的空桩libhardware.so(SONAME匹配即可)
    //  2) 驱动目录里的其他.so(如libc++.so):按绝对路径预载注册SONAME
    //  3) 若缺libc++.so,从平台(apex/system)拷贝一份到驱动目录再预载
    void vk_mesa_preload_deps(const std::string& driver_dir, const std::string& driver_name)
    {
        if (const char* libdir = getenv("APS3E_NATIVE_LIB_DIR")) {
            vk_try_preload(std::string(libdir) + "/libhardware.so");
        }

        std::string libcxx = driver_dir + "libc++.so";
        if (!std::filesystem::exists(libcxx)) {
            for (const char* src : {"/apex/com.android.art/lib64/libc++.so", "/system/lib64/libc++.so"}) {
                std::error_code ec;
                std::filesystem::copy_file(src, libcxx, ec);
                if (!ec) {
                    rsx_log.notice("vk copied %s -> %s", src, libcxx);
                    break;
                }
            }
        }

        std::error_code it_ec;
        for (const auto& entry : std::filesystem::directory_iterator(driver_dir, it_ec)) {
            if (!entry.is_regular_file()) continue;
            std::string name = entry.path().filename().string();
            if (name.size() > 3 && name.ends_with(".so") && name != driver_name)
                vk_try_preload(entry.path().string());
        }
    }
#endif
}

namespace vk
{
    void init_base_pfn()
    {
#if __ANDROID__
        if (vk_lib_handle)
        {
            dlclose(vk_lib_handle);
            vk_lib_handle = nullptr;
        }
        vk_icd_mode = false;
        vk_icd_gipa = nullptr;
        vk_icd_headless_surface = false;

        std::string custom_lib_path = g_cfg.video.vk.custom_driver_lib_path.to_string();

        // 配置可能被误存为目录(设置列表对"多文件且无meta.json"的驱动目录会回退成父目录)。
        // 若是目录,递归解析出其中的Vulkan驱动.so:优先Mesa ICD命名,其次libvulkan_*
        if (std::filesystem::is_directory(custom_lib_path))
        {
            std::string resolved;
            std::error_code ec;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(custom_lib_path, ec))
            {
                if (ec || !entry.is_regular_file())
                    continue;
                const std::string p = entry.path().string();
                if (p.size() < 3 || p.compare(p.size() - 3, 3, ".so") != 0)
                    continue;
                if (vk_is_mesa_icd_name(p))
                {
                    resolved = p;
                    break;
                }
                if (resolved.empty() && p.find("libvulkan") != std::string::npos)
                    resolved = p;
            }
            if (!resolved.empty())
            {
                rsx_log.notice("Custom driver path is a directory, resolved to: %s", resolved);
                custom_lib_path = resolved;
            }
        }

        if (g_cfg.video.vk.use_custom_driver && std::filesystem::exists(custom_lib_path))
        {
            const std::string custom_lib_dir = custom_lib_path.substr(0, custom_lib_path.find_last_of('/') + 1);
            const std::string custom_lib_name = custom_lib_path.substr(custom_lib_path.find_last_of('/') + 1);

            if (vk_is_mesa_icd_name(custom_lib_path))
            {
                // mali panvk等Mesa ICD:预载非公共依赖后直接dlopen,经vk_icdGetInstanceProcAddr引导
                vk_mesa_preload_deps(custom_lib_dir, custom_lib_name);
                vk_lib_handle = dlopen(custom_lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
                if (vk_lib_handle) {
                    vk_icd_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk_lib_handle,
                                                                                    "vk_icdGetInstanceProcAddr"));
                }

                if (vk_icd_gipa)
                {
                    vk_icd_mode = true;
                    // 全局级符号(规范保证gipa(NULL,...)可解析这几个)
                    _vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(vk_icd_gipa(nullptr, "vkCreateInstance"));
                    _vkEnumerateInstanceExtensionProperties = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(vk_icd_gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
                    _vkEnumerateInstanceLayerProperties = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(vk_icd_gipa(nullptr, "vkEnumerateInstanceLayerProperties"));
                    // ICD的vk_icdGetInstanceProcAddr与loader的vkGetInstanceProcAddr语义一致
                    _vkGetInstanceProcAddr = vk_icd_gipa;
                    rsx_log.notice("Mesa ICD custom driver loaded: %s (gipa=%p)", custom_lib_path, reinterpret_cast<void*>(vk_icd_gipa));

                    // 检测WSI能力:mali-panvk这类fork不提供VK_KHR_android_surface(呈现走
                    // gralloc/AHardwareBuffer,由启动器负责上屏),只提供VK_EXT_headless_surface。
                    // 此时退用headless surface创建实例与交换链,渲染管线完整可用(帧不上屏)。
                    uint32_t ext_count = 0;
                    std::string ext_names;
                    if (_vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr) == VK_SUCCESS && ext_count)
                    {
                        std::vector<VkExtensionProperties> props(ext_count);
                        _vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, props.data());
                        for (const auto& p : props)
                            ext_names += std::string(p.extensionName) + ",";
                    }
                    rsx_log.notice("Mesa ICD instance extensions: %s", ext_names);
                    vk_icd_headless_surface = ext_names.find("VK_KHR_android_surface") == std::string::npos
                                           && ext_names.find("VK_EXT_headless_surface") != std::string::npos;
                    if (vk_icd_headless_surface)
                        rsx_log.warning("Mesa ICD driver has no android WSI, falling back to VK_EXT_headless_surface (frames are not displayed)");
                }
                else
                {
                    rsx_log.error("#### Failed to load Mesa ICD custom driver: %s (%s)", custom_lib_path, vk_lib_handle ? "no vk_icdGetInstanceProcAddr" : dlerror());
                    if (vk_lib_handle)
                    {
                        dlclose(vk_lib_handle);
                        vk_lib_handle = nullptr;
                    }
                    // Mesa驱动不走adrenotools兜底:部分设备(如MTK)的系统libvulkan用legacy
                    // 方式dlsym驱动的vkGetInstanceProcAddr,而Mesa驱动只导出vk_icd*系列,
                    // adrenotools包装下vkCreateInstance会跳到空指针直接崩溃
                    vk_lib_handle = dlopen("libvulkan.so", RTLD_NOW);
                }
            }

            if (!vk_lib_handle && !vk_icd_mode && !vk_is_mesa_icd_name(custom_lib_path))
            {
                // Adreno自定义驱动:adrenotools包装(导出loader风格符号)
                const std::string hook_dir = std::string(getenv("APS3E_NATIVE_LIB_DIR")) + '/';

                vk_lib_handle = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr
                    , hook_dir.c_str()
                    , custom_lib_dir.c_str()
                    , custom_lib_name.c_str()
                    , nullptr, nullptr);

                if (!vk_lib_handle)
                {
                    rsx_log.error("#### Failed to load custom driver: %s", custom_lib_path);
                }

                adrenotools_set_turbo(g_cfg.video.vk.custom_driver_force_max_gpu_clocks.get());
            }
        }

        if (vk_lib_handle && !vk_icd_mode)
        {
            // loader风格库(adrenotools包装或系统libvulkan):全部符号直接dlsym
#define LOAD_VK_FUNCTION
#include "VKPFNTable.h"
#undef LOAD_VK_FUNCTION
        }
        else if (!vk_lib_handle)
        {
            vk_lib_handle = dlopen("libvulkan.so", RTLD_NOW);
#define LOAD_VK_FUNCTION
#include "VKPFNTable.h"
#undef LOAD_VK_FUNCTION
        }

#elif defined(_WIN32)
#define LOAD_VK_FUNCTION
#include "VKPFNTable.h"
#undef LOAD_VK_FUNCTION
#else
#define LOAD_VK_FUNCTION
#include "VKPFNTable.h"
#undef LOAD_VK_FUNCTION
#endif
    }

    void init_instance_pfn(VkInstance instance)
    {
#define INSTANCE_VK_FUNCTION
#define VK_FUNC(func) _##func = reinterpret_cast<PFN_##func>(_vkGetInstanceProcAddr(instance, #func))
#include "VKPFNTableEXT.h"
#undef VK_FUNC
#undef INSTANCE_VK_FUNCTION
#if __ANDROID__
        if (vk_icd_mode && instance)
        {
            // mali icd驱动:补全基础表中尚未解析的实例级符号(设备级符号留待init_device_pfn)
#define ICD_INSTANCE_VK_FUNCTION
#include "VKPFNTable.h"
#undef ICD_INSTANCE_VK_FUNCTION
        }

        if (vk_icd_mode && vk_icd_headless_surface && instance)
        {
            // panvk无VK_KHR_surface:驱动解析不到的surface查询用合成实现补上
            if (!_vkGetPhysicalDeviceSurfaceSupportKHR)
                _vkGetPhysicalDeviceSurfaceSupportKHR = &vk_headless_surface_support;
            if (!_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
                _vkGetPhysicalDeviceSurfaceCapabilitiesKHR = &vk_headless_surface_capabilities;
            if (!_vkGetPhysicalDeviceSurfaceFormatsKHR)
                _vkGetPhysicalDeviceSurfaceFormatsKHR = &vk_headless_surface_formats;
            if (!_vkGetPhysicalDeviceSurfacePresentModesKHR)
                _vkGetPhysicalDeviceSurfacePresentModesKHR = &vk_headless_surface_present_modes;
        }
#endif
        vk_instance = instance;
    }

    void init_device_pfn(VkDevice device)
    {
#define DEVICE_VK_FUNCTION
#define VK_FUNC(func) _##func = reinterpret_cast<PFN_##func>(_vkGetDeviceProcAddr(device, #func))
#include "VKPFNTableEXT.h"
#undef VK_FUNC
#undef DEVICE_VK_FUNCTION
#if __ANDROID__
        if (vk_icd_mode && device && _vkGetDeviceProcAddr)
        {
            // mali icd驱动:补全基础表中尚未解析的设备级符号
#define ICD_DEVICE_VK_FUNCTION
#include "VKPFNTable.h"
#undef ICD_DEVICE_VK_FUNCTION
        }
#endif
    }

#if __ANDROID__
    bool mesa_headless_surface_mode()
    {
        // mali(panvk)等Mesa驱动无android WSI时,实例/交换链退用VK_EXT_headless_surface
        return vk_icd_headless_surface;
    }
#endif
}
