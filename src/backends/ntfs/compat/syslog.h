#ifndef UNIONFS_NTFS3G_COMPAT_SYSLOG_H
#define UNIONFS_NTFS3G_COMPAT_SYSLOG_H

#define LOG_ERR     3
#define LOG_WARNING 4
#define LOG_NOTICE  5
#define LOG_INFO    6
#define LOG_DEBUG   7
#define LOG_DAEMON  (3 << 3)
#define LOG_PID     0x01

static inline void openlog(const char *ident, int option, int facility) {
    (void)ident; (void)option; (void)facility;
}
static inline void syslog(int priority, const char *format, ...) {
    (void)priority; (void)format;
}
static inline void closelog(void) {}

#endif
