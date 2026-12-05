// SPDX-License-Identifier: WTFPL
// libhardware.so空桩(实际SONAME为libhardware.so,文件名为libpanvk_hwstub.so)
//
// 背景:mali-panvk等Mesa驱动的DT_NEEDED里有libhardware.so,但app的
// classloader-namespace无法解析/system或/vendor下的libhardware.so,
// 直接dlopen驱动会失败("library libhardware.so not found")。
// 按绝对路径预加载本桩后,其SONAME会注册进命名空间,驱动的该依赖即可解析。
// panvk(r10)并不实际引用libhardware的任何符号;若未来版本调用
// hw_get_module,桩返回-1(失败),驱动按无gralloc模块自行回退。
// 文件名故意不带libhardware前缀,避免被无关的dlopen("libhardware.so")误命中。
#include <cstdint>

struct hw_module_t;  // 不透明,只需指针类型

extern "C" __attribute__((visibility("default")))
int hw_get_module(const char* /*id*/, const hw_module_t** /*module*/) {
    return -1;  // 模块不可用,让调用方走回退路径
}

extern "C" __attribute__((visibility("default")))
int hw_get_module_by_class(const char* /*class_id*/, const char* /*inst*/, const hw_module_t** /*module*/) {
    return -1;
}

// 保证目标文件非空
extern "C" __attribute__((visibility("default")))
int panvk_hwstub_marker() {
    return 0x50414E56;  // "PANV"
}
