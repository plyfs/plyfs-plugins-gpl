/**
 * @file winfsp_adapter.h
 *
 * WinFsp 适配器 — 将 OverlayFs 连接到 WinFsp FSP_FILE_SYSTEM_INTERFACE。
 */

#pragma once
#include "unionfs/overlayfs.h"
#include "unionfs/overlay_view_source.h"
#include "vfsbridge/vfsbridge.h"
#include "vfsbridge/view_mutation.h"
#include "frontends/common/overlay_meta_cache.h"
#include <winfsp/winfsp.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#define OVERLAYFS_ALLOCATION_UNIT  4096
#define OVERLAYFS_FULLPATH_SIZE    (MAX_PATH + FSP_FSCTL_TRANSACT_PATH_SIZEMAX / sizeof(WCHAR))

/// Per-file context stored in WinFsp's file context
struct OverlayFileContext {
    FileHandle handle = nullptr;   // Backend 不透明文件句柄；lower 目录没有文件句柄
    Layer      layer = Layer::NotFound;
    int        lower_index = -1;  // 来源 lower 下标（SL-9：多 lower 时必须精确回读）
    bool       is_directory = false;
    std::wstring path;            // Relative path from mount point
    PVOID      dir_buffer = nullptr; // Directory buffer for ReadDirectory
    bool       delete_on_cleanup = false;

    // Cached readdir state (for incremental directory enumeration)
    std::vector<DirEntry> readdir_cache;
    size_t                readdir_index = 0;
    bool       modified = false;
    bool       deleted = false;
    bool       opened_for_write = false;
    bool       is_sparse_cow = false;  // 上层稀疏 COW 文件标记（避免每次 CbRead/CbWrite 探测 .cowmap）
    FileStat   cached_stat{};      // Lower 不可变元数据缓存（CbGetFileInfo 零锁快路径）
    bool       has_cached_stat = false;
    std::atomic<bool> handle_opened{false};
    std::mutex open_mu;
};

/// Per-filesystem context stored in FSP_FILE_SYSTEM->UserContext
struct OverlayFsContext {
    explicit OverlayFsContext(bool dynamic_lower = false)
        : dynamic_metadata(dynamic_lower),
          meta_cache(dynamic_lower ? 0 : OverlayMetaCache::kDefaultCapacity),
          dir_case_cache(dynamic_lower ? 0 : 8192) {}
    std::unique_ptr<OverlayFs> overlay;
    std::shared_ptr<OverlayViewSource> view_source;
    std::shared_ptr<ViewMutationDispatcher> mutation_dispatcher;
    std::wstring volume_prefix;   // Volume prefix (e.g., \foo\bar)
    std::wstring upper_root;      // 原始上层 NTFS 根路径（供 CbGetDirInfoByName O(1) 还原真实大小写）
    std::wstring upper_root_file_name; // FileNameInfo 返回的卷内规范路径，用于校验无跨卷/联接重定向并提取精确大小写
    DWORD upper_root_volume_serial = 0;
    std::vector<std::wstring> lower_ntfs_roots; // 每个 lower 对应的 NTFS 根路径（非 NTFS 后端为空）
    bool upper_is_ntfs = true;    // false 时 upper 为非 NTFS 插件后端（不得将 FileHandle 强转为 Win32 HANDLE）
    bool upper_is_slab = false;   // true 时 upper 为单文件日志型 SlabBackend（内置 O(1) 大小写保留与高速路径）
    bool query_upper_space = false; // 本地盘符路径可直接查询容量，不缓存卷根或剩余空间
    bool read_only = false;       // 只读零盘写入模式（内核 ReadOnlyVolume + 回调双重拒绝写操作）
    bool has_case_sensitive_backend = false; // 存在非 NTFS 后端时启用 CaseSensitiveSearch=0 大小写路径还原
    const bool dynamic_metadata;
#ifdef FASTFS_WINFSP_CREATE_DIAGNOSTICS
    FSP_FILE_SYSTEM_OPERATION *original_operations[FspFsctlTransactKindCount]{};
#endif
    OverlayMetaCache meta_cache;  // 共享有界 LRU 元数据缓存，按挂载实例隔离、卸载即释放
    std::mutex dir_case_mu;
    plyfs::BoundedLruCache<std::wstring, std::wstring> dir_case_cache;
    // SlabUpper-only caches (never alter NtfsBackend live-query behavior)
    std::mutex slab_vol_mu;
    uint64_t slab_vol_tick_ms = 0;
    uint64_t slab_vol_total = 0;
    uint64_t slab_vol_free = 0;
    std::mutex slab_lower_absent_mu;
    plyfs::BoundedLruCache<std::wstring, bool> slab_lower_absent_dirs{4096};
};

/// 创建 OverlayFs 并返回 WinFsp 文件系统。
/// lower_paths：从底到顶的只读层（目录、镜像或 Archive），可为空。
NTSTATUS OverlayFsCreate(
    const std::wstring &upper_path,
    const std::vector<std::wstring> &lower_paths,
    const std::wstring &mount_point,
    const std::wstring &volume_prefix,
    FSP_FILE_SYSTEM **out_filesystem);

/// FA14.01：支持指定 upper 后端名称（为空时默认 "ntfs"）与只读零写入模式的 OverlayFs 创建入口。
NTSTATUS OverlayFsCreateWithUpperBackend(
    const std::wstring &upper_path,
    const std::string &upper_backend_name,
    const std::vector<std::wstring> &lower_paths,
    const std::wstring &mount_point,
    const std::wstring &volume_prefix,
    FSP_FILE_SYSTEM **out_filesystem,
    bool read_only = false,
    const FrontendConfig *overlay_config = nullptr);

/// 删除 OverlayFs 文件系统
void OverlayFsDelete(FSP_FILE_SYSTEM *filesystem);

/// 获取文件系统持有的 OverlayFs（非 owning；filesystem 删除后失效）。
OverlayFs *OverlayFsGet(FSP_FILE_SYSTEM *filesystem);

/// 获取该文件系统发布的只读视图；生命周期由 FSP 文件系统持有。
std::shared_ptr<OverlayViewSource> OverlayFsViewSourceGet(
    FSP_FILE_SYSTEM *filesystem);

/// 从 WinFsp 回调向视图订阅者发布变更。
void OverlayFsNotifyChange(FSP_FILE_SYSTEM *filesystem,
                           const ViewChange &change);

/// 绑定宿主/前端拥有的修改完成分发器（不转移所有权或关闭权）。
void OverlayFsSetMutationDispatcher(
    FSP_FILE_SYSTEM *filesystem,
    std::shared_ptr<ViewMutationDispatcher> dispatcher);

/// PL01: 裁剪当前挂载实例的 lower 元数据缓存及各后端空闲缓存。
void OverlayFsTrimIdleCaches(FSP_FILE_SYSTEM *filesystem, uint64_t idle_sec);
