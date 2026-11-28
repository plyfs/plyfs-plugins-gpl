#pragma once

#ifndef PLYFS_FUSE_NO_ALIASES
#define PLYFS_FUSE_NO_ALIASES 1
#endif
#include "backends/fuse_shim/fuse_compat.h"

#ifdef __cplusplus
extern "C" {
#endif

/// 挂载指定的虚拟设备名，成功返回 0 并填充 out_ops；失败返回负 errno。
int ntfs3g_bridge_mount(const char *dev_name, int readonly,
                        struct plyfs_fuse_operations *out_ops);

/// 卸载当前已挂载的 ntfs-3g 卷。
void ntfs3g_bridge_unmount(void);

#ifdef __cplusplus
}
#endif
