/**
 * @file fuse2fs_backend_plugin.cpp
 *
 * fuse2fs-backend.dll 插件 — 基于 e2fsprogs fuse2fs (GPLv2+) + FuseOpsAdapter + BlockImagePort。
 * 仅在 UNIONFS_PACKAGE_MODE=full 且 UNIONFS_BUILD_FUSE2FS=ON 时构建。
 */

#include "fuse2fs/ext4_block_io.h"
#include "fuse2fs/fuse2fs_bridge.h"
#include "common/block_image_port.h"
#include "common/partition_container.h"
#include "fuse_shim/fuse_ops_adapter.h"
#include "vfsbridge/posix_backend_adapter.h"
#include "vfsbridge/vfsbridge.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

std::mutex &fuse2fs_mount_mutex() {
    static std::mutex mu;
    return mu;
}

class Fuse2fsPosixFs final : public plyfs::PosixFsOps {
public:
    Fuse2fsPosixFs(std::unique_ptr<fuse_shim::FuseOpsAdapter> inner,
                   std::string port_token,
                   std::unique_lock<std::mutex> mount_lk)
        : mount_lk_(std::move(mount_lk)),
          port_token_(std::move(port_token)),
          inner_(std::move(inner)) {}

    ~Fuse2fsPosixFs() override {
        inner_.reset();
        if (!port_token_.empty())
            fuse2fs_backend::unregister_block_port(port_token_);
    }

    int stat(const char *path, plyfs::PosixStat *out) override {
        return inner_->stat(path, out);
    }
    int open(const char *path, bool writeable, void **fh_out) override {
        return inner_->open(path, writeable, fh_out);
    }
    int create(const char *path, uint32_t mode, void **fh_out) override {
        return inner_->create(path, mode, fh_out);
    }
    int read(void *fh, void *buf, size_t size, uint64_t offset, size_t *bytes_read) override {
        return inner_->read(fh, buf, size, offset, bytes_read);
    }
    int write(void *fh, const void *buf, size_t size, uint64_t offset,
              size_t *bytes_written) override {
        return inner_->write(fh, buf, size, offset, bytes_written);
    }
    int close(void *fh) override {
        return inner_->close(fh);
    }
    int readdir(const char *path, std::vector<plyfs::PosixDirEntry> *out) override {
        return inner_->readdir(path, out);
    }
    int mkdir(const char *path, uint32_t mode) override {
        return inner_->mkdir(path, mode);
    }
    int unlink(const char *path) override {
        return inner_->unlink(path);
    }
    int rmdir(const char *path) override {
        return inner_->rmdir(path);
    }
    int rename(const char *from, const char *to) override {
        return inner_->rename(from, to);
    }
    int truncate(const char *path, uint64_t size) override {
        return inner_->truncate(path, size);
    }
    int link(const char *target, const char *linkpath) override {
        return inner_->link(target, linkpath);
    }
    int symlink(const char *target, const char *linkpath) override {
        return inner_->symlink(target, linkpath);
    }
    int readlink(const char *path, std::string *target_out) override {
        return inner_->readlink(path, target_out);
    }
    bool is_readonly() const override {
        return inner_->is_readonly();
    }
    std::string root_utf8() const override {
        return inner_->root_utf8();
    }

private:
    std::unique_lock<std::mutex> mount_lk_;
    std::string port_token_;
    std::unique_ptr<fuse_shim::FuseOpsAdapter> inner_;
};

std::unique_ptr<Backend> create_fuse2fs_backend(const std::wstring &path) {
    auto raw_port = unionfs_backends::open_block_container(path, false);
    bool ro = false;
    if (!raw_port || !raw_port->is_open()) {
        raw_port = unionfs_backends::open_block_container(path, true);
        ro = true;
    } else if (raw_port->is_readonly()) {
        ro = true;
    }
    if (!raw_port || !raw_port->is_open())
        return nullptr;

    std::shared_ptr<unionfs_backends::BlockImagePort> port(std::move(raw_port));
    std::unique_lock<std::mutex> mount_lk(fuse2fs_mount_mutex(), std::try_to_lock);
    if (!mount_lk.owns_lock())
        return nullptr;

    std::string token = fuse2fs_backend::register_block_port(port);
    plyfs_fuse_operations ops{};
    void *priv = nullptr;
    if (fuse2fs_bridge_mount(token.c_str(), ro ? 1 : 0, &ops, &priv) != 0) {
        fuse2fs_backend::unregister_block_port(token);
        return nullptr;
    }

    auto adapter = std::make_unique<fuse_shim::FuseOpsAdapter>(ops, priv, ro);
    auto fs = std::make_unique<Fuse2fsPosixFs>(std::move(adapter), std::move(token),
                                               std::move(mount_lk));
    return std::make_unique<plyfs::PosixBackendAdapter>(std::move(fs));
}

bool probe_ext_image(const std::wstring &path) {
    auto port = unionfs_backends::open_block_container(path, true);
    if (!port || !port->is_open() || port->size() < 2048)
        return false;
    uint8_t sb[2] = {};
    if (!port->pread(sb, sizeof(sb), 1024 + 56))
        return false;
    return sb[0] == 0x53 && sb[1] == 0xEF;
}

} // namespace

VFSBRIDGE_EXPORT_PLUGIN_ABI()

extern "C" __declspec(dllexport) void vfsbridge_plugin_init() {
    BackendDescriptor desc;
    desc.name = "fuse2fs";
    desc.plugin_dll = L"fuse2fs-backend.dll";
    desc.capabilities = BACKEND_CAP_READONLY | BACKEND_CAP_WRITABLE |
                        BACKEND_CAP_BLOCK_CONTAINER;
    desc.creator = create_fuse2fs_backend;
    desc.probe_path = probe_ext_image;
    desc.probe_tier = ProbeTier::FileSystem;
    desc.probe_priority = 120;
    desc.options = {
        {"part", BackendOptionType::String, false, false, "", {}, 0, 0, false,
         "Container partition index or name"},
    };
    vfsbridge_register_backend_desc(desc);
}
