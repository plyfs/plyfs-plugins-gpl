#ifndef UNIONFS_NTFS3G_COMPAT_FUSE_H
#define UNIONFS_NTFS3G_COMPAT_FUSE_H

#define PLYFS_FUSE_NO_ALIASES 1
#include "backends/fuse_shim/fuse_compat.h"

#include <stdint.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utime.h>

#define FUSE_VERSION 29
#define FUSE_IOCTL_COMPAT (1 << 0)

#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_IFSOCK
#define S_IFSOCK 0140000
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif
#ifndef S_ISFIFO
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#endif
#ifndef S_ISCHR
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#endif
#ifndef S_ISBLK
#define S_ISBLK(m) (((m) & S_IFMT) == S_IFBLK)
#endif

#ifndef O_ACCMODE
#define O_ACCMODE 0003
#endif

struct statvfs {
    unsigned long f_bsize;
    unsigned long f_frsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint64_t f_favail;
    unsigned long f_fsid;
    unsigned long f_flag;
    unsigned long f_namemax;
};

struct fuse_conn_info {
    unsigned proto_major;
    unsigned proto_minor;
    unsigned async_read;
    unsigned max_write;
    unsigned max_readahead;
    unsigned capable;
    unsigned want;
    unsigned max_background;
    unsigned congestion_threshold;
    unsigned reserved[23];
};

struct fuse_file_info {
    int flags;
    unsigned long fh_old;
    int writepage;
    unsigned int direct_io : 1;
    unsigned int keep_cache : 1;
    unsigned int flush : 1;
    unsigned int nonseekable : 1;
    unsigned int flock_release : 1;
    unsigned int padding : 27;
    uint64_t fh;
    uint64_t lock_owner;
};

struct fuse_context {
    void *fuse;
    uint32_t uid;
    uint32_t gid;
    uint32_t pid;
    void *private_data;
    uint32_t umask;
};

typedef int (*fuse_fill_dir_t)(void *buf, const char *name,
                               const struct stat *stbuf, off_t off);

struct fuse_operations {
    int (*getattr)(const char *, struct stat *);
    int (*readlink)(const char *, char *, size_t);
    int (*getdir)(const char *, void *, void *);
    int (*mknod)(const char *, mode_t, dev_t);
    int (*mkdir)(const char *, mode_t);
    int (*unlink)(const char *);
    int (*rmdir)(const char *);
    int (*symlink)(const char *, const char *);
    int (*rename)(const char *, const char *);
    int (*link)(const char *, const char *);
    int (*chmod)(const char *, mode_t);
    int (*chown)(const char *, uint32_t, uint32_t);
    int (*truncate)(const char *, off_t);
    int (*utime)(const char *, struct utimbuf *);
    int (*open)(const char *, struct fuse_file_info *);
    int (*read)(const char *, char *, size_t, off_t, struct fuse_file_info *);
    int (*write)(const char *, const char *, size_t, off_t, struct fuse_file_info *);
    int (*statfs)(const char *, struct statvfs *);
    int (*flush)(const char *, struct fuse_file_info *);
    int (*release)(const char *, struct fuse_file_info *);
    int (*fsync)(const char *, int, struct fuse_file_info *);
    int (*setxattr)(const char *, const char *, const char *, size_t, int);
    int (*getxattr)(const char *, const char *, char *, size_t);
    int (*listxattr)(const char *, char *, size_t);
    int (*removexattr)(const char *, const char *);
    int (*opendir)(const char *, struct fuse_file_info *);
    int (*readdir)(const char *, void *, fuse_fill_dir_t, off_t,
                   struct fuse_file_info *);
    int (*releasedir)(const char *, struct fuse_file_info *);
    int (*fsyncdir)(const char *, int, struct fuse_file_info *);
    void *(*init)(struct fuse_conn_info *conn);
    void (*destroy)(void *);
    int (*access)(const char *, int);
    int (*create)(const char *, mode_t, struct fuse_file_info *);
    int (*ftruncate)(const char *, off_t, struct fuse_file_info *);
    int (*fgetattr)(const char *, struct stat *, struct fuse_file_info *);
    int (*lock)(const char *, struct fuse_file_info *, int cmd, void *flock);
    int (*utimens)(const char *, const struct timespec tv[2]);
    int (*bmap)(const char *, size_t blocksize, uint64_t *idx);
    unsigned int flag_nullpath_ok : 1;
    unsigned int flag_nopath : 1;
    unsigned int flag_utime_omit_ok : 1;
    unsigned int flag_reserved : 29;
    int (*ioctl)(const char *, int cmd, void *arg,
                 struct fuse_file_info *, unsigned int flags, void *data);
    int (*poll)(const char *, struct fuse_file_info *, void *ph, unsigned *reventsp);
};

struct fuse_args {
    int argc;
    char **argv;
    int allocated;
};
#define FUSE_ARGS_INIT(argc, argv) { argc, argv, 0 }

static inline int fuse_opt_add_arg(struct fuse_args *args, const char *arg) {
    (void)args; (void)arg; return -1;
}
static inline void fuse_opt_free_args(struct fuse_args *args) { (void)args; }
static inline void *fuse_mount(const char *mountpoint, struct fuse_args *args) {
    (void)mountpoint; (void)args; return NULL;
}
static inline void fuse_unmount(const char *mountpoint, void *ch) {
    (void)mountpoint; (void)ch;
}
static inline void *fuse_new(void *ch, struct fuse_args *args,
                             const struct fuse_operations *op, size_t op_size, void *user_data) {
    (void)ch; (void)args; (void)op; (void)op_size; (void)user_data; return NULL;
}
static inline void fuse_destroy(void *f) { (void)f; }
static inline void *fuse_get_session(void *f) { (void)f; return NULL; }
static inline int fuse_set_signal_handlers(void *se) { (void)se; return 0; }
static inline void fuse_remove_signal_handlers(void *se) { (void)se; }
static inline int fuse_loop(void *f) { (void)f; return 0; }
static inline int fuse_version(void) { return FUSE_VERSION; }

static inline struct fuse_context *fuse_get_context(void) {
    /* 由 ntfs3g_bridge.c 或 plyfs_fuse_get_context 提供；ntfs-3g 主要用全局 ctx */
    static struct fuse_context dummy = {0};
    struct plyfs_fuse_context *p = plyfs_fuse_get_context();
    dummy.uid = p->uid;
    dummy.gid = p->gid;
    dummy.pid = p->pid;
    dummy.private_data = p->private_data;
    return &dummy;
}

#endif
