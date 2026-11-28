#ifndef UNIONFS_NTFS3G_COMPAT_SYS_WAIT_H
#define UNIONFS_NTFS3G_COMPAT_SYS_WAIT_H

static inline int waitpid(int pid, int *status, int options) {
    (void)pid; (void)status; (void)options;
    return -1;
}

#endif
