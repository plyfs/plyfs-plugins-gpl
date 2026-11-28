#ifndef UNIONFS_NTFS3G_COMPAT_PWD_H
#define UNIONFS_NTFS3G_COMPAT_PWD_H

#include <stddef.h>

struct passwd {
    char *pw_name;
    char *pw_passwd;
    unsigned int pw_uid;
    unsigned int pw_gid;
    char *pw_gecos;
    char *pw_dir;
    char *pw_shell;
};

static inline struct passwd *getpwnam(const char *name) {
    (void)name;
    return NULL;
}

static inline struct passwd *getpwuid(unsigned int uid) {
    (void)uid;
    return NULL;
}

static inline int getpwnam_r(const char *name, struct passwd *pwd, char *buf,
                           size_t buflen, struct passwd **result) {
    (void)name; (void)pwd; (void)buf; (void)buflen;
    if (result) *result = NULL;
    return 0;
}

#endif
