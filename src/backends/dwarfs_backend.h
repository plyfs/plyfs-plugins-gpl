#pragma once
#include "vfsbridge/backend.h"
#include "dwarfs_cache.h"
#include <windows.h>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

/**
 * DwarfsBackend — reads a DwarFS compressed image.
 *
 * Uses LoadLibrary to load dwarfs.dll at runtime.  uwfs.dll never
 * links against dwarfs code directly.  If dwarfs.dll is absent,
 * construction fails and is_loaded() returns false.
 */
class DwarfsBackend : public Backend {
public:
    explicit DwarfsBackend(const std::wstring &image_path);
    /**
     * 从已验证 final 的只读 section 初始化，不按 image_path 回退。
     * 调用方必须在 Backend 及全部 reader/segment 消亡前保持 Service pin；
     * 句柄由 dwarfs.dll 复制，调用方仍负责关闭原句柄。
     */
    DwarfsBackend(HANDLE verified_readonly_section, uint64_t size);
    ~DwarfsBackend() override;

    int stat(const std::wstring &path, FileStat *out) override;
    int open(const std::wstring &path, FileHandle *out, bool writeable = false) override;
    int create(const std::wstring &path, uint32_t file_attributes, FileHandle *out) override;
    int read(FileHandle fh, void *buf, size_t size, uint64_t offset, size_t *bytes_read) override;
    int write(FileHandle fh, const void *buf, size_t size, uint64_t offset, size_t *bytes_written) override;
    int close(FileHandle fh) override;
    int readdir(const std::wstring &path, std::vector<DirEntry> *out) override;
    int mkdir(const std::wstring &path) override;
    int unlink(const std::wstring &path) override;
    int rmdir(const std::wstring &path) override;
    int rename(const std::wstring &from, const std::wstring &to) override;
    bool is_readonly() const override { return true; }
    std::wstring base_path() const override { return image_path_; }
    int create_sparse(const std::wstring &, uint64_t, uint32_t, FileHandle *) override { return EROFS; }
    int query_block(const std::wstring &, uint64_t, bool *) override { return EROFS; }
    int mark_block(const std::wstring &, uint64_t) override { return EROFS; }
    int snapshot(const std::wstring &, const std::wstring &) override { return EROFS; }
    int rollback(const std::wstring &, const std::wstring &) override { return EROFS; }
    bool is_loaded() const { return dll_ != nullptr && fs_ != nullptr; }

    void configure_cache(const BackendCacheHints &hints) override;
    void trim_idle_caches(uint64_t idle_sec) override;
    std::string format_cache_stats() const override;

    struct BackendCacheStats {
        size_t dir_cache_dirs = 0;
        size_t dir_cache_entries = 0;
        size_t dir_cache_max_entries = 0;
        size_t neg_cache_entries = 0;
        size_t neg_cache_max_entries = 0;
        DwarfsCacheStats dwarfs_cache;
    };
    BackendCacheStats cache_stats() const;
    void set_metadata_cache_limits(size_t dir_max_entries, size_t neg_max_entries);

private:
    std::wstring image_path_;
    HMODULE      dll_ = nullptr;

    /* Opaque types matching dwarfs.dll C API */
    struct dwarfs_fs   { void* _[8]; };
    struct dwarfs_dir  { void* _[4]; };
    struct dwarfs_file { void* _[2]; };
    struct dwarfs_stat_t {
        uint64_t size, ino; uint32_t mode; int type; int64_t mtime;
    };
    struct dwarfs_dirent_t {
        char name[512]; dwarfs_stat_t stat;
    };

    /* Function pointer typedefs for dwarfs.dll C API */
    typedef dwarfs_fs*   (*PFN_dwarfs_open)(const wchar_t*);
    typedef dwarfs_fs*   (*PFN_dwarfs_open_section)(void*, uint64_t);
    typedef void         (*PFN_dwarfs_close)(dwarfs_fs*);
    typedef int          (*PFN_dwarfs_stat)(dwarfs_fs*, const char*, dwarfs_stat_t*);
    typedef const char*  (*PFN_dwarfs_error)(dwarfs_fs*);
    typedef dwarfs_dir*  (*PFN_dwarfs_opendir)(dwarfs_fs*, const char*);
    typedef int          (*PFN_dwarfs_readdir)(dwarfs_dir*, dwarfs_dirent_t*);
    typedef void         (*PFN_dwarfs_closedir)(dwarfs_dir*);
    typedef dwarfs_file* (*PFN_dwarfs_open_file)(dwarfs_fs*, const char*);
    typedef int64_t      (*PFN_dwarfs_read)(dwarfs_file*, char*, uint64_t, uint64_t);
    typedef void         (*PFN_dwarfs_close_file)(dwarfs_file*);
    struct dwarfs_stats_t {
        uint64_t read_calls;
        uint64_t read_bytes;
        uint64_t block_alloc_calls;
        uint64_t block_pool_hits;
        uint64_t block_os_allocs;
        uint64_t block_os_frees;
        uint64_t block_alloc_bytes_total;
        uint64_t block_active_bytes;
        uint64_t block_pooled_bytes;
    };

