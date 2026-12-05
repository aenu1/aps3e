
// SPDX-License-Identifier: WTFPL
// Created by aenu on 2025/5/29.
//
#include <dlfcn.h>
#include <string>
#include <vector>
#include <filesystem>
#include <android/log.h>
#include "vkapi.h"

#include "rpcs3/3rdparty/libadrenotools/include/adrenotools/priv.h"
#include "rpcs3/3rdparty/libadrenotools/include/adrenotools/driver.h"

#define LOG_TAG "vkapi"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,LOG_TAG,__VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR,LOG_TAG,__VA_ARGS__)

#define VKFN(func) PFN_##func func##_
#include "vksym.h"
#undef VKFN
namespace {
    void* lib_handle = nullptr;

    // Mesa系ICD直载模式(panvk/turnip等)
    // 此类驱动不导出loader风格的全局vk*符号,只导出vk_icdGetInstanceProcAddr,
    // vksym.h中的符号需要按 全局->实例->设备 三级逐步解析
    bool icd_mode = false;
    PFN_vkGetInstanceProcAddr icd_gipa = nullptr;

    // 按文件名判断是否为Mesa系ICD驱动(如mali-panvk的libvulkan_panfrost.so)
    bool is_mesa_icd_name(const std::string& path) {
        std::string name = path;
        for (char& c : name)
            if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
        return name.find("panvk") != std::string::npos
            || name.find("panfrost") != std::string::npos;
    }

    // loader风格库(libvulkan.so/adrenotools包装):全部符号直接dlsym
    void resolve_all_dlsym() {
#define VKFN(func) func##_=reinterpret_cast<PFN_##func>(dlsym(lib_handle, #func))
#include "vksym.h"
#undef VKFN
    }

