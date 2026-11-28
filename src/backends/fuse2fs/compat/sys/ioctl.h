#ifndef UNIONFS_FUSE2FS_COMPAT_SYS_IOCTL_H
#define UNIONFS_FUSE2FS_COMPAT_SYS_IOCTL_H
static inline int ioctl(int fd, unsigned long request, ...) {
    (void)fd; (void)request; return -1;
}
#endif