    typedef int          (*PFN_dwarfs_trim_idle)(dwarfs_fs*, uint64_t);
    typedef int          (*PFN_dwarfs_get_stats)(dwarfs_fs*, dwarfs_stats_t*);

    PFN_dwarfs_open       fp_open       = nullptr;
    PFN_dwarfs_open_section fp_open_section = nullptr;
    PFN_dwarfs_close      fp_close      = nullptr;
    PFN_dwarfs_stat       fp_stat       = nullptr;
    PFN_dwarfs_error      fp_error      = nullptr;
    PFN_dwarfs_opendir    fp_opendir    = nullptr;
    PFN_dwarfs_readdir    fp_readdir    = nullptr;
    PFN_dwarfs_closedir   fp_closedir   = nullptr;
    PFN_dwarfs_open_file  fp_open_file  = nullptr;
    PFN_dwarfs_read       fp_read       = nullptr;
    PFN_dwarfs_close_file fp_close_file = nullptr;
    PFN_dwarfs_trim_idle  fp_trim_idle  = nullptr;
    PFN_dwarfs_get_stats  fp_get_stats  = nullptr;

    /* File type constants matching dwarfs C API */
    enum { DWARFS_FILE=0100000, DWARFS_DIR=0040000, DWARFS_SYMLINK=0120000 };

    dwarfs_fs* fs_ = nullptr;

    // 轻量文件句柄：直接持有 dwarfs_file*（纯内存 inode 包装，零 OS 句柄），
    // 小文件走 L1 DwarfsCache::data_，大文件完全无锁直调 dwarfs_read。
    struct FileHandleInternal {
        std::string path;          // resolve 后的 UTF-8 路径
        dwarfs_file *dfh = nullptr;
        uint64_t file_size = 0;
        bool is_dir = false;
    };

    /* ---------------------------------------------------------------- */
    /*  大小写不敏感查找                                                 */
    /*  Windows 文件系统语义大小写不敏感，但 dwarfs 镜像（Linux 创建）    */
    /*  大小写敏感。DwarfsBackend 必须把调用方传入的任意大小写路径        */
    /*  解析为镜像中的实际路径。镜像 immutable，解析结果可安全缓存。      */
    /* ---------------------------------------------------------------- */

    /// 将 Overlay 相对路径（\ 分隔）解析为镜像中的实际大小写路径；
    /// 不存在返回空串。根路径（空串）始终存在。
    std::wstring resolve_case(const std::wstring &path);

    /// 在 parent 目录（空串 = 根）下查找 name 的实际大小写（大小写不敏感）。
    /// 枚举一次后缓存整个目录的条目映射。
    std::wstring find_child_case(const std::wstring &parent, const std::wstring &name);

    static std::wstring to_lower(const std::wstring &s);
    static uint64_t now_ms() noexcept;
    void apply_env_cache_limits();

    struct DirCacheEntry {
        std::vector<std::pair<std::wstring, std::wstring>> children;
        std::list<std::wstring>::iterator lru_it;
        uint64_t last_access_ms = 0;
    };
    struct NegCacheEntry {
        std::list<std::wstring>::iterator lru_it;
        uint64_t last_access_ms = 0;
    };

    mutable std::mutex cache_mutex_;
    std::unordered_map<std::wstring, DirCacheEntry> dir_cache_;
    std::list<std::wstring> dir_lru_;
    size_t dir_total_entries_ = 0;
    size_t dir_max_entries_ = 65536;

    std::unordered_map<std::wstring, NegCacheEntry> neg_cache_;
    std::list<std::wstring> neg_lru_;
    size_t neg_max_entries_ = 16384;
    uint64_t neg_ttl_ms_ = 60000;

    bool has_env_data_cache_override_ = false;
    bool section_mode_ = false;

    bool load_dll();
    void unload_dll();

    // 三层缓存（metadata/handle/data），线程安全懒初始化
    DwarfsCache cache_;
    std::once_flag cache_once_;
    void ensure_cache();
};
