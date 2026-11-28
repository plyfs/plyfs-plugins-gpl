#ifndef UNIONFS_NTFS3G_COMPAT_CONFIG_H
#define UNIONFS_NTFS3G_COMPAT_CONFIG_H

#define VERSION "2022.10.3"
#define PACKAGE_VERSION "2022.10.3"
#define PACKAGE_NAME "ntfs-3g"

#ifndef WINDOWS
#define WINDOWS 1
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#ifndef uid_t
typedef uint32_t ntfs_compat_uid_t;
typedef uint32_t ntfs_compat_gid_t;
#define uid_t ntfs_compat_uid_t
#define gid_t ntfs_compat_gid_t
#endif

#define HAVE_WINDOWS_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_UNISTD_H 1
#define HAVE_LIMITS_H 1
#define HAVE_LOCALE_H 1
#define HAVE_CTYPE_H 1
#define HAVE_TIME_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_TIME_H 1

#include <sys/stat.h>
#ifndef S_ISUID
#define S_ISUID 0004000
#endif
#ifndef S_ISGID
#define S_ISGID 0002000
#endif
#ifndef S_ISVTX
#define S_ISVTX 0001000
#endif
#ifndef S_IRGRP
#define S_IRGRP 0000040
#define S_IWGRP 0000020
#define S_IXGRP 0000010
#define S_IRWXG 0000070
#endif
#ifndef S_IROTH
#define S_IROTH 0000004
#define S_IWOTH 0000002
#define S_IXOTH 0000001
#define S_IRWXO 0000007
#endif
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

#ifndef makedev
#define makedev(maj, min) ((((unsigned int)(maj)) << 8) | ((unsigned int)(min) & 0xff))
#define major(dev) (((unsigned int)(dev) >> 8) & 0xff)
#define minor(dev) ((unsigned int)(dev) & 0xff)
#endif

#define HAVE_FFS 1
#define ffs __builtin_ffs

#ifndef srandom
#define srandom srand
#endif
#ifndef random
#define random rand
#endif

static inline unsigned int ntfs3g_compat_getuid(void) { return 0; }
static inline unsigned int ntfs3g_compat_getgid(void) { return 0; }
static inline unsigned int ntfs3g_compat_geteuid(void) { return 0; }
static inline unsigned int ntfs3g_compat_getegid(void) { return 0; }
#ifndef getuid
#define getuid ntfs3g_compat_getuid
#define getgid ntfs3g_compat_getgid
#define geteuid ntfs3g_compat_geteuid
#define getegid ntfs3g_compat_getegid
#endif

#ifndef RTLD_LAZY
#define RTLD_LAZY 1
static inline void *dlopen(const char *filename, int flags) {
    (void)filename; (void)flags;
    return NULL;
}
static inline void *dlsym(void *handle, const char *symbol) {
    (void)handle; (void)symbol;
    return NULL;
}
static inline int dlclose(void *handle) {
    (void)handle;
    return 0;
}
static inline const char *dlerror(void) {
    return "dlopen not supported";
}
#endif

#define HAVE_GETTIMEOFDAY 1
#define HAVE_MEMSET 1
#define HAVE_MEMMOVE 1
#define HAVE_STRCHR 1
#define HAVE_STRDUP 1
#define HAVE_STRERROR 1
#define HAVE_STRTOL 1
#define HAVE_STRTOUL 1
#define HAVE_STRTOLL 1
#define HAVE_STRTOULL 1
#define HAVE_UTIME 1
#define HAVE_SETLOCALE 1
#define HAVE_DAEMON 1

/* MinGW64 没有这些 Linux 专属头/函数 */
/* #undef HAVE_SYSLOG_H */
/* #undef HAVE_SYS_WAIT_H */
/* #undef HAVE_SYS_STATVFS_H */
/* #undef HAVE_SETXATTR */
/* #undef HAVE_UTIMENSAT */
/* #undef HAVE_FORK */
/* #undef HAVE_FFS */
/* #undef HAVE_DAEMON */
/* #undef HAVE_STRSEP */
/* #undef HAVE_REALPATH */

/* fuse.h 内部集成模式标记 */
#define FUSE_INTERNAL 1

#endif
