#pragma once

#include "common/block_image_port.h"
#include <memory>
#include <string>

namespace ntfs_backend {

/// 注册一个 BlockImagePort，返回供 ntfs_mount() 使用的虚拟设备名。
std::string register_block_port(std::shared_ptr<unionfs_backends::BlockImagePort> port);

/// 注销虚拟设备名。
void unregister_block_port(const std::string &token);

} // namespace ntfs_backend
