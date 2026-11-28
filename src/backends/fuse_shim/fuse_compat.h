#pragma once

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdint.h>
#include <stddef.h>
#endif
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

struct plyfs_fuse_file_info {
    int flags;
    uint64_t fh;
};

struct plyfs_fuse_context {
    void *private_data;
    uint32_t uid;
    uint32_t gid;
    uint32_t pid;
};

typedef int (*plyfs_fuse_fill_dir_t)(
    void *buf,
    const char *name,
    const struct stat *stbuf,
    int64_t off);

struct plyfs_fuse_operations {
    int (*getattr)(const char *path, struct stat *stbuf);
    int (*readlink)(const char *path, char *buf, size_t size);
    int (*mkdir)(const char *path, uint32_t mode);
    int (*unlink)(const char *path);
    int (*rmdir)(const char *path);
    int (*symlink)(const char *target, const char *linkpath);
    int (*rename)(const char *from, const char *to);
    int (*link)(const char *target, const char *linkpath);
    int (*truncate)(const char *path, uint64_t size);
    int (*open)(const char *path, struct plyfs_fuse_file_info *fi);
    int (*read)(const char *path, char *buf, size_t size, int64_t offset,
                struct plyfs_fuse_file_info *fi);
    int (*write)(const char *path, const char *buf, size_t size, int64_t offset,
                 struct plyfs_fuse_file_info *fi);
    int (*release)(const char *path, struct plyfs_fuse_file_info *fi);
    int (*readdir)(const char *path, void *buf, plyfs_fuse_fill_dir_t filler,
                   int64_t offset, struct plyfs_fuse_file_info *fi);
    void *(*init)(void *conn_info);
    void (*destroy)(void *private_data);
    int (*create)(const char *path, uint32_t mode, struct plyfs_fuse_file_info *fi);
};

/// 获取当前线程正在执行的 FUSE 上下文（供上游 fuse_get_context() 调用）。
struct plyfs_fuse_context *plyfs_fuse_get_context(void);

#ifndef PLYFS_FUSE_NO_ALIASES
#  define fuse_file_info plyfs_fuse_file_info
#  define fuse_context plyfs_fuse_context
#  define fuse_fill_dir_t plyfs_fuse_fill_dir_t
#  define fuse_operations plyfs_fuse_operations
#  define fuse_get_context plyfs_fuse_get_context
#endif

#ifdef __cplusplus
}
#endif
