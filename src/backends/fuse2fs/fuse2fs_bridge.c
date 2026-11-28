#include "fuse2fs_bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static inline char *fuse2fs_compat_realpath(const char *path, char *resolved) {
    (void)path; (void)resolved; return NULL;
}
#define realpath fuse2fs_compat_realpath

static inline unsigned int fuse2fs_compat_getuid(void) { return 0; }
static inline unsigned int fuse2fs_compat_getgid(void) { return 0; }
static inline unsigned int fuse2fs_compat_geteuid(void) { return 0; }
static inline unsigned int fuse2fs_compat_getegid(void) { return 0; }
#define getuid fuse2fs_compat_getuid
#define getgid fuse2fs_compat_getgid
#define geteuid fuse2fs_compat_geteuid
#define getegid fuse2fs_compat_getegid

struct fuse2fs_compat_stat {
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

static inline int fuse2fs_compat_stat(const char *path, struct fuse2fs_compat_stat *st) {
    (void)path;
    if (st) memset(st, 0, sizeof(*st));
    return -1;
}

static void copy_f2fs_stat_to_sys(const struct fuse2fs_compat_stat *src, struct stat *dst) {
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

#define stat fuse2fs_compat_stat
#include "fuse.h"
#include "ext2fs/ext2_fs.h"
#include "ext2fs/ext2fs.h"
extern io_manager unix_io_manager;

#define main fuse2fs_unused_main
#include "../../../third_party/e2fsprogs/misc/fuse2fs.c"
#undef main
#undef stat

static int f2fs_getattr(const char *path, struct stat *stbuf) {
    struct fuse2fs_compat_stat cst;
    memset(&cst, 0, sizeof(cst));
    int rc = fs_ops.getattr(path, &cst);
    if (rc == 0 && stbuf)
        copy_f2fs_stat_to_sys(&cst, stbuf);
    return rc;
}

static int f2fs_readlink(const char *path, char *buf, size_t size) {
    return fs_ops.readlink(path, buf, size);
}

static int f2fs_mkdir(const char *path, uint32_t mode) {
    return fs_ops.mkdir(path, (mode_t)mode);
}

static int f2fs_unlink(const char *path) {
    return fs_ops.unlink(path);
}

static int f2fs_rmdir(const char *path) {
    return fs_ops.rmdir(path);
}

static int f2fs_symlink(const char *target, const char *linkpath) {
    return fs_ops.symlink(target, linkpath);
}

static int f2fs_rename(const char *from, const char *to) {
    return fs_ops.rename(from, to);
}

static int f2fs_link(const char *target, const char *linkpath) {
    return fs_ops.link(target, linkpath);
}

static int f2fs_truncate(const char *path, uint64_t size) {
    return fs_ops.truncate(path, (off_t)size);
}

static int f2fs_open(const char *path, struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    int rc = fs_ops.open(path, &ffi);
    if (fi)
        fi->fh = ffi.fh;
    return rc;
}

static int f2fs_read(const char *path, char *buf, size_t size, int64_t offset,
                     struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    return fs_ops.read(path, buf, size, (off_t)offset, &ffi);
}

static int f2fs_write(const char *path, const char *buf, size_t size, int64_t offset,
                      struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    return fs_ops.write(path, buf, size, (off_t)offset, &ffi);
}

static int f2fs_release(const char *path, struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    return fs_ops.release(path, &ffi);
}

static int f2fs_readdir(const char *path, void *buf, plyfs_fuse_fill_dir_t filler,
                        int64_t offset, struct plyfs_fuse_file_info *fi) {
    struct fuse_file_info ffi;
    memset(&ffi, 0, sizeof(ffi));
    if (fi) {
        ffi.flags = fi->flags;
        ffi.fh = fi->fh;
    }
    int opened = 0;
    if (fs_ops.opendir) {
        int orc = fs_ops.opendir(path, &ffi);
        if (orc != 0)
            return orc;
        opened = 1;
    }
    int rc = fs_ops.readdir(path, buf, (fuse_fill_dir_t)filler, (off_t)offset, &ffi);
    if (opened && fs_ops.releasedir)
        fs_ops.releasedir(path, &ffi);
    return rc;
}

static int f2fs_create(const char *path, uint32_t mode, struct plyfs_fuse_file_info *fi) {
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
    int rc = fs_ops.create(path, (mode_t)mode, &ffi);
    if (fi)
        fi->fh = ffi.fh;
    return rc;
}

static void *f2fs_init(void *conn) {
    (void)conn;
    struct fuse_conn_info ci;
    memset(&ci, 0, sizeof(ci));
    return fs_ops.init(&ci);
}

static void f2fs_destroy(void *priv) {
    struct fuse2fs *ff = (struct fuse2fs *)priv;
    fs_ops.destroy(priv);
    if (ff) {
        if (ff->fs) {
            ext2fs_close_free(&ff->fs);
            ff->fs = NULL;
        }
        global_fs = NULL;
        free(ff);
    }
}

int fuse2fs_bridge_mount(const char *dev_name, int readonly,
                         struct plyfs_fuse_operations *out_ops,
                         void **out_priv) {
    if (!dev_name || !out_ops || !out_priv)
        return -EINVAL;

    struct fuse2fs *ff = (struct fuse2fs *)calloc(1, sizeof(*ff));
    if (!ff)
        return -ENOMEM;

    ff->magic = FUSE2FS_MAGIC;
    ff->device = dev_name;
    ff->ro = readonly ? 1 : 0;
    ff->kernel = 0;

    int flags = EXT2_FLAG_SOFTSUPP_FEATURES | EXT2_FLAG_64BITS | EXT2_FLAG_THREADS;
    if (!ff->ro)
        flags |= EXT2_FLAG_RW;

    ext2_filsys fs = NULL;
    errcode_t err = ext2fs_open2(dev_name, "offset=0", flags, 0, 0, unix_io_manager, &fs);
    if (err && !ff->ro) {
        flags &= ~EXT2_FLAG_RW;
        ff->ro = 1;
        err = ext2fs_open2(dev_name, "offset=0", flags, 0, 0, unix_io_manager, &fs);
    }
    if (err || !fs) {
        fprintf(stderr, "[fuse2fs_bridge] ext2fs_open2 failed: %ld (%s)\n", (long)err, error_message(err));
        free(ff);
        return -EIO;
    }

    global_fs = fs;
    ff->fs = fs;
    fs->priv_data = ff;
    ff->blocklog = u_log2(fs->blocksize);
    ff->blockmask = fs->blocksize - 1;

    int sup_err = fuse2fs_check_support(ff);
    if (sup_err) {
        fprintf(stderr, "[fuse2fs_bridge] fuse2fs_check_support failed: %d\n", sup_err);
        ext2fs_close_free(&ff->fs);
        global_fs = NULL;
        free(ff);
        return -ENOTSUP;
    }
    if (ext2fs_has_feature_shared_blocks(fs->super))
        ff->ro = 1;

    if (fs->flags & EXT2_FLAG_RW) {
        if (ext2fs_has_feature_journal_needs_recovery(fs->super)) {
            err = ext2fs_run_ext3_journal(&fs);
            if (err) {
                ext2fs_close_free(&fs);
                global_fs = NULL;
                free(ff);
                return -EIO;
            }
            global_fs = fs;
            ff->fs = fs;
        }
        if ((err = ext2fs_read_inode_bitmap(fs)) || (err = ext2fs_read_block_bitmap(fs))) {
            fprintf(stderr, "[fuse2fs_bridge] read bitmaps failed: %ld\n", (long)err);
            ext2fs_close_free(&fs);
            global_fs = NULL;
            free(ff);
            return -EIO;
        }
    }

    memset(out_ops, 0, sizeof(*out_ops));
    out_ops->getattr = f2fs_getattr;
    out_ops->readlink = f2fs_readlink;
    out_ops->mkdir = f2fs_mkdir;
    out_ops->unlink = f2fs_unlink;
    out_ops->rmdir = f2fs_rmdir;
    out_ops->symlink = f2fs_symlink;
    out_ops->rename = f2fs_rename;
    out_ops->link = f2fs_link;
    out_ops->truncate = f2fs_truncate;
    out_ops->open = f2fs_open;
    out_ops->read = f2fs_read;
    out_ops->write = f2fs_write;
    out_ops->release = f2fs_release;
    out_ops->readdir = f2fs_readdir;
    out_ops->create = f2fs_create;
    out_ops->init = f2fs_init;
    out_ops->destroy = f2fs_destroy;
    *out_priv = ff;
    return 0;
}
