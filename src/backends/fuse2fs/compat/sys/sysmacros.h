#ifndef UNIONFS_FUSE2FS_COMPAT_SYS_SYSMACROS_H
#define UNIONFS_FUSE2FS_COMPAT_SYS_SYSMACROS_H

#ifndef makedev
#define makedev(maj, min) ((((unsigned int)(maj)) << 8) | ((unsigned int)(min) & 0xff))
#define major(dev) (((unsigned int)(dev) >> 8) & 0xff)
#define minor(dev) ((unsigned int)(dev) & 0xff)
#endif

#endif
