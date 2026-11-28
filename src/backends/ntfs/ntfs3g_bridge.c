#include "ntfs3g_bridge.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef _SC_PAGESIZE
#define _SC_PAGESIZE 1
#endif
static inline long ntfs3g_compat_sysconf(int name) {
    (void)name;
    return 4096;
}
static inline int ntfs3g_compat_daemon(int nochdir, int noclose) {
    (void)nochdir; (void)noclose;
    return 0;
}
#define sysconf ntfs3g_compat_sysconf
#define daemon ntfs3g_compat_daemon

struct ntfs3g_compat_stat {
    dev_t st_dev;
    ino_t st_ino;
    unsigned short st_mode;
    short st_nlink;
    short st_uid;
    short st_gid;
    dev_t st_rdev;
    off_t st_size;
    time_t st_atime;
    time_t st_mtime;
    time_t st_ctime;
    int64_t st_blocks;
    long st_blksize;
};

static inline int ntfs3g_compat_stat(const char *path, struct ntfs3g_compat_stat *st) {
    (void)path; (void)st;
    return -1;
}

static void copy_compat_stat_to_sys(const struct ntfs3g_compat_stat *src, struct stat *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->st_dev = src->st_dev;
    dst->st_ino = src->st_ino;
    dst->st_mode = src->st_mode;
    dst->st_nlink = src->st_nlink;
    dst->st_uid = src->st_uid;
    dst->st_gid = src->st_gid;
    dst->st_rdev = src->st_rdev;
    dst->st_size = src->st_size;
    dst->st_atime = src->st_atime;
    dst->st_mtime = src->st_mtime;
    dst->st_ctime = src->st_ctime;
}

/* 仅用于 ntfs-3g.c 内部提供 st_blocks/st_blksize，fuse.h 与之一致 */
#define stat ntfs3g_compat_stat
#include "fuse.h"
#include "ntfs-3g/volume.h"
#include "ntfs-3g/dir.h"

#define ntfs_log_handler_syslog ntfs_log_handler_null
static inline int ntfs3g_compat_drop_privs(void) { return 0; }
#define drop_privs ntfs3g_compat_drop_privs
#define main ntfs3g_unused_main
#include "../../../third_party/ntfs-3g/src/ntfs-3g.c"
#undef main
#undef drop_privs
#undef ntfs_log_handler_syslog
#undef stat

static int bridge_getattr(const char *path, struct stat *stbuf) {
    struct ntfs3g_compat_stat cst;
    memset(&cst, 0, sizeof(cst));
    int rc = ntfs_3g_ops.getattr(path, &cst);
    if (rc == 0 && stbuf)
        copy_compat_stat_to_sys(&cst, stbuf);
    return rc;
}

static int bridge_readlink(const char *path, char *buf, size_t size) {
    return ntfs_3g_ops.readlink(path, buf, size);
}

static int bridge_mkdir(const char *path, uint32_t mode) {
    return ntfs_3g_ops.mkdir(path, (mode_t)mode);
}

static int bridge_unlink(const char *path) {
    return ntfs_3g_ops.unlink(path);
}

static int bridge_rmdir(const char *path) {
    return ntfs_3g_ops.rmdir(path);
}

static int bridge_symlink(const char *target, const char *linkpath) {
    return ntfs_3g_ops.symlink(target, linkpath);
}

static int bridge_rename(const char *from, const char *to) {
    return ntfs_3g_ops.rename(from, to);
}

static int bridge_link(const char *target, const char *linkpath) {
    return ntfs_3g_ops.link(target, linkpath);
}

static int bridge_truncate(const char *path, uint64_t size) {
    return ntfs_3g_ops.truncate(path, (int64_t)size);
}

static int bridge_open(const char *path, struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    int rc = ntfs_3g_ops.open(path, &ffi);
    if (fi)
        fi->fh = ffi.fh;
    return rc;
}

static int bridge_read(const char *path, char *buf, size_t size, int64_t offset,
                       struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    return ntfs_3g_ops.read(path, buf, size, offset, &ffi);
}

static int bridge_write(const char *path, const char *buf, size_t size, int64_t offset,
                        struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    return ntfs_3g_ops.write(path, buf, size, offset, &ffi);
}

static int bridge_release(const char *path, struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    return ntfs_3g_ops.release(path, &ffi);
}

static int bridge_readdir(const char *path, void *buf, plyfs_fuse_fill_dir_t filler,
                          int64_t offset, struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    return ntfs_3g_ops.readdir(path, buf, (fuse_fill_dir_t)filler, offset, &ffi);
}

static int bridge_create(const char *path, uint32_t mode, struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    if ((mode & S_IFMT) == 0)
        mode |= S_IFREG;
    if ((mode & 07777) == 0)
        mode |= 0644;
    int rc = ntfs_3g_ops.create(path, (mode_t)mode, &ffi);
    if (fi)
        fi->fh = ffi.fh;
    return rc;
}

static void bridge_destroy(void *priv) {
    (void)priv;
    ntfs_close();
    if (ctx) {
        free(ctx);
        ctx = NULL;
    }
}

int ntfs3g_bridge_mount(const char *dev_name, int readonly,
                        struct plyfs_fuse_operations *out_ops) {
    if (!dev_name || !out_ops)
        return -EINVAL;
    if (ctx) {
        bridge_destroy(NULL);
    }
    if (ntfs_fuse_init() != 0)
        return -ENOMEM;

    ctx->ro = readonly ? TRUE : FALSE;
    ctx->show_sys_files = FALSE;
    ctx->hide_hid_files = FALSE;
    ctx->hide_dot_files = FALSE;
    ctx->silent = TRUE;
    ctx->recover = TRUE;
    ctx->blkdev = FALSE;

    if (ntfs_open(dev_name) != 0) {
        int err = errno ? -errno : -EIO;
        free(ctx);
        ctx = NULL;
        return err;
    }

    memset(out_ops, 0, sizeof(*out_ops));
    out_ops->getattr = bridge_getattr;
    out_ops->readlink = bridge_readlink;
    out_ops->mkdir = bridge_mkdir;
    out_ops->unlink = bridge_unlink;
    out_ops->rmdir = bridge_rmdir;
    out_ops->symlink = bridge_symlink;
    out_ops->rename = bridge_rename;
    out_ops->link = bridge_link;
    out_ops->truncate = bridge_truncate;
    out_ops->open = bridge_open;
    out_ops->read = bridge_read;
    out_ops->write = bridge_write;
    out_ops->release = bridge_release;
    out_ops->readdir = bridge_readdir;
    out_ops->create = bridge_create;
    out_ops->destroy = bridge_destroy;
    return 0;
}

void ntfs3g_bridge_unmount(void) {
    bridge_destroy(NULL);
}
