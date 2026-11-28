/**
 * @file wrap_dwarfs.h
 *
 * DwarFS Reader C API — 用 MSVC 编译，暴露纯 C 接口。
 * unionfs.dll (MinGW) 通过 LoadLibrary 调用此 DLL。
 */

#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(WRAP_DWARFS_BUILD)
#  define WRAP_API __declspec(dllexport)
#else
#  define WRAP_API __declspec(dllimport)
#endif

/* ----------------------------------------------------------------- */
/*  Types                                                             */
/* ----------------------------------------------------------------- */

typedef struct dwarfs_fs   dwarfs_fs_t;
typedef struct dwarfs_dir  dwarfs_dir_t;
typedef struct dwarfs_file dwarfs_file_t;

typedef enum {
    DWARFS_FILE   = 0100000,
    DWARFS_DIR    = 0040000,
    DWARFS_SYMLINK = 0120000,
} dwarfs_file_type_t;

typedef struct {
    uint64_t      size;
    uint64_t      ino;
    uint32_t      mode;
    dwarfs_file_type_t type;
    int64_t       mtime;
} dwarfs_stat_t;

typedef struct {
    char          name[512];
    dwarfs_stat_t stat;
} dwarfs_dirent_t;

/* ----------------------------------------------------------------- */
/*  Filesystem operations                                            */
/* ----------------------------------------------------------------- */

WRAP_API dwarfs_fs_t* dwarfs_open(const wchar_t* image_path);
/*
 * 从调用方已授权、已验证 final 的只读文件映射 section 打开镜像。
 * section_handle 由调用方保有；本函数复制只读句柄，失败也不会关闭原句柄。
 * 严禁在此入口按路径重新打开源文件；size 必须是已验证 final 的准确字节数。
 * 该接口属于可选新版 reader DLL；调用方须先检查导出是否存在。
 */
WRAP_API dwarfs_fs_t* dwarfs_open_section(void* section_handle, uint64_t size);
WRAP_API void         dwarfs_close(dwarfs_fs_t* fs);
WRAP_API int          dwarfs_stat(dwarfs_fs_t* fs, const char* path, dwarfs_stat_t* out);
WRAP_API const char*  dwarfs_error(dwarfs_fs_t* fs);

/* ----------------------------------------------------------------- */
/*  Directory reading                                                */
/* ----------------------------------------------------------------- */

WRAP_API dwarfs_dir_t*  dwarfs_opendir(dwarfs_fs_t* fs, const char* path);
WRAP_API int            dwarfs_readdir(dwarfs_dir_t* dir, dwarfs_dirent_t* entry);
WRAP_API void           dwarfs_closedir(dwarfs_dir_t* dir);

/* ----------------------------------------------------------------- */
/*  File I/O                                                         */
/* ----------------------------------------------------------------- */

WRAP_API dwarfs_file_t* dwarfs_open_file(dwarfs_fs_t* fs, const char* path);
WRAP_API int64_t        dwarfs_read(dwarfs_file_t* f, char* buf, uint64_t size, uint64_t offset);
WRAP_API void           dwarfs_close_file(dwarfs_file_t* f);

#ifdef __cplusplus
}
#endif
