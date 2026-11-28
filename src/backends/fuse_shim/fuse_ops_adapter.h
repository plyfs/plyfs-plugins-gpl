#pragma once

#include "fuse_compat.h"
#include "vfsbridge/posix_backend_adapter.h"
#include <mutex>
#include <string>

namespace fuse_shim {

/**
 * 通用开源 FUSE 文件系统直通桥（FA14.08）。
 *
 * 将标准 FUSE `fuse_operations` 回调表（带 `/` 根路径、负 errno 返回值、
 * `fuse_file_info::fh`、`fuse_fill_dir_t` 与 `fuse_get_context()`）
 * 直接适配为 `plyfs::PosixFsOps`，从而经 `PosixBackendAdapter` 挂载到 WinFsp / Dokan。
 */
class FuseOpsAdapter final : public plyfs::PosixFsOps {
public:
    FuseOpsAdapter(plyfs_fuse_operations ops,
                   void *initial_user_data = nullptr,
                   bool readonly = false,
                   std::string root_utf8 = {});
    ~FuseOpsAdapter() override;

    FuseOpsAdapter(const FuseOpsAdapter &) = delete;
    FuseOpsAdapter &operator=(const FuseOpsAdapter &) = delete;

    int stat(const char *path, plyfs::PosixStat *out) override;
    int open(const char *path, bool writeable, void **fh_out) override;
    int create(const char *path, uint32_t mode, void **fh_out) override;
    int read(void *fh, void *buf, size_t size, uint64_t offset, size_t *bytes_read) override;
    int write(void *fh, const void *buf, size_t size, uint64_t offset, size_t *bytes_written) override;
    int close(void *fh) override;
    int readdir(const char *path, std::vector<plyfs::PosixDirEntry> *out) override;
    int mkdir(const char *path, uint32_t mode) override;
    int unlink(const char *path) override;
    int rmdir(const char *path) override;
    int rename(const char *from, const char *to) override;
    int truncate(const char *path, uint64_t size) override;
    int link(const char *target, const char *linkpath) override;
    int symlink(const char *target, const char *linkpath) override;
    int readlink(const char *path, std::string *target_out) override;

    bool is_readonly() const override { return readonly_; }
    std::string root_utf8() const override { return root_utf8_; }

private:
    struct OpenHandle {
        std::string fuse_path;
        plyfs_fuse_file_info fi{};
    };

    static std::string to_fuse_path(const char *rel);
    static int to_pos_errno(int rc) noexcept;

    plyfs_fuse_operations ops_{};
    void *private_data_ = nullptr;
    bool readonly_ = false;
    std::string root_utf8_;
    mutable std::mutex mu_;
};

} // namespace fuse_shim
