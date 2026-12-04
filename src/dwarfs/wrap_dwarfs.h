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

/* PL01 可选诊断导出：查询当前实例生效的 block_cache 配置与空闲回收 TTL */
WRAP_API int            dwarfs_get_cache_config(dwarfs_fs_t* fs,
                                                uint64_t* block_cache_max_bytes,
                                                uint64_t* idle_ttl_sec,
                                                int* alloc_mode_mmap);

/* 可选诊断与空闲回收导出：查询解压并发线程数，以及在全局空闲时主动触发块缓存回收 */
WRAP_API int            dwarfs_get_worker_count(dwarfs_fs_t* fs,
                                                uint32_t* num_workers);
WRAP_API int            dwarfs_trim_idle(dwarfs_fs_t* fs,
                                         uint64_t idle_sec);

/* 零开销运行态统计导出：跟踪读请求与 Pooled VirtualAlloc 块复用池命中情况 */
typedef struct {
    uint64_t read_calls;
    uint64_t read_bytes;
    uint64_t block_alloc_calls;
    uint64_t block_pool_hits;
    uint64_t block_os_allocs;
    uint64_t block_os_frees;
    uint64_t block_alloc_bytes_total;
    uint64_t block_active_bytes;
    uint64_t block_pooled_bytes;
} dwarfs_stats_t;

WRAP_API int            dwarfs_get_stats(dwarfs_fs_t* fs,
                                         dwarfs_stats_t* out);

#ifdef __cplusplus
}
#endif
