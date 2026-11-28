#pragma once

#include "common/block_image_port.h"
#include <memory>
#include <string>

namespace fuse2fs_backend {

/// 注册 BlockImagePort，返回供 fuse2fs / libext2fs 使用的虚拟设备路径。
std::string register_block_port(std::shared_ptr<unionfs_backends::BlockImagePort> port);

/// 注销虚拟设备路径。
void unregister_block_port(const std::string &token);

/// 查询已注册虚拟设备的总字节大小（供 getsize 等调用）。
bool query_block_port_size(const char *token, uint64_t *size_out);

} // namespace fuse2fs_backend
