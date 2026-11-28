#ifndef UNIONFS_NTFS3G_COMPAT_GRP_H
#define UNIONFS_NTFS3G_COMPAT_GRP_H

#include <stddef.h>

struct group {
    char *gr_name;
    char *gr_passwd;
    unsigned int gr_gid;
    char **gr_mem;
};

static inline struct group *getgrnam(const char *name) {
    (void)name;
    return NULL;
}

static inline struct group *getgrgid(unsigned int gid) {
    (void)gid;
    return NULL;
}

static inline int getgrnam_r(const char *name, struct group *grp, char *buf,
                           size_t buflen, struct group **result) {
    (void)name; (void)grp; (void)buf; (void)buflen;
    if (result) *result = NULL;
    return 0;
}

#endif
