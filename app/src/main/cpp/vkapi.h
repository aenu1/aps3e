
// SPDX-License-Identifier: WTFPL
// Created by aenu on 2025/5/29.
//

#ifndef APS3E_VKAPI_H
#define APS3E_VKAPI_H

#define VK_USE_PLATFORM_ANDROID_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define VKFN(func) extern PFN_##func func##_
#include "vksym.h"
#undef VKFN

// 加载vulkan驱动库
//  is_custom=false: 系统libvulkan.so(loader风格,导出全部全局符号,直接dlsym)
//  is_custom=true : 自定义驱动,按驱动类型自动选择加载方式:
//    - Mesa系ICD(panvk/panfrost/turnip/freedreno,按文件名识别,如mali-panvk的
//      libvulkan_panfrost.so):直接dlopen,通过vk_icdGetInstanceProcAddr引导
//      全局级符号;实例级/设备级符号需要在创建后调用
//      vkapi_bind_instance()/vkapi_bind_device()逐步补全
//    - 其他(Adreno等):走adrenotools包装(导出loader风格符号,直接dlsym)
void vk_load(const char* lib_path, bool is_custom=false);

// ICD模式下:实例创建后调用,补全实例级符号(并解析vkGetDeviceProcAddr)
void vkapi_bind_instance(VkInstance instance);

// ICD模式下:设备创建后调用,通过vkGetDeviceProcAddr补全设备级符号
void vkapi_bind_device(VkDevice device);

void vk_unload();

#endif //APS3E_VKAPI_H
