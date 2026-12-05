/**
 * @file null_readonly_upper_backend.h
 *
 * 只读挂载专用空 upper 后端（ARCH-04）：
 * 供 Dokany 与 WinFsp 前端共享，零磁盘 IO，所有查询返回 ENOENT，所有写操作返回 EROFS。
 */

#ifndef PLYFS_FRONTENDS_NULL_READONLY_UPPER_BACKEND_H
#define PLYFS_FRONTENDS_NULL_READONLY_UPPER_BACKEND_H

#include "vfsbridge/backend.h"

#include <cerrno>
#include <cstdint>
#include <string>
#include <vector>

namespace plyfs::frontends {

class NullReadOnlyUpperBackend final : public Backend {
public:
    int stat(const std::wstring &, FileStat *) override { return ENOENT; }
    int open(const std::wstring &, FileHandle *, bool) override { return ENOENT; }
    int create(const std::wstring &, uint32_t, FileHandle *) override { return EROFS; }
    int read(FileHandle, void *, size_t, uint64_t, size_t *) override { return EBADF; }
    int write(FileHandle, const void *, size_t, uint64_t, size_t *) override { return EROFS; }
    int close(FileHandle) override { return 0; }
    int readdir(const std::wstring &, std::vector<DirEntry> *) override { return ENOENT; }
    int mkdir(const std::wstring &) override { return EROFS; }
    int unlink(const std::wstring &) override { return EROFS; }
    int rmdir(const std::wstring &) override { return EROFS; }
    int rename(const std::wstring &, const std::wstring &) override { return EROFS; }
    bool is_readonly() const override { return true; }
    std::wstring base_path() const override { return L""; }
    int create_sparse(const std::wstring &, uint64_t, uint32_t, FileHandle *) override { return EROFS; }
    int query_block(const std::wstring &, uint64_t, bool *written) override {
        if (written) *written = false;
        return ENOENT;
    }
    int mark_block(const std::wstring &, uint64_t) override { return EROFS; }
    int snapshot(const std::wstring &, const std::wstring &) override { return EROFS; }
    int rollback(const std::wstring &, const std::wstring &) override { return EROFS; }
};

} // namespace plyfs::frontends

#endif /* PLYFS_FRONTENDS_NULL_READONLY_UPPER_BACKEND_H */