    // Mesa ICD引导:解析全局级符号(规范保证gipa(NULL,...)可解析这几个)
    void icd_bootstrap_globals() {
        vkCreateInstance_ = reinterpret_cast<PFN_vkCreateInstance>(icd_gipa(nullptr, "vkCreateInstance"));
        vkEnumerateInstanceExtensionProperties_ = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(icd_gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
        vkEnumerateInstanceLayerProperties_ = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(icd_gipa(nullptr, "vkEnumerateInstanceLayerProperties"));
        // ICD的vk_icdGetInstanceProcAddr与loader的vkGetInstanceProcAddr语义一致
        vkGetInstanceProcAddr_ = icd_gipa;

        // 诊断:枚举实例扩展(排查surface扩展缺失等问题)
        if (vkEnumerateInstanceExtensionProperties_) {
            uint32_t n = 0;
            VkResult r = vkEnumerateInstanceExtensionProperties_(nullptr, &n, nullptr);
            LOGI("instance extension enum: result=%d count=%u", static_cast<int>(r), n);
            if (r == VK_SUCCESS && n) {
                std::vector<VkExtensionProperties> exts(n);
                vkEnumerateInstanceExtensionProperties_(nullptr, &n, exts.data());
                std::string names;
                for (const auto& e : exts)
                    names += std::string(e.extensionName) + ",";
                LOGI("instance extensions: %s", names.c_str());
            }
        }
    }

    void try_preload(const std::string& abs_path) {
        if (!std::filesystem::exists(abs_path)) return;
        if (dlopen(abs_path.c_str(), RTLD_NOW | RTLD_LOCAL))
            LOGI("preload ok: %s", abs_path.c_str());
        else
            LOGE("preload failed: %s (%s)", abs_path.c_str(), dlerror());
    }

    // Mesa驱动的非公共依赖处理:
    //  1) libhardware.so:app命名空间无法解析,预载应用自带的空桩(SONAME匹配即可)
    //  2) 驱动目录里的其他.so(如libc++.so):按绝对路径预载,以SONAME注册进命名空间,
    //     驱动的DT_NEEDED即可命中,无需命名空间搜索路径包含驱动目录
    //  3) 若驱动还缺libc++.so,从平台(apex/system)拷贝一份到驱动目录再预载
    void mesa_preload_deps(const std::string& driver_dir, const std::string& driver_name) {
        if (const char* libdir = getenv("APS3E_NATIVE_LIB_DIR"))
            try_preload(std::string(libdir) + "/libhardware.so");

        std::string libcxx = driver_dir + "libc++.so";
        if (!std::filesystem::exists(libcxx)) {
            for (const char* src : {"/apex/com.android.art/lib64/libc++.so", "/system/lib64/libc++.so"}) {
                std::error_code ec;
                std::filesystem::copy_file(src, libcxx, ec);
                if (!ec) {
                    LOGI("copied %s -> %s", src, libcxx.c_str());
                    break;
                }
            }
        }

        std::error_code it_ec;
        for (const auto& entry : std::filesystem::directory_iterator(driver_dir, it_ec)) {
            if (!entry.is_regular_file()) continue;
            std::string name = entry.path().filename().string();
            if (name.size() > 3 && name.ends_with(".so") && name != driver_name)
                try_preload(entry.path().string());
        }
    }
}

void vk_load(const char* lib_path, bool is_custom) {
    if (lib_handle) return;

    if (!is_custom) {
        // 系统libvulkan.so
        lib_handle = dlopen(lib_path, RTLD_NOW);
        icd_mode = false;
        resolve_all_dlsym();
        return;
    }

    if (is_mesa_icd_name(lib_path)) {
        std::string custom_lib_path = lib_path;
        std::string custom_lib_dir = custom_lib_path.substr(0, custom_lib_path.find_last_of('/') + 1);
        std::string custom_lib_name = custom_lib_path.substr(custom_lib_path.find_last_of('/') + 1);

        // mali(panvk)等Mesa ICD:直接dlopen并经vk_icdGetInstanceProcAddr引导
        mesa_preload_deps(custom_lib_dir, custom_lib_name);
        lib_handle = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
        if (lib_handle) {
            icd_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib_handle, "vk_icdGetInstanceProcAddr"));
            if (icd_gipa) {
                icd_mode = true;
                icd_bootstrap_globals();
                LOGI("mesa icd custom driver loaded: %s", lib_path);
                return;
            }
            // dlopen成功但无ICD入口,按loader风格处理(罕见)
            LOGE("no vk_icdGetInstanceProcAddr in %s, try loader-style symbols", lib_path);
            icd_mode = false;
            resolve_all_dlsym();
            if (vkCreateInstance_) return;
            dlclose(lib_handle);
            lib_handle = nullptr;
        } else {
            LOGE("dlopen %s failed: %s", lib_path, dlerror());
        }
        // 注意:Mesa驱动不走adrenotools兜底——部分设备(如MTK)的系统libvulkan
        // 用legacy方式dlsym驱动的vkGetInstanceProcAddr,而Mesa驱动只导出
        // vk_icd*系列,adrenotools包装下vkCreateInstance会跳到空指针直接崩溃
        lib_handle = dlopen("libvulkan.so", RTLD_NOW);
        if (!lib_handle)
            LOGE("fallback to system libvulkan.so failed too");
        icd_mode = false;
        resolve_all_dlsym();
        return;
    }

    // Adreno自定义驱动:adrenotools(构造导出loader符号的包装libvulkan)
    {
        std::string hook_dir=std::string(getenv("APS3E_NATIVE_LIB_DIR"))+'/';
        std::string custom_lib_path=lib_path;
        std::string custom_lib_dir=custom_lib_path.substr(0,custom_lib_path.find_last_of('/')+1);
        std::string custom_lib_name=custom_lib_path.substr(custom_lib_path.find_last_of('/')+1);

        lib_handle= adrenotools_open_libvulkan(RTLD_NOW,ADRENOTOOLS_DRIVER_CUSTOM,nullptr
                ,hook_dir.c_str()
                ,custom_lib_dir.c_str()
                ,custom_lib_name.c_str()
                ,nullptr,nullptr);
        if(!lib_handle)
            LOGE("adrenotools_open_libvulkan failed for %s", lib_path);
    }
    if(!lib_handle) {
        // 最后兜底:系统驱动
        LOGE("custom driver load failed, fallback to system libvulkan.so");
        lib_handle=dlopen("libvulkan.so",RTLD_NOW);
    }
    icd_mode = false;
    resolve_all_dlsym();
}

void vkapi_bind_instance(VkInstance instance) {
    if (!icd_mode || !instance) return;
    // 补全实例级符号;设备级符号此时一般返回空,留给vkapi_bind_device
#define VKFN(func) if(!func##_) func##_=reinterpret_cast<PFN_##func>(icd_gipa(instance,#func))
#include "vksym.h"
#undef VKFN
}

void vkapi_bind_device(VkDevice device) {
    if (!icd_mode || !device) return;
    // vkGetDeviceProcAddr_已在bind_instance时通过gipa解析
    if (!vkGetDeviceProcAddr_) return;
#define VKFN(func) if(!func##_) func##_=reinterpret_cast<PFN_##func>(vkGetDeviceProcAddr_(device,#func))
#include "vksym.h"
#undef VKFN
}

void vk_unload(){
    if (!lib_handle) return;
    dlclose(lib_handle);
    lib_handle = nullptr;
    icd_mode = false;
    icd_gipa = nullptr;
#define VKFN(func) func##_=nullptr
#include "vksym.h"
#undef VKFN
}
