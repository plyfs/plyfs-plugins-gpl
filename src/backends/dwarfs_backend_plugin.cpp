/**
 * @file dwarfs_backend_plugin.cpp
 *
 * dwarfs-backend.dll 插件 — DwarfsBackend 的插件封装（GPL）。
 *
 * 许可证：本插件链接 libdwarfs（GPLv3），因此本 DLL 是 GPL 覆盖作品。
 * 它作为独立插件分发，由宿主程序（dwarfs-union.exe）显式加载。
 * vfsbridge / unionfs-win 核心 DLL 不包含本插件代码。
 *
 * 职责：
 *   1. 注册 BackendType::Dwarfs 到 vfsbridge 后端注册表
 *   2. 导出 vfsbridge_plugin_init()（宿主调用）
 */

#include "dwarfs_backend.h"
#include "vfsbridge/vfsbridge.h"
#include <memory>

static std::unique_ptr<Backend> create_dwarfs_backend(const std::wstring &path) {
    auto b = std::make_unique<DwarfsBackend>(path);
    if (!b->is_loaded())
        return nullptr;
    return b;
}

// 插件初始化入口：宿主 LoadLibrary 本 DLL 后调用
VFSBRIDGE_EXPORT_PLUGIN_ABI()

extern "C" __declspec(dllexport) void vfsbridge_plugin_init() {
    vfsbridge_register_backend(BackendType::Dwarfs, create_dwarfs_backend);
}

// FA10：可选的预打开 section ABI。宿主须从固定 manifest 校验过的插件
// 解析这一对入口，并在卸载插件前销毁 Backend；没有该入口不得路径回退。
// section 由 caller 持有，构造器只在 DwarFS reader 内复制只读 HANDLE。
extern "C" __declspec(dllexport) Backend *vfsbridge_create_dwarfs_section_backend(
    void *section, uint64_t size) {
    try {
        auto backend = std::make_unique<DwarfsBackend>(static_cast<HANDLE>(section), size);
        return backend->is_loaded() ? backend.release() : nullptr;
    } catch (...) {
        return nullptr;
    }
}

extern "C" __declspec(dllexport) void vfsbridge_destroy_dwarfs_section_backend(
    Backend *backend) {
    delete backend;
}
