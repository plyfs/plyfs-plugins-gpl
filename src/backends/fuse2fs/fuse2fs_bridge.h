#pragma once

#ifndef PLYFS_FUSE_NO_ALIASES
#define PLYFS_FUSE_NO_ALIASES 1
#endif
#include "backends/fuse_shim/fuse_compat.h"

#ifdef __cplusplus
extern "C" {
#endif

/// 挂载指定的虚拟设备名，成功返回 0 并填充 out_ops 与 *out_priv；失败返回负 errno。
int fuse2fs_bridge_mount(const char *dev_name, int readonly,
                         struct plyfs_fuse_operations *out_ops,
                         void **out_priv);

#ifdef __cplusplus
}
#endif
