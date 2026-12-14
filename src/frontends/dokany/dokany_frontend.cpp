/**
 * @file dokany_frontend.cpp
 *
 * DokanFrontend — 基于 Dokany（LGPL v3）的 VfsFrontend 实现。
 *
 * 独立插件（dokany-frontend.dll），许可证边界：本目录是 LGPL 接触点，
 * vfsbridge/unionfs 核心不依赖本插件（宿主显式加载）。
 *
 * 架构与 WinFsp 前端同构：Dokan 回调 → OverlayFs 核心
 *   - ZwCreateFile     → lookup/open/create（COW 自动触发）
 *   - ReadFile/WriteFile → 按 layer 直接调对应 Backend
 *   - FindFiles        → ovl->readdir（union 视图）
 *   - DeleteFile/DeleteDirectory → ovl->delete_path（whiteout 语义）
 *   - MoveFile         → ovl->rename
 *
 * 构建：链接 vfsbridge.dll + dokan2.lib（LGPL v3）
 */

#include "contracts/fastfs_runtime_contract.h"
#include "vfsbridge/vfsbridge.h"
#include "vfsbridge/view_mutation.h"
#include "runtime/mount_plan/format_probe.h"
#include "unionfs/overlayfs.h"
#include "unionfs/overlay_filters.h"
#include "unionfs/overlay_view_source.h"
#include "vfsbridge/backend.h"
#include "frontends/common/null_readonly_upper_backend.h"
#include "frontends/common/overlay_meta_cache.h"
#include "dokany_unmount_guard.h"
#include <windows.h>
#include "dokan.h"
#include <string>
#include <memory>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <cerrno>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef STATUS_MEDIA_WRITE_PROTECTED
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)0xC00000A2L)
#endif
#ifndef STATUS_DISK_FULL
#define STATUS_DISK_FULL ((NTSTATUS)0xC000007FL)
#endif
#ifndef STATUS_NOT_SUPPORTED
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#endif

namespace {

using plyfs::frontends::NullReadOnlyUpperBackend;

bool path_equal_ci(const std::wstring &a, const std::wstring &b) {
    auto norm = [](std::wstring s) {
        while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/'))
            s.pop_back();
        for (auto &c : s) {
            if (c == L'/') c = L'\\';
            else c = static_cast<wchar_t>(towlower(c));
        }
        return s;
    };
    return !a.empty() && !b.empty() && norm(a) == norm(b);
}

bool starts_with_ci(const std::wstring &s, const wchar_t *prefix) {
    const size_t n = wcslen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (towlower(s[i]) != towlower(prefix[i]))
            return false;
    }
    return true;
}

/// 校验句柄指向的是 Dokan 卷挂载点（IO_REPARSE_TAG_MOUNT_POINT 且指向卷设备），
/// 严格排除指向普通盘符目录的用户 junction（如 \??\C:\...）。
bool is_dokan_volume_mount_point_handle(HANDLE h) {
    std::vector<BYTE> buf(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    DWORD bytes = 0;
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0,
                         buf.data(), static_cast<DWORD>(buf.size()), &bytes, nullptr)) {
        return false;
    }
    if (bytes < 16)
        return false;
    const DWORD tag = *reinterpret_cast<const DWORD *>(buf.data());
    if (tag != IO_REPARSE_TAG_MOUNT_POINT)
        return false;
    const USHORT sub_offset = *reinterpret_cast<const USHORT *>(buf.data() + 8);
    const USHORT sub_len = *reinterpret_cast<const USHORT *>(buf.data() + 10);
    const size_t path_buf_base = 16;
    if (sub_len == 0 || (sub_len % sizeof(wchar_t)) != 0 ||
        path_buf_base + sub_offset + sub_len > bytes) {
        return false;
    }
    std::wstring target(
        reinterpret_cast<const wchar_t *>(buf.data() + path_buf_base + sub_offset),
        sub_len / sizeof(wchar_t));
    return starts_with_ci(target, L"\\??\\Volume{") ||
           starts_with_ci(target, L"\\Device\\Volume{") ||
           starts_with_ci(target, L"\\??\\Dokan");
}

} // namespace

// ------------------------------------------------------------------
// 进程级 DokanInit/DokanShutdown 引用计数守卫（支持单进程多实例并发挂载）
// ------------------------------------------------------------------
class DokanLibraryGuard {
public:
    DokanLibraryGuard() {
        std::lock_guard<std::mutex> lk(mutex());
        if (ref_count() == 0)
            DokanInit();
        ++ref_count();
    }
    ~DokanLibraryGuard() {
        std::lock_guard<std::mutex> lk(mutex());
        if (ref_count() > 0 && --ref_count() == 0)
            DokanShutdown();
    }
    DokanLibraryGuard(const DokanLibraryGuard &) = delete;
    DokanLibraryGuard &operator=(const DokanLibraryGuard &) = delete;

private:
    static std::mutex &mutex() {
        static std::mutex m;
        return m;
    }
    static int &ref_count() {
        static int c = 0;
        return c;
    }
};

// (共享元数据缓存由 frontends/common/overlay_meta_cache.h 提供)

// ------------------------------------------------------------------
// 文件上下文（存于 DOKAN_FILE_INFO.Context）
// ------------------------------------------------------------------
struct DokanFileCtx {
    FileHandle fh = nullptr;      // backend 文件句柄（目录或纯属性打开为 nullptr）
    Backend *bk = nullptr;        // 缓存的后端指针，消除读热路径二次查表
    Layer layer = Layer::NotFound;
    int lower_index = -1;         // 来源 lower 下标（SL-9：多 lower 精确回读）
    bool is_dir = false;
    bool is_sparse_cow = false;   // 上层稀疏 COW 文件（读写需经 OverlayFs 合并/标记 .cowmap）
    std::wstring rel_path;
    FileStat cached_stat{};       // Lower 不可变元数据缓存（cb_get_info 零锁快路径）
    bool has_cached_stat = false;
    bool modified = false;
    bool deleted = false;
    bool cleaned_up = false;
    std::atomic<bool> handle_ready{false};
    std::mutex handle_mu;
};

// ------------------------------------------------------------------
// DokanFrontend
// ------------------------------------------------------------------
class DokanFrontend : public VfsFrontend {
public:
    DokanFrontend(const FrontendConfig &config) : config_(config) {
        ready_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        mutation_dispatcher_ = std::make_shared<ViewMutationDispatcher>();
    }

    ~DokanFrontend() override {
        unmount();
        if (ready_event_) {
            CloseHandle(ready_event_);
            ready_event_ = nullptr;
        }
    }

    int mount() override {
        if (mounted_) return 0;
        ResetEvent(ready_event_);
        ready_result_ = EINPROGRESS;
        unmount_guard_.reset();

        // 组装 lower 层（从底到顶）
        std::vector<std::wstring> lower_paths = config_.lower_paths;
        if (lower_paths.empty() && !config_.lower_path.empty())
            lower_paths.push_back(config_.lower_path);

        // 只读判定：显式 READ_ONLY 标志，或未提供 upper_path（非单层可写模式）。
        const bool flag_readonly =
            (config_.mount_flags & FASTFS_MOUNT_FLAG_READ_ONLY) != 0;
        const bool no_upper =
            config_.upper_path.empty() && !config_.single_layer_writable;
        read_only_ = flag_readonly || no_upper;
        const std::string effective_upper_name =
            config_.upper_backend_name.empty() ? std::string("ntfs") : config_.upper_backend_name;
        upper_is_ntfs_ = !read_only_ && (effective_upper_name == "ntfs");

        // 创建 upper 后端：只读挂载使用零 IO 的 NullReadOnlyUpperBackend，
        // 避免在宿主 NTFS 上创建任何上层目录或触发多余元数据查询。
        std::unique_ptr<Backend> upper;
        if (read_only_) {
            upper = std::make_unique<NullReadOnlyUpperBackend>();
        } else {
            if (path_equal_ci(config_.upper_path, config_.mount_point)) {
                error_ = "upper_path cannot equal mount_point for writable Dokan mount";
                return 1;
            }
            const std::string &upper_name = effective_upper_name;
            BackendDescriptor upper_desc;
            if (!vfsbridge_find_backend_desc(upper_name, &upper_desc) ||
                !upper_desc.creator) {
                error_ = "upper backend plugin not loaded: " + upper_name;
                return 1;
            }
            if ((upper_desc.capabilities & BACKEND_CAP_WRITABLE) == 0) {
                error_ = "upper backend is read-only: " + upper_name;
                return 1;
            }
            upper = vfsbridge_create_backend_by_name(upper_name, config_.upper_path);
            if (!upper) {
                error_ = "create upper backend failed (" + upper_name +
                         ", err=" + std::to_string(GetLastError()) + ")";
                return 1;
            }
        }
        const BackendCacheHints cache_hints = load_overlay_backend_cache_hints();
        idle_ttl_sec_ = cache_hints.idle_ttl_sec;
        std::vector<std::unique_ptr<Backend>> lowers;
        for (const auto &lp : lower_paths) {
            std::string bk_name;
            std::wstring effective_lp = lp;
            std::wstring plugin_dll;
            if (!config_.lower_backend_name.empty()) {
                bk_name = config_.lower_backend_name;
            } else {
                BackendPlan plan;
                std::string probe_error;
                if (!vfsbridge_resolve_backend(lp, &plan, &probe_error)) {
                    error_ = probe_error + ": " + to_utf8(lp);
                    return 1;
                }
                bk_name = !plan.backend_name.empty()
                    ? plan.backend_name
                    : std::string(vfsbridge_backend_type_name(plan.backend));
                if (!plan.effective_source_path.empty()) effective_lp = plan.effective_source_path;
                plugin_dll = !plan.plugin_dll.empty()
                    ? plan.plugin_dll
                    : (vfsbridge_backend_plugin_name(plan.backend) ? std::wstring(vfsbridge_backend_plugin_name(plan.backend)) : L"");
            }
            if (!vfsbridge_backend_registered_by_name(bk_name)) {
                error_ = "backend plugin not loaded: " +
                    (!plugin_dll.empty() ? to_utf8(plugin_dll) : bk_name);
                return 1;
            }
            std::unique_ptr<Backend> bk = vfsbridge_create_backend_by_name(bk_name, effective_lp);
            if (!bk) {
                error_ = "open lower failed: " + to_utf8(lp) + " (err=" + std::to_string(GetLastError()) + ")";
                return 1;
            }
            bk->configure_cache(cache_hints);
            lowers.push_back(std::move(bk));
        }

        ovl_ = create_filtered_overlay(std::move(upper), std::move(lowers), config_, cache_hints);
        if (!ovl_) {
            error_ = "failed to initialize submount index";
            return EINVAL;
        }
        {
            std::lock_guard<std::mutex> lock(view_mutex_);
            view_source_ = std::make_shared<OverlayViewSource>(ovl_.get());
        }
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            if (!mutation_dispatcher_)
                mutation_dispatcher_ = std::make_shared<ViewMutationDispatcher>();
        }
        mounted_ = true;
        return 0;
    }

    int run() override {
        if (!mounted_) return 1;

        // Dokan 挂载点要求 "X:\" 或目录路径；若目录尚不存在则自动创建（对齐 ProjFS 与
        // Worker 无预存 identity 时的契约）。
        std::wstring mp = config_.mount_point;
        const bool is_drive_letter =
            (mp.size() == 2 && mp[1] == L':') ||
            (mp.size() == 3 && mp[1] == L':' && (mp[2] == L'\\' || mp[2] == L'/'));
        if (mp.size() == 2 && mp[1] == L':')
            mp.push_back(L'\\');
        active_mount_point_ = mp;

        if (!unmount_guard_.begin_start(mp)) {
            if (ready_result_ == EINPROGRESS)
                signal_ready(ECANCELED);
            return 0;
        }

        // 若上次进程异常退出在挂载点留下了悬空 Dokan 卷联接，先安全自愈再挂载
        cleanup_dangling_mount_point(mp);
        if (!is_drive_letter &&
            GetFileAttributesW(mp.c_str()) == INVALID_FILE_ATTRIBUTES) {
            CreateDirectoryW(mp.c_str(), nullptr);
        }

        DOKAN_OPTIONS opt = {};
        opt.Version = DOKAN_VERSION;
        // 使用官方推荐的 MOUNT_MANAGER（替代易引发异常卸载的 REMOVABLE），
        // 只读模式叠加 WRITE_PROTECT 由内核与回调双重拦截写入。
        opt.Options = DOKAN_OPTION_MOUNT_MANAGER;
        // Dokany 2.x 的 DOKAN_OPTION_ALLOW_IPC_BATCHING 在 2.1~2.3.1 存在 BOOLEAN 截断导致
        // ERROR_NO_SYSTEM_RESOURCES 超时并触发驱动自动卸载的缺陷（dokan-dev/dokany#1340），
        // 进而放大卸载竞态（#1335）。默认关闭，仅在显式设置 PLYFS_DOKANY_IPC_BATCHING=1 时开启。
        if (read_overlay_env_u64(L"PLYFS_DOKANY_IPC_BATCHING", 0ULL, 1ULL) != 0)
            opt.Options |= DOKAN_OPTION_ALLOW_IPC_BATCHING;
        if (read_only_)
            opt.Options |= DOKAN_OPTION_WRITE_PROTECT;
        opt.GlobalContext = reinterpret_cast<ULONG64>(this);
        opt.MountPoint = const_cast<wchar_t *>(mp.c_str());
        // 默认放宽到 60s（可通过 PLYFS_DOKANY_TIMEOUT_MS 在 [15000, 300000] 内调优），
        // 降低高并发 I/O 或重启后清理场景下 DokanTimeoutThread 与正常卸载竞态触发 #1335 的概率。
        uint64_t timeout_ms = read_overlay_env_u64(L"PLYFS_DOKANY_TIMEOUT_MS", 60000ULL, 300000ULL);
        if (timeout_ms < 15000ULL) {
            timeout_ms = 15000ULL;
        }
        opt.Timeout = static_cast<ULONG>(timeout_ms);
        opt.AllocationUnitSize = 4096;
        opt.SectorSize = 512;

        DOKAN_OPERATIONS ops = {};
        ops.ZwCreateFile        = cb_create;
        ops.Cleanup             = cb_cleanup;
        ops.CloseFile           = cb_close;
        ops.ReadFile            = cb_read;
        ops.WriteFile           = cb_write;
        ops.FlushFileBuffers    = cb_flush;
        ops.GetFileInformation  = cb_get_info;
        ops.FindFiles           = cb_find_files;
        ops.FindFilesWithPattern = cb_find_files_with_pattern;
        ops.DeleteFile          = cb_delete_file;
        ops.DeleteDirectory     = cb_delete_dir;
        ops.MoveFile            = cb_move;
        ops.SetEndOfFile        = cb_set_eof;
        ops.SetAllocationSize   = cb_set_alloc;
        ops.SetFileAttributes   = cb_set_attrs;
        ops.SetFileTime         = cb_set_time;
        ops.GetDiskFreeSpace    = cb_free_space;
        ops.GetVolumeInformation = cb_volume_info;
        ops.GetFileSecurity     = cb_get_security;
        ops.Mounted             = cb_mounted;
        ops.Unmounted           = cb_unmounted;

        start_idle_trim_thread();
        int rc = DOKAN_ERROR;
        {
            DokanLibraryGuard dokan_guard;
            rc = DokanMain(&opt, &ops);
        }
        unmount_guard_.on_run_exited();
        join_deferred_stop_thread();
        stop_idle_trim_thread();
        if (rc != DOKAN_SUCCESS) {
            error_ = "DokanMain failed (rc=" + std::to_string(rc) +
                     ", win32=" + std::to_string(GetLastError()) + ")";
            fprintf(stderr, "[Dokan] %s\n", error_.c_str());
            fflush(stderr);
        }

        // Dokany 卸载后若挂载点残留悬空卷联接（ERROR_NO_SUCH_DEVICE），
        // 只清理 Dokan 卷联接本体并还原成普通空目录。
        cleanup_mount_point(mp);

        if (ready_result_ == EINPROGRESS)
            signal_ready(EIO);
        return rc == DOKAN_SUCCESS ? 0 : 1;
    }

    void stop() override {
        std::wstring mp;
        if (unmount_guard_.request_stop(&mp)) {
            invoke_remove_mount_point_serialized(mp);
        }
    }

    int wait_ready(uint32_t timeout_ms) override {
        if (!ready_event_)
            return EIO;
        DWORD wait = WaitForSingleObject(ready_event_, timeout_ms);
        if (wait == WAIT_OBJECT_0)
            return ready_result_.load();
        return wait == WAIT_TIMEOUT ? ETIMEDOUT : EIO;
    }

    std::shared_ptr<VfsViewSource> view_source() override {
        std::lock_guard<std::mutex> lock(view_mutex_);
        return view_source_;
    }

    std::shared_ptr<ViewMutationSource> mutation_source() override {
        std::lock_guard<std::mutex> lock(mutation_mutex_);
        return mutation_dispatcher_;
    }

    void unmount() override {
        stop();
        join_deferred_stop_thread();
        stop_idle_trim_thread();
        append_worker_stats_log("unmount");
        detach_view_source();
        close_mutation_dispatcher();
        meta_cache_.clear();
        ovl_.reset();
        mounted_ = false;
    }

    const char *name() const override { return "Dokan"; }

    const std::string &last_error() const override { return error_; }

private:
    // ------------------------------------------------------------------
    // 工具
    // ------------------------------------------------------------------
    static DokanFrontend *self_from(PDOKAN_FILE_INFO fi) {
        if (!fi || !fi->DokanOptions) return nullptr;
        return reinterpret_cast<DokanFrontend *>(fi->DokanOptions->GlobalContext);
    }

    void notify_change(ViewChangeKind kind, const std::wstring &path) {
        std::lock_guard<std::mutex> lock(view_mutex_);
        if (view_source_)
            view_source_->notify_change(ViewChange{kind, path, 0});
    }

    void notify_mutation(ViewMutationKind kind, ViewMutationScope scope,
                         const std::wstring &path,
                         ViewMutationScope dst_scope = ViewMutationScope::Path,
                         const std::wstring &dst_path = L"") {
        if (path.empty()) return;
        if (kind == ViewMutationKind::Renamed && dst_path.empty()) return;
        std::shared_ptr<ViewMutationDispatcher> disp;
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            disp = mutation_dispatcher_;
        }
        if (!disp) return;
        ViewMutation ev{kind, scope, path};
        if (kind == ViewMutationKind::Renamed) {
            ev.destination_scope = dst_scope;
            ev.destination_path = dst_path;
        }
        disp->publish(ev);
    }

    /// 清理 Dokany 卸载后残留的挂载点联接（悬空卷联接）。
    ///
    /// Dokany 把目录挂载点实现成指向卷设备的 reparse point；卸载后若联接本体残留，
    /// 目标卷消失 → 目录"存在但不可访问"（ERROR_NO_SUCH_DEVICE）。只处理指向卷设备的
    /// IO_REPARSE_TAG_MOUNT_POINT，用户 symlink/junction 一律不动；盘符挂载跳过。
    static void cleanup_mount_point(const std::wstring &mp) {
        if (mp.empty()) return;
        // 盘符挂载点（"M:" / "M:\"）不是目录联接，不能删
        if ((mp.size() == 2 || mp.size() == 3) && mp[1] == L':') return;

        // 目标卷已消失：必须绕过 reparse 解析打开本体，普通打开会失败
        HANDLE h = CreateFileW(mp.c_str(), FILE_READ_ATTRIBUTES | DELETE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE) return;

        const bool is_dokan_mp = is_dokan_volume_mount_point_handle(h);
        CloseHandle(h);
        if (!is_dokan_mp) return;

        // RemoveDirectoryW 删的是联接本体（不触碰目标）；随后补回普通空目录
        if (RemoveDirectoryW(mp.c_str()))
            CreateDirectoryW(mp.c_str(), nullptr);
    }

    /// 挂载前检测：仅当目录已经是"目标卷消失的悬空 Dokan 卷联接"时才清理还原，
    /// 绝不触碰仍在活跃服务中的挂载点或普通用户目录。
    static void cleanup_dangling_mount_point(const std::wstring &mp) {
        if (mp.empty()) return;
        if ((mp.size() == 2 || mp.size() == 3) && mp[1] == L':') return;

        HANDLE normal = CreateFileW(mp.c_str(), FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                                    nullptr);
        if (normal != INVALID_HANDLE_VALUE) {
            CloseHandle(normal);
            return;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_NO_SUCH_DEVICE && err != ERROR_FILE_NOT_FOUND &&
            err != ERROR_PATH_NOT_FOUND && err != ERROR_INVALID_FUNCTION &&
            err != ERROR_BAD_NETPATH) {
            return;
        }
        cleanup_mount_point(mp);
    }

    static std::string to_utf8(const std::wstring &ws) {
        if (ws.empty()) return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                                       nullptr, 0, nullptr, nullptr);
        if (len <= 0) return "?";
        std::string out((size_t)len, '\0');
        WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                            out.data(), len, nullptr, nullptr);
        return out;
    }

    static std::wstring rel_path(LPCWSTR file_name) {
        if (!file_name || !*file_name) return {};
        // Dokan 路径以 \ 开头（相对卷根），直接跳过首字符避免二次构造拷贝
        if (file_name[0] == L'\\') return std::wstring(file_name + 1);
        return std::wstring(file_name);
    }

    static void stat_to_finfo(const FileStat &st, BY_HANDLE_FILE_INFORMATION *fi) {
        ZeroMemory(fi, sizeof(*fi));
        fi->dwFileAttributes = st.attributes;
        if (st.is_directory) fi->dwFileAttributes |= FILE_ATTRIBUTE_DIRECTORY;
        fi->nFileSizeHigh = (DWORD)(st.file_size >> 32);
        fi->nFileSizeLow = (DWORD)(st.file_size & 0xffffffff);
        fi->ftCreationTime.dwLowDateTime = (DWORD)(st.creation_time & 0xffffffff);
        fi->ftCreationTime.dwHighDateTime = (DWORD)(st.creation_time >> 32);
        fi->ftLastAccessTime.dwLowDateTime = (DWORD)(st.last_access_time & 0xffffffff);
        fi->ftLastAccessTime.dwHighDateTime = (DWORD)(st.last_access_time >> 32);
        fi->ftLastWriteTime.dwLowDateTime = (DWORD)(st.last_write_time & 0xffffffff);
        fi->ftLastWriteTime.dwHighDateTime = (DWORD)(st.last_write_time >> 32);
    }

    static void stat_to_find(const DirEntry &e, WIN32_FIND_DATAW *fd) {
        ZeroMemory(fd, sizeof(*fd));
        fd->dwFileAttributes = e.attributes;
        fd->nFileSizeHigh = (DWORD)(e.file_size >> 32);
        fd->nFileSizeLow = (DWORD)(e.file_size & 0xffffffff);
        fd->ftCreationTime.dwLowDateTime = (DWORD)(e.creation_time & 0xffffffff);
        fd->ftCreationTime.dwHighDateTime = (DWORD)(e.creation_time >> 32);
        fd->ftLastAccessTime.dwLowDateTime = (DWORD)(e.last_access_time & 0xffffffff);
        fd->ftLastAccessTime.dwHighDateTime = (DWORD)(e.last_access_time >> 32);
        fd->ftLastWriteTime.dwLowDateTime = (DWORD)(e.last_write_time & 0xffffffff);
        fd->ftLastWriteTime.dwHighDateTime = (DWORD)(e.last_write_time >> 32);
        wcsncpy(fd->cFileName, e.name.c_str(), MAX_PATH - 1);
        fd->cFileName[MAX_PATH - 1] = L'\0';
    }

    static NTSTATUS errno_to_ntstatus(int err) {
        switch (err) {
        case 0:       return STATUS_SUCCESS;
        case ENOENT:  return STATUS_OBJECT_NAME_NOT_FOUND;
        case EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
        case EACCES:
        case EPERM:   return STATUS_ACCESS_DENIED;
        case EROFS:   return STATUS_MEDIA_WRITE_PROTECTED;
        case ENOSPC:  return STATUS_DISK_FULL;
        case EINVAL:  return STATUS_INVALID_PARAMETER;
        case ENOTSUP:
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
        case EOPNOTSUPP:
#endif
                      return STATUS_NOT_SUPPORTED;
        default:      return STATUS_UNSUCCESSFUL;
        }
    }

    static bool want_write(ACCESS_MASK desired_access) {
        return (desired_access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    }

    static bool want_data_read(ACCESS_MASK desired_access) {
        return (desired_access & (FILE_READ_DATA | GENERIC_READ | GENERIC_ALL |
                                  MAXIMUM_ALLOWED | FILE_EXECUTE)) != 0;
    }

    static bool has_dos_wildcards(LPCWSTR pat) {
        if (!pat) return true;
        for (const wchar_t *p = pat; *p != L'\0'; ++p) {
            if (*p == L'*' || *p == L'?' || *p == L'<' || *p == L'>' || *p == L'"')
                return true;
        }
        return false;
    }

    LookupResult cached_lookup(const std::wstring &rel, int *out_lower_index,
                               std::wstring *out_canonical_name = nullptr) {
        return meta_cache_.cached_lookup(
            ovl_.get(), read_only_, rel, out_lower_index, out_canonical_name);
    }

    // ------------------------------------------------------------------
    // 回调
    // ------------------------------------------------------------------
    static NTSTATUS cb_create(LPCWSTR FileName, PDOKAN_IO_SECURITY_CONTEXT,
                              ACCESS_MASK DesiredAccess, ULONG FileAttributes,
                              ULONG, ULONG CreateDisposition, ULONG CreateOptions,
                              PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = rel_path(FileName);

        bool is_dir_request = (CreateOptions & FILE_DIRECTORY_FILE) != 0;
        bool overwrite = (CreateDisposition == FILE_OVERWRITE_IF ||
                          CreateDisposition == FILE_OVERWRITE ||
                          CreateDisposition == FILE_SUPERSEDE);

        int cached_li = -1;
        LookupResult r = self->cached_lookup(rel, &cached_li);
        bool exists = (r.layer == Layer::Upper || r.layer == Layer::Lower);

        if (exists && (CreateDisposition == FILE_CREATE)) {
            // 已存在 + 要求新建 → 冲突
            return STATUS_OBJECT_NAME_COLLISION;
        }
        if (!exists && (CreateDisposition == FILE_OPEN)) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }

        if (self->read_only_) {
            const bool delete_req = (CreateOptions & FILE_DELETE_ON_CLOSE) != 0 ||
                                    (DesiredAccess & DELETE) != 0;
            if (!exists || overwrite || want_write(DesiredAccess) || delete_req) {
                return STATUS_MEDIA_WRITE_PROTECTED;
            }
        }

        auto *ctx = new DokanFileCtx();
        ctx->is_dir = is_dir_request;
        ctx->rel_path = std::move(rel);
        bool changed = false;

        // 目录：仅验证存在（mkdir 场景走 ovl_->mkdir）
        if (is_dir_request || (exists && r.stat.is_directory)) {
            if (!exists) {
                int rc = self->ovl_->mkdir(ctx->rel_path);
                if (rc != 0) {
                    delete ctx;
                    return rc == EEXIST ? STATUS_OBJECT_NAME_COLLISION : STATUS_ACCESS_DENIED;
                }
                self->meta_cache_.invalidate_tree(ctx->rel_path);
                ctx->layer = Layer::Upper;
                changed = true;
            } else {
                ctx->layer = r.layer;
                if (r.layer == Layer::Lower) {
                    ctx->lower_index = cached_li >= 0
                        ? cached_li
                        : self->ovl_->visible_lower_index(ctx->rel_path);
                    ctx->cached_stat = r.stat;
                    ctx->has_cached_stat = true;
                }
            }
            ctx->is_dir = true;
            fi->IsDirectory = TRUE;
            fi->Context = (ULONG64)ctx;
            if (changed) {
                self->notify_change(ViewChangeKind::Subtree, ctx->rel_path);
                self->notify_mutation(ViewMutationKind::Changed, ViewMutationScope::Subtree, ctx->rel_path);
            }
            return STATUS_SUCCESS;
        }

        // 文件：open（写请求自动 COW）或 create
        auto map_overlay_err = [](int e, NTSTATUS fallback) -> NTSTATUS {
            if (e == ENOENT) return STATUS_OBJECT_NAME_NOT_FOUND;
            if (e == EEXIST) return STATUS_OBJECT_NAME_COLLISION;
            return fallback;
        };
        FileHandle fh = nullptr;
        Backend *bk = nullptr;
        Layer layer = Layer::NotFound;
        int lower_index = -1;
        int rc = 0;
        bool content_mutated = false;
        if (exists) {
            bool for_write = want_write(DesiredAccess) || overwrite;
            changed = for_write;
            if (!for_write && !overwrite && r.layer == Layer::Lower &&
                (cached_li >= 0 || !want_data_read(DesiredAccess))) {
                layer = Layer::Lower;
                lower_index = cached_li;
                ctx->cached_stat = r.stat;
                ctx->has_cached_stat = true;
                if (want_data_read(DesiredAccess) && lower_index >= 0) {
                    // 不可变 Lower 直连打开：跳过 open_ex 内二次 lookup + find_lower
                    bk = self->ovl_->backend_of(Layer::Lower, lower_index);
                    if (!bk) {
                        delete ctx;
                        return STATUS_INVALID_DEVICE_REQUEST;
                    }
                    rc = bk->open(ctx->rel_path, &fh, false);
                    if (rc != 0) {
                        delete ctx;
                        return map_overlay_err(rc, STATUS_ACCESS_DENIED);
                    }
                }
                // 纯属性/stat 打开（!want_data_read）延迟到 cb_read 按需打开后端句柄（零 open_ex 开销）
            } else {
                rc = self->ovl_->open_ex(ctx->rel_path, for_write, &fh, &layer, &lower_index);
                if (rc != 0) { delete ctx; return map_overlay_err(rc, STATUS_ACCESS_DENIED); }
                bk = self->ovl_->backend_of(layer, lower_index);
                if (layer == Layer::Upper) {
                    bool dummy = false;
                    ctx->is_sparse_cow = (self->ovl_->upper_backend()->query_block(ctx->rel_path, 0, &dummy) == 0);
                }
                if (layer == Layer::Lower && !for_write && !overwrite) {
                    ctx->cached_stat = r.stat;
                    ctx->has_cached_stat = true;
                }
                if (for_write)
                    self->meta_cache_.invalidate(ctx->rel_path);
                if (overwrite && layer == Layer::Upper) {
                    if (ctx->is_sparse_cow) {
                        self->ovl_->close_at(fh, layer, lower_index);
                        fh = nullptr;
                        self->ovl_->upper_backend()->unlink(ctx->rel_path + L".cowmap");
                        int rrc = self->ovl_->open_ex(ctx->rel_path, true, &fh, &layer, &lower_index);
                        if (rrc != 0) { delete ctx; return map_overlay_err(rrc, STATUS_ACCESS_DENIED); }
                        bk = self->ovl_->backend_of(layer, lower_index);
                        ctx->is_sparse_cow = false;
                    }
                    // 截断（overwrite 语义）
                    if (self->upper_is_ntfs_) {
                        HANDLE h = (HANDLE)fh;
                        SetFilePointer(h, 0, nullptr, FILE_BEGIN);
                        SetEndOfFile(h);
                    } else {
                        Backend *upper_bk = self->ovl_->upper_backend();
                        int trc = upper_bk->truncate(ctx->rel_path, 0);
                        if (trc == ENOTSUP) {
                            upper_bk->close(fh);
                            fh = nullptr;
                            upper_bk->unlink(ctx->rel_path);
                            uint32_t attrs = FileAttributes ? FileAttributes : FILE_ATTRIBUTE_NORMAL;
                            int crc = upper_bk->create(ctx->rel_path, attrs, &fh);
                            if (crc != 0) {
                                delete ctx;
                                return errno_to_ntstatus(crc);
                            }
                        } else if (trc != 0) {
                            upper_bk->close(fh);
                            delete ctx;
                            return errno_to_ntstatus(trc);
                        }
                    }
                    content_mutated = true;
                }
            }
        } else {
            uint32_t attrs = FileAttributes ? FileAttributes : FILE_ATTRIBUTE_NORMAL;
            rc = self->ovl_->create(ctx->rel_path, attrs, &fh);
            if (rc != 0) { delete ctx; return map_overlay_err(rc, STATUS_ACCESS_DENIED); }
            layer = Layer::Upper;
            bk = self->ovl_->upper_backend();
            self->meta_cache_.invalidate(ctx->rel_path);
            changed = true;
            content_mutated = true;
        }
        ctx->fh = fh;
        ctx->bk = bk;
        ctx->layer = layer;
        ctx->lower_index = lower_index;
        ctx->modified = content_mutated;
        ctx->handle_ready.store(fh != nullptr && bk != nullptr, std::memory_order_release);
        fi->Context = (ULONG64)ctx;
        if (changed)
            self->notify_change(ViewChangeKind::Path, ctx->rel_path);
        return STATUS_SUCCESS;
    }

    static void cb_cleanup(LPCWSTR FileName, PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        DokanFrontend *self = self_from(fi);
        // 删除语义：Dokany 在 Cleanup 时处理 DeletePending
        // （DeleteFile/DeleteDirectory 仅标记意图，真正删除在此完成）
        if (fi->DeletePending) {
            if (self && self->ovl_ && !self->read_only_) {
                if (ctx && ctx->fh) {
                    self->ovl_->close_at(ctx->fh, ctx->layer, ctx->lower_index);
                    ctx->fh = nullptr;
                    ctx->bk = nullptr;
                }
                std::wstring rel = rel_path(FileName);
                self->ovl_->delete_path(rel);
                const bool is_dir = (ctx && ctx->is_dir) || fi->IsDirectory;
                if (is_dir) self->meta_cache_.invalidate_tree(rel);
                else self->meta_cache_.invalidate(rel);
                self->notify_change(ViewChangeKind::Subtree, rel);
                if (!ctx || !ctx->deleted) {
                    if (ctx) ctx->deleted = true;
                    self->notify_mutation(ViewMutationKind::Deleted,
                                          is_dir ? ViewMutationScope::Subtree : ViewMutationScope::Path,
                                          rel);
                }
            }
        } else if (ctx && ctx->modified && !ctx->deleted) {
            ctx->modified = false;
            if (self) {
                std::wstring rel = ctx->rel_path.empty() ? rel_path(FileName) : ctx->rel_path;
                self->notify_mutation(ViewMutationKind::Changed,
                                      ctx->is_dir ? ViewMutationScope::Subtree : ViewMutationScope::Path,
                                      rel);
            }
        }
        // 仅对可写上层、目录或已标记删除的句柄在 cb_cleanup 立即关闭；
        // 不可变 Lower 只读文件句柄保留至 cb_close，避免 CloseHandle 后 PagingIo 反复重开/stat。
        if (ctx && self && self->ovl_) {
            std::lock_guard<std::mutex> hlk(ctx->handle_mu);
            ctx->cleaned_up = true;
            if (ctx->fh) {
                const bool keep_readonly_lower =
                    (ctx->layer == Layer::Lower) && !ctx->is_dir &&
                    !ctx->deleted && !fi->DeletePending;
                if (!keep_readonly_lower) {
                    ctx->handle_ready.store(false, std::memory_order_release);
                    self->ovl_->close_at(ctx->fh, ctx->layer, ctx->lower_index);
                    ctx->fh = nullptr;
                    ctx->bk = nullptr;
                }
            }
        }
    }

    static void cb_close(LPCWSTR, PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx) return;
        DokanFrontend *self = self_from(fi);
        if (self && self->ovl_ && ctx->fh)
            self->ovl_->close_at(ctx->fh, ctx->layer, ctx->lower_index);
        if (self && ctx->modified && !ctx->deleted && !ctx->rel_path.empty()) {
            ctx->modified = false;
            self->notify_mutation(ViewMutationKind::Changed,
                                  ctx->is_dir ? ViewMutationScope::Subtree : ViewMutationScope::Path,
                                  ctx->rel_path);
        }
        delete ctx;
        fi->Context = 0;
    }

    static NTSTATUS cb_read(LPCWSTR FileName, LPVOID Buffer, DWORD BufferLength,
                            LPDWORD pReadBytes, LONGLONG Offset,
                            PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx)
            return STATUS_INVALID_DEVICE_REQUEST;
        // 热路径：零锁、零字符串拷贝、零查表直接调用后端 read（稀疏 COW 走 OverlayFs 合并读）
        if (ctx->handle_ready.load(std::memory_order_acquire) && ctx->fh && ctx->bk) {
            DokanFrontend *self = self_from(fi);
            if (self) {
                self->touch_io();
            }
            size_t rd = 0;
            int rc = (ctx->is_sparse_cow && self && self->ovl_)
                ? self->ovl_->read(ctx->fh, Buffer, BufferLength, (uint64_t)Offset, &rd)
                : ctx->bk->read(ctx->fh, Buffer, BufferLength, (uint64_t)Offset, &rd);
            if (rc != 0) return STATUS_UNSUCCESSFUL;
            if (self) {
                self->cb_read_calls_.fetch_add(1, std::memory_order_relaxed);
                self->cb_read_bytes_.fetch_add(rd, std::memory_order_relaxed);
            }
            *pReadBytes = (DWORD)rd;
            return STATUS_SUCCESS;
        }
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_)
            return STATUS_INVALID_DEVICE_REQUEST;
        self->touch_io();
        const std::wstring &rel = !ctx->rel_path.empty() ? ctx->rel_path : rel_path(FileName);

        // 延迟打开持久化：未 cleanup 且未删的句柄在首次 cb_read 时持久化到 ctx->fh，
        // 避免后续读反复 open/close；已 cleanup 的上层句柄仍走临时打开以防泄漏。
        FileHandle fh = nullptr;
        Backend *bk = nullptr;
        Layer layer = ctx->layer;
        int lower_index = ctx->lower_index;
        bool is_sparse = ctx->is_sparse_cow;
        bool temp_open = false;
        {
            std::lock_guard<std::mutex> hlk(ctx->handle_mu);
            if (ctx->fh && ctx->bk) {
                fh = ctx->fh;
                bk = ctx->bk;
                layer = ctx->layer;
                lower_index = ctx->lower_index;
                is_sparse = ctx->is_sparse_cow;
            } else {
                const bool can_persist =
                    !ctx->cleaned_up && !ctx->deleted && !fi->DeletePending;
                if (layer == Layer::Lower && lower_index >= 0) {
                    bk = self->ovl_->backend_of(Layer::Lower, lower_index);
                    if (!bk || bk->open(rel, &fh, false) != 0)
                        return STATUS_OBJECT_NAME_NOT_FOUND;
                    is_sparse = false;
                } else {
                    if (self->ovl_->open_ex(rel, false, &fh, &layer, &lower_index) != 0)
                        return STATUS_OBJECT_NAME_NOT_FOUND;
                    bk = self->ovl_->backend_of(layer, lower_index);
                    is_sparse = false;
                    if (layer == Layer::Upper) {
                        bool dummy = false;
                        is_sparse = (self->ovl_->upper_backend()->query_block(rel, 0, &dummy) == 0);
                    }
                }
                if (bk && (can_persist || (layer == Layer::Lower && !ctx->is_dir && !ctx->deleted && !fi->DeletePending))) {
                    ctx->fh = fh;
                    ctx->bk = bk;
                    ctx->layer = layer;
                    ctx->lower_index = lower_index;
                    ctx->is_sparse_cow = is_sparse;
                    ctx->handle_ready.store(true, std::memory_order_release);
                    temp_open = false;
                } else {
                    temp_open = true;
                }
            }
        }
        if (!bk) {
            if (temp_open && fh) self->ovl_->close_at(fh, layer, lower_index);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
        size_t rd = 0;
        int rc = is_sparse
            ? self->ovl_->read(fh, Buffer, BufferLength, (uint64_t)Offset, &rd)
            : bk->read(fh, Buffer, BufferLength, (uint64_t)Offset, &rd);
        if (temp_open) self->ovl_->close_at(fh, layer, lower_index);
        if (rc != 0) return STATUS_UNSUCCESSFUL;
        self->cb_read_calls_.fetch_add(1, std::memory_order_relaxed);
        self->cb_read_bytes_.fetch_add(rd, std::memory_order_relaxed);
        *pReadBytes = (DWORD)rd;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_write(LPCWSTR FileName, LPCVOID Buffer, DWORD NumberOfBytesToWrite,
                             LPDWORD pNumberOfBytesWritten, LONGLONG Offset,
                             PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!self || !self->ovl_ || !ctx)
            return STATUS_INVALID_DEVICE_REQUEST;
        if (self->read_only_)
            return STATUS_MEDIA_WRITE_PROTECTED;
        std::wstring rel = ctx->rel_path.empty() ? rel_path(FileName) : ctx->rel_path;
        FileHandle fh = ctx->fh;
        Layer layer = ctx->layer;
        int lower_index = ctx->lower_index;
        bool temp_open = false;
        if (!fh) {
            if (self->ovl_->open_ex(rel, true, &fh, &layer, &lower_index) != 0)
                return STATUS_ACCESS_DENIED;
            temp_open = true;
        } else if (ctx->layer != Layer::Upper) {
            // 触发 COW：重开句柄
            self->ovl_->close_at(ctx->fh, ctx->layer, ctx->lower_index);
            ctx->fh = nullptr;
            if (self->ovl_->open_ex(rel, true, &fh, &layer, &lower_index) != 0)
                return STATUS_ACCESS_DENIED;
            ctx->fh = fh;
            ctx->bk = self->ovl_->upper_backend();
            ctx->layer = layer;
            ctx->lower_index = lower_index;   // copy-up 后应为 Upper/-1
            bool dummy = false;
            ctx->is_sparse_cow = (layer == Layer::Upper) &&
                                 (self->ovl_->upper_backend()->query_block(rel, 0, &dummy) == 0);
            ctx->has_cached_stat = false;
            self->meta_cache_.invalidate(rel);
        }
        Backend *bk = self->ovl_->upper_backend();
        uint64_t write_offset = (Offset < 0) ? 0ULL : (uint64_t)Offset;
        if (fi->WriteToEndOfFile || Offset < 0) {
            if (self->upper_is_ntfs_) {
                LARGE_INTEGER fsz{};
                if (!GetFileSizeEx((HANDLE)fh, &fsz)) {
                    if (temp_open) self->ovl_->close_at(fh, layer, lower_index);
                    return STATUS_UNSUCCESSFUL;
                }
                write_offset = (uint64_t)fsz.QuadPart;
            } else {
                FileStat st{};
                if (bk->stat(rel, &st) == 0)
                    write_offset = st.file_size;
                else
                    write_offset = 0;
            }
        }
        size_t written = 0;
        int rc = self->ovl_->write(fh, Buffer, NumberOfBytesToWrite,
                                   write_offset, &written);
        if (temp_open) self->ovl_->close_at(fh, layer, lower_index);
        if (rc != 0) return STATUS_UNSUCCESSFUL;
        ctx->modified = true;
        self->notify_change(ViewChangeKind::Path, rel);
        *pNumberOfBytesWritten = (LONG)written;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_flush(LPCWSTR, PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx || !ctx->fh || ctx->layer != Layer::Upper)
            return STATUS_SUCCESS;
        if (self && !self->upper_is_ntfs_) {
            if (!self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
            int frc = self->ovl_->upper_backend()->flush(ctx->fh);
            return frc == 0 ? STATUS_SUCCESS : errno_to_ntstatus(frc);
        }
        if (!FlushFileBuffers((HANDLE)ctx->fh))
            return STATUS_UNSUCCESSFUL;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_get_info(LPCWSTR FileName, BY_HANDLE_FILE_INFORMATION *buf,
                                PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        // 不可变 Lower 句柄快路径：零锁零 lookup 直接回填缓存 stat
        if (ctx && ctx->has_cached_stat && ctx->layer == Layer::Lower &&
            !ctx->modified && !ctx->deleted) {
            stat_to_finfo(ctx->cached_stat, buf);
            return STATUS_SUCCESS;
        }
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = (ctx && !ctx->rel_path.empty()) ? ctx->rel_path : rel_path(FileName);
        FileStat st;
        if (ctx && ctx->layer == Layer::Upper) {
            Backend *bk = self->ovl_->backend_of(ctx->layer, ctx->lower_index);
            if (!bk || bk->stat(rel, &st) != 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        } else {
            LookupResult r = self->cached_lookup(rel, nullptr);
            if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted)
                return STATUS_OBJECT_NAME_NOT_FOUND;
            st = r.stat;
            if (ctx && r.layer == Layer::Lower && !ctx->modified && !ctx->deleted) {
                ctx->cached_stat = st;
                ctx->has_cached_stat = true;
            }
        }
        stat_to_finfo(st, buf);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_find_files(LPCWSTR FileName,
                                  PFillFindData pFillFindData,
                                  PDOKAN_FILE_INFO fi) {
        return cb_find_files_with_pattern(FileName, L"*", pFillFindData, fi);
    }

    static NTSTATUS cb_find_files_with_pattern(LPCWSTR FileName,
                                               LPCWSTR SearchPattern,
                                               PFillFindData pFillFindData,
                                               PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = rel_path(FileName);

        const bool match_all = !SearchPattern || SearchPattern[0] == L'\0' ||
                               wcscmp(SearchPattern, L"*") == 0 ||
                               wcscmp(SearchPattern, L"*.*") == 0;
        if (!match_all && !has_dos_wildcards(SearchPattern) &&
            wcscmp(SearchPattern, L".") != 0 && wcscmp(SearchPattern, L"..") != 0) {
            // 精确单文件名查询快路径：O(1) lookup，避免枚举整个目录
            std::wstring child_rel = rel.empty()
                ? std::wstring(SearchPattern)
                : (rel + L"\\" + SearchPattern);
            std::wstring canonical;
            LookupResult r = self->cached_lookup(child_rel, nullptr, &canonical);
            if (r.layer == Layer::Upper || r.layer == Layer::Lower) {
                DirEntry e;
                e.name = canonical.empty() ? std::wstring(SearchPattern) : canonical;
                e.attributes = r.stat.attributes;
                if (r.stat.is_directory) e.attributes |= FILE_ATTRIBUTE_DIRECTORY;
                e.file_size = r.stat.file_size;
                e.creation_time = r.stat.creation_time;
                e.last_access_time = r.stat.last_access_time;
                e.last_write_time = r.stat.last_write_time;
                WIN32_FIND_DATAW fd;
                stat_to_find(e, &fd);
                pFillFindData(&fd, fi);
            }
            return STATUS_SUCCESS;
        }

        std::vector<DirEntry> entries;
        if (self->ovl_->readdir(rel, &entries) != 0)
            return STATUS_UNSUCCESSFUL;
        if (self->read_only_ && self->ovl_->lowers().size() == 1) {
            self->meta_cache_.put_dir_entries(rel, entries, 0);
        } else if (!self->read_only_ && !rel.empty() && self->ovl_->upper_backend() &&
                   !self->ovl_->upper_backend()->exists(rel)) {
            // 未触碰的 Lower 目录（upper 中不存在该目录，必无 upper 覆盖或白障）：
            // 安全预填充全部不可变 Lower 子项，大幅加速 git status / cmake 遍历。
            const int prefill_li = (self->ovl_->lowers().size() == 1) ? 0 : -1;
            self->meta_cache_.put_dir_entries(rel, entries, prefill_li);
        }
        for (const auto &e : entries) {
            if (!match_all &&
                !DokanIsNameInExpression(SearchPattern, e.name.c_str(), TRUE)) {
                continue;
            }
            WIN32_FIND_DATAW fd;
            stat_to_find(e, &fd);
            if (pFillFindData(&fd, fi))
                break;
        }
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_delete_file(LPCWSTR FileName, PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        if (self->read_only_) return STATUS_MEDIA_WRITE_PROTECTED;
        auto *ctx = (DokanFileCtx *)fi->Context;
        std::wstring rel = rel_path(FileName);
        const auto pre = self->ovl_->lookup(rel);
        const bool is_dir = (ctx && ctx->is_dir) || fi->IsDirectory ||
                            (pre.layer != Layer::NotFound && pre.layer != Layer::Whiteouted && pre.stat.is_directory);
        if (is_dir && pre.layer != Layer::NotFound && pre.layer != Layer::Whiteouted) {
            std::vector<DirEntry> entries;
            if (self->ovl_->readdir(rel, &entries) == 0 && !entries.empty())
                return STATUS_DIRECTORY_NOT_EMPTY;
        }
        if (ctx && ctx->fh) {
            self->ovl_->close_at(ctx->fh, ctx->layer, ctx->lower_index);
            ctx->fh = nullptr;
            ctx->bk = nullptr;
        }
        // 立即执行删除（whiteout 语义，与 unionfs/WinFsp 一致）
        // 注：原实现仅设 DeletePending 等 Cleanup，但 Dokan 的 DeletePending
        //     标志在 DeleteFile 返回后时序不可靠（真挂载实测删除不生效），
        //     Cleanup 时检查常为 FALSE。改为 DeleteFile 立即删除 + Cleanup
        //     幂等兜底（cb_cleanup 已处理）。
        int rc = self->ovl_->delete_path(rel);
        if (rc != 0 && rc != ENOENT)
            return STATUS_UNSUCCESSFUL;
        if (is_dir) self->meta_cache_.invalidate_tree(rel);
        else self->meta_cache_.invalidate(rel);
        self->notify_change(ViewChangeKind::Subtree, rel);
        if (!ctx || !ctx->deleted) {
            if (ctx) ctx->deleted = true;
            self->notify_mutation(ViewMutationKind::Deleted,
                                  is_dir ? ViewMutationScope::Subtree : ViewMutationScope::Path,
                                  rel);
        }
        fi->DeletePending = TRUE;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_delete_dir(LPCWSTR FileName, PDOKAN_FILE_INFO fi) {
        return cb_delete_file(FileName, fi);
    }

    static NTSTATUS cb_move(LPCWSTR FileName, LPCWSTR NewFileName,
                            BOOL ReplaceIfExisting, PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        if (self->read_only_) return STATUS_MEDIA_WRITE_PROTECTED;
        auto *ctx = (DokanFileCtx *)fi->Context;
        std::wstring from = rel_path(FileName);
        std::wstring to = rel_path(NewFileName);
        const auto pre = self->ovl_->lookup(from);
        const bool is_dir = (ctx && ctx->is_dir) || fi->IsDirectory ||
                            (pre.layer != Layer::NotFound && pre.layer != Layer::Whiteouted && pre.stat.is_directory);
        // replace 语义：先删目标（whiteout 处理由 delete_path 完成）
        if (ReplaceIfExisting) {
            LookupResult r = self->ovl_->lookup(to);
            if (r.layer != Layer::NotFound && r.layer != Layer::Whiteouted)
                self->ovl_->delete_path(to);
        }
        int rc = self->ovl_->rename(from, to);
        if (rc != 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        if (is_dir) {
            self->meta_cache_.invalidate_tree(from);
            self->meta_cache_.invalidate_tree(to);
        } else {
            self->meta_cache_.invalidate(from);
            self->meta_cache_.invalidate(to);
        }
        if (ctx) {
            ctx->rel_path = to;
            ctx->has_cached_stat = false;
        }
        self->notify_change(ViewChangeKind::Subtree, from);
        self->notify_change(ViewChangeKind::Subtree, to);
        const auto scope = is_dir ? ViewMutationScope::Subtree : ViewMutationScope::Path;
        self->notify_mutation(ViewMutationKind::Renamed, scope, from, scope, to);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_set_eof(LPCWSTR FileName, LONGLONG Length, PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        if (self->read_only_) return STATUS_MEDIA_WRITE_PROTECTED;
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx || !ctx->fh || ctx->layer != Layer::Upper)
            return STATUS_ACCESS_DENIED;
        std::wstring rel = !ctx->rel_path.empty() ? ctx->rel_path : rel_path(FileName);
        if (!self->upper_is_ntfs_) {
            if (Length < 0) return STATUS_INVALID_PARAMETER;
            int trc = self->ovl_->upper_backend()->truncate(rel, static_cast<uint64_t>(Length));
            if (trc != 0 && trc != ENOTSUP)
                return errno_to_ntstatus(trc);
            ctx->modified = true;
            self->notify_change(ViewChangeKind::Path, rel);
            return STATUS_SUCCESS;
        }
        LARGE_INTEGER li;
        li.QuadPart = Length;
        if (!SetFilePointerEx((HANDLE)ctx->fh, li, nullptr, FILE_BEGIN))
            return STATUS_UNSUCCESSFUL;
        if (!SetEndOfFile((HANDLE)ctx->fh))
            return STATUS_UNSUCCESSFUL;
        ctx->modified = true;
        self->notify_change(ViewChangeKind::Path, rel);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_set_alloc(LPCWSTR FileName, LONGLONG AllocSize, PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        if (self->read_only_) return STATUS_MEDIA_WRITE_PROTECTED;
        if (AllocSize < 0) return STATUS_INVALID_PARAMETER;
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx || !ctx->fh || ctx->layer != Layer::Upper)
            return STATUS_ACCESS_DENIED;
        std::wstring rel = !ctx->rel_path.empty() ? ctx->rel_path : rel_path(FileName);
        if (!self->upper_is_ntfs_) {
            FileStat st{};
            if (self->ovl_->upper_backend()->stat(rel, &st) == 0 &&
                static_cast<uint64_t>(AllocSize) < st.file_size) {
                int trc = self->ovl_->upper_backend()->truncate(
                    rel, static_cast<uint64_t>(AllocSize));
                if (trc != 0 && trc != ENOTSUP)
                    return errno_to_ntstatus(trc);
                ctx->modified = true;
                self->notify_change(ViewChangeKind::Path, rel);
            }
            return STATUS_SUCCESS;
        }
        FILE_ALLOCATION_INFO alloc{};
        alloc.AllocationSize.QuadPart = AllocSize;
        if (!SetFileInformationByHandle((HANDLE)ctx->fh, FileAllocationInfo,
                                        &alloc, sizeof(alloc))) {
            return STATUS_UNSUCCESSFUL;
        }
        ctx->modified = true;
        self->notify_change(ViewChangeKind::Path, rel);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_set_attrs(LPCWSTR FileName, DWORD FileAttributes,
                                 PDOKAN_FILE_INFO fi) {
        // lower 只读；upper 文件直接设置属性
        DokanFrontend *self = self_from(fi);
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        if (self->read_only_) return STATUS_MEDIA_WRITE_PROTECTED;
        if (!self->upper_is_ntfs_)
            return STATUS_SUCCESS;
        std::wstring rel = rel_path(FileName);
        if (self->ovl_->is_protected_path(rel))
            return STATUS_MEDIA_WRITE_PROTECTED;
        Backend *bk = self->ovl_->upper_backend();
        if (!bk->exists(rel)) {
            LookupResult lr = self->ovl_->lookup(rel);
            if (lr.layer == Layer::NotFound || lr.layer == Layer::Whiteouted)
                return STATUS_OBJECT_NAME_NOT_FOUND;
            if (lr.stat.is_directory) {
                int mrc = self->ovl_->mkdir(rel);
                if (mrc != 0 && mrc != EEXIST)
                    return errno_to_ntstatus(mrc);
            } else {
                FileHandle fh = nullptr;
                Layer layer = Layer::NotFound;
                int li = -1;
                int orc = self->ovl_->open_ex(rel, true, &fh, &layer, &li);
                if (orc != 0)
                    return errno_to_ntstatus(orc);
                self->ovl_->close_at(fh, layer, li);
            }
            self->meta_cache_.invalidate(rel);
        }
        std::wstring full = bk->base_path() + L"\\" + rel;
        if (!SetFileAttributesW(full.c_str(), FileAttributes))
            return STATUS_UNSUCCESSFUL;
        self->notify_change(ViewChangeKind::Path, rel);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_set_time(LPCWSTR FileName, CONST FILETIME *CreationTime,
                                CONST FILETIME *LastAccessTime,
                                CONST FILETIME *LastWriteTime,
                                PDOKAN_FILE_INFO fi) {
        (void)FileName; (void)CreationTime; (void)LastAccessTime;
        (void)LastWriteTime;
        DokanFrontend *self = self_from(fi);
        if (self && self->read_only_) return STATUS_MEDIA_WRITE_PROTECTED;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_free_space(PULONGLONG FreeBytesAvailable,
                                  PULONGLONG TotalNumberOfBytes,
                                  PULONGLONG TotalNumberOfFreeBytes,
                                  PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        ULARGE_INTEGER free_{}, total_{};
        if (!GetDiskFreeSpaceExW(nullptr, &free_, &total_, nullptr))
            return STATUS_UNSUCCESSFUL;
        if (self && self->read_only_) {
            *FreeBytesAvailable = 0;
            *TotalNumberOfBytes = total_.QuadPart;
            *TotalNumberOfFreeBytes = 0;
        } else {
            *FreeBytesAvailable = free_.QuadPart;
            *TotalNumberOfBytes = total_.QuadPart;
            *TotalNumberOfFreeBytes = free_.QuadPart;
        }
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_volume_info(LPWSTR VolumeNameBuffer,
                                   DWORD VolumeNameSize, LPDWORD VolumeSerialNumber,
                                   LPDWORD MaximumComponentLength,
                                   LPDWORD FileSystemFlags,
                                   LPWSTR FileSystemNameBuffer,
                                   DWORD FileSystemNameSize,
                                   PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        // 受缓冲区大小限制的有界拷贝（Dokan 传入的缓冲区可能很小）
        if (VolumeNameSize > 0) {
            wcsncpy(VolumeNameBuffer, L"PlyFS", VolumeNameSize - 1);
            VolumeNameBuffer[VolumeNameSize - 1] = L'\0';
        }
        if (FileSystemNameSize > 0) {
            // 报告 NTFS 以保持与 Windows 工具链（git、MSVC、编辑器等）的兼容性
            wcsncpy(FileSystemNameBuffer, L"NTFS", FileSystemNameSize - 1);
            FileSystemNameBuffer[FileSystemNameSize - 1] = L'\0';
        }
        *VolumeSerialNumber = 0x556e696f;
        *MaximumComponentLength = 255;
        DWORD flags = FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
                      FILE_UNICODE_ON_DISK;
        if (self && self->read_only_)
            flags |= FILE_READ_ONLY_VOLUME;
        *FileSystemFlags = flags;
        return STATUS_SUCCESS;
    }

    struct CachedAllowAllSd {
        alignas(8) uint8_t bytes[512]{};
        ULONG size = 0;
        bool valid = false;

        CachedAllowAllSd() {
            HANDLE tok = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
                return;
            alignas(8) uint8_t user_sid_buf[SECURITY_MAX_SID_SIZE];
            DWORD token_info_len = 0;
            const BOOL ok = GetTokenInformation(
                tok, TokenUser, user_sid_buf, sizeof(user_sid_buf), &token_info_len);
            CloseHandle(tok);
            if (!ok || token_info_len < sizeof(TOKEN_USER))
                return;

            PSID user_sid = ((PTOKEN_USER)user_sid_buf)->User.Sid;
            DWORD sid_len = GetLengthSid(user_sid);

            alignas(8) uint8_t world_sid[SECURITY_MAX_SID_SIZE];
            DWORD world_len = sizeof(world_sid);
            if (!CreateWellKnownSid(WinWorldSid, nullptr, (PSID)world_sid, &world_len))
                return;

            constexpr size_t kAceHdr = FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart);
            const size_t kAceLen = kAceHdr + world_len;
            const size_t kAclLen = 8 + kAceLen;
            const size_t kTotal = 20 + sid_len * 2 + kAclLen;
            if (kTotal > sizeof(bytes))
                return;

            std::memset(bytes, 0, sizeof(bytes));
            bytes[0] = 1;
            bytes[2] = 0x04;
            bytes[3] = 0x80;
            *(DWORD *)(bytes + 4) = 20;
            *(DWORD *)(bytes + 8) = 20 + sid_len;
            *(DWORD *)(bytes + 12) = 0;
            *(DWORD *)(bytes + 16) = 20 + sid_len * 2;

            for (int s = 0; s < 2; ++s)
                std::memcpy(bytes + 20 + s * sid_len, user_sid, sid_len);

            uint8_t *acl = bytes + 20 + sid_len * 2;
            acl[0] = 2;
            *(WORD *)(acl + 2) = (WORD)kAclLen;
            *(WORD *)(acl + 4) = 1;

            uint8_t *ace = acl + 8;
            ace[0] = 0;
            *(WORD *)(ace + 2) = (WORD)kAceLen;
            *(DWORD *)(ace + 4) = 0x001F01FF;
            std::memcpy(ace + kAceHdr, world_sid, world_len);

            size = static_cast<ULONG>(kTotal);
            valid = true;
        }
    };

    static NTSTATUS DOKAN_CALLBACK cb_get_security(
        LPCWSTR,
        PSECURITY_INFORMATION,
        PSECURITY_DESCRIPTOR SecurityDescriptor,
        ULONG BufferLength,
        PULONG LengthNeeded,
        PDOKAN_FILE_INFO) {
        static const CachedAllowAllSd kCachedSd;
        if (!kCachedSd.valid)
            return STATUS_NOT_IMPLEMENTED;
        if (LengthNeeded)
            *LengthNeeded = kCachedSd.size;
        if (!SecurityDescriptor || BufferLength < kCachedSd.size)
            return STATUS_BUFFER_OVERFLOW;
        std::memcpy(SecurityDescriptor, kCachedSd.bytes, kCachedSd.size);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_mounted(LPCWSTR MountPoint, PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = self_from(fi);
        if (self) {
            std::wstring deferred_mp;
            const bool need_remove = self->unmount_guard_.on_mounted(MountPoint, &deferred_mp);
            if (need_remove) {
                // Starting 阶段已收到 stop()：先通知就绪事件（避免 wait_ready 悬空），
                // 再由专用线程在回调返回后单次卸载，避免与 stop() 并发或回调内重入。
                self->signal_ready(ECANCELED);
                self->dispatch_deferred_remove(std::move(deferred_mp));
            } else {
                self->signal_ready(0);
            }
        }
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_unmounted(PDOKAN_FILE_INFO fi) {
        if (DokanFrontend *self = self_from(fi)) {
            self->unmount_guard_.on_unmounted();
            if (self->ready_result_ == EINPROGRESS)
                self->signal_ready(EIO);
        }
        return STATUS_SUCCESS;
    }

    // ------------------------------------------------------------------
    // 成员
    // ------------------------------------------------------------------
    void signal_ready(int result) {
        ready_result_ = result;
        if (ready_event_)
            SetEvent(ready_event_);
    }

    void detach_view_source() {
        std::lock_guard<std::mutex> lock(view_mutex_);
        if (view_source_)
            view_source_->detach();
        view_source_.reset();
    }

    void close_mutation_dispatcher() {
        std::shared_ptr<ViewMutationDispatcher> old;
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            old = std::move(mutation_dispatcher_);
        }
        if (old) old->close();
    }

    static uint64_t steady_now_ms() noexcept {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    void touch_io() noexcept {
        last_io_ms_.store(steady_now_ms(), std::memory_order_relaxed);
    }

    void append_worker_stats_log(const char *event_name) noexcept {
        if (!ovl_ || !event_name) return;
        const uint64_t reads = cb_read_calls_.load(std::memory_order_relaxed);
        const uint64_t bytes = cb_read_bytes_.load(std::memory_order_relaxed);
        if (reads == 0 && std::strcmp(event_name, "active") == 0) return;

        std::string backend_stats;
        for (const auto &lower : ovl_->lowers()) {
            if (!lower) continue;
            const std::string s = lower->format_cache_stats();
            if (!s.empty()) {
                if (!backend_stats.empty()) backend_stats += " | ";
                backend_stats += s;
            }
        }

        SYSTEMTIME st{};
        GetLocalTime(&st);
        const double read_mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        const double avg_kb = reads > 0 ? (static_cast<double>(bytes) / static_cast<double>(reads) / 1024.0) : 0.0;
        char line[1024]{};
        const int len = std::snprintf(
            line, sizeof(line),
            "%04u-%02u-%02u %02u:%02u:%02u pid=%lu event=%s dokan_reads=%llu dokan_read_mb=%.1f avg_read_kb=%.1f %s\r\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            static_cast<unsigned long>(GetCurrentProcessId()),
            event_name,
            static_cast<unsigned long long>(reads), read_mb, avg_kb,
            backend_stats.c_str());
        if (len <= 0) return;

        auto try_append = [&](const std::wstring &dir_path) -> bool {
            if (dir_path.empty()) return false;
            CreateDirectoryW(dir_path.c_str(), nullptr);
            const std::wstring log_path = dir_path + L"\\plyfs-worker-stats.log";
            HANDLE h = CreateFileW(log_path.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            LARGE_INTEGER fsz{};
            if (GetFileSizeEx(h, &fsz) && fsz.QuadPart > 2LL * 1024LL * 1024LL) {
                CloseHandle(h);
                h = CreateFileW(log_path.c_str(), GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) return false;
            }
            DWORD written = 0;
            const BOOL ok = WriteFile(h, line, static_cast<DWORD>(len), &written, nullptr);
            CloseHandle(h);
            return ok != FALSE;
        };

        if (!try_append(L"C:\\ProgramData\\PlyFS\\logs")) {
            wchar_t local_app[MAX_PATH]{};
            if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH) > 0) {
                const std::wstring base = std::wstring(local_app) + L"\\PlyFS";
                CreateDirectoryW(base.c_str(), nullptr);
                (void)try_append(base + L"\\logs");
            }
        }
    }

    // 仅在挂载点全局空闲超过 idle_ttl_sec_ 后才触发缓存收缩，活跃游戏期绝不打扰热缓存。
    void start_idle_trim_thread() {
        stop_idle_trim_thread();
        if (idle_ttl_sec_ == 0 || !ovl_) return;
        touch_io();
        {
            std::lock_guard<std::mutex> lk(idle_trim_mu_);
            idle_trim_stop_ = false;
        }
        const uint64_t ttl_sec = idle_ttl_sec_;
        const uint64_t check_sec = (ttl_sec / 4ULL < 5ULL)
            ? 5ULL
            : ((ttl_sec / 4ULL > 30ULL) ? 30ULL : (ttl_sec / 4ULL));
        idle_trim_thread_ = std::thread([this, ttl_sec, check_sec]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            uint64_t last_trimmed_io_ms = 0;
            uint64_t last_logged_reads = 0;
            uint64_t last_active_log_ms = steady_now_ms();
            for (;;) {
                {
                    std::unique_lock<std::mutex> lk(idle_trim_mu_);
                    if (idle_trim_cv_.wait_for(lk, std::chrono::seconds(check_sec),
                                               [this] { return idle_trim_stop_; })) {
                        break;
                    }
                }
                const uint64_t now = steady_now_ms();
                const uint64_t cur_reads = cb_read_calls_.load(std::memory_order_relaxed);
                if (cur_reads != last_logged_reads && now >= last_active_log_ms &&
                    (now - last_active_log_ms) >= 60000ULL) {
                    append_worker_stats_log("active");
                    last_logged_reads = cur_reads;
                    last_active_log_ms = now;
                }
                const uint64_t last_io = last_io_ms_.load(std::memory_order_relaxed);
                if (last_io == last_trimmed_io_ms) continue;
                if (now < last_io || (now - last_io) < ttl_sec * 1000ULL) continue;

                append_worker_stats_log("pre_idle_trim");
                meta_cache_.trim_idle_ms(ttl_sec * 1000ULL);
                if (ovl_) {
                    for (const auto &lower : ovl_->lowers()) {
                        if (lower) lower->trim_idle_caches(ttl_sec);
                    }
                    if (auto *upper = ovl_->upper_backend()) {
                        upper->trim_idle_caches(ttl_sec);
                    }
                }
                append_worker_stats_log("post_idle_trim");
                last_logged_reads = cb_read_calls_.load(std::memory_order_relaxed);
                last_active_log_ms = steady_now_ms();
                last_trimmed_io_ms = last_io;
            }
        });
    }

    void stop_idle_trim_thread() {
        {
            std::lock_guard<std::mutex> lk(idle_trim_mu_);
            idle_trim_stop_ = true;
        }
        idle_trim_cv_.notify_all();
        if (idle_trim_thread_.joinable()) {
            idle_trim_thread_.join();
        }
    }

    std::unique_ptr<OverlayFs> ovl_;
    OverlayMetaCache meta_cache_;
    uint64_t idle_ttl_sec_ = 180;
    std::atomic<uint64_t> last_io_ms_{steady_now_ms()};
    std::atomic<uint64_t> cb_read_calls_{0};
    std::atomic<uint64_t> cb_read_bytes_{0};
    std::mutex idle_trim_mu_;
    std::condition_variable idle_trim_cv_;
    bool idle_trim_stop_ = false;
    std::thread idle_trim_thread_;
    static HANDLE acquire_cross_process_dokan_remove_mutex() noexcept {
        // 跨进程串行化 FSCTL_EVENT_RELEASE：多 worker 同时卸载（如批量 destroy / 关机 / 注销）
        // 若并发进入 dokan2.sys!DokanEventRelease 仍可能触发竞态（dokany#1335）。
        // 优先尝试 Global 命名互斥量（跨会话串行）；受限时回退 Local（当前会话串行）。
        HANDLE h = CreateMutexW(nullptr, FALSE, L"Global\\PlyFS.DokanRemoveMountPoint.v1");
        if (!h) {
            h = CreateMutexW(nullptr, FALSE, L"Local\\PlyFS.DokanRemoveMountPoint.v1");
        }
        if (!h) return nullptr;
        const DWORD wait_rc = WaitForSingleObject(h, 15000);
        if (wait_rc == WAIT_OBJECT_0 || wait_rc == WAIT_ABANDONED) {
            return h;
        }
        CloseHandle(h);
        return nullptr;
    }

    static void invoke_remove_mount_point_serialized(const std::wstring &mp) noexcept {
        if (mp.empty()) return;
        // 进程内 + 跨进程双重串行化 FSCTL_EVENT_RELEASE，配合 DokanUnmountGuard 规避
        // dokan2.sys!DokanEventRelease 并发重入竞态（dokany#1335）。
        static std::mutex g_dokan_remove_mu;
        std::lock_guard<std::mutex> lk(g_dokan_remove_mu);
        HANDLE cross_mu = acquire_cross_process_dokan_remove_mutex();
        DokanRemoveMountPoint(mp.c_str());
        // 给内核 VCB 拆卸留出极短错峰窗口，避免下一进程立即贴身进入 DokanEventRelease。
        Sleep(50);
        if (cross_mu) {
            ReleaseMutex(cross_mu);
            CloseHandle(cross_mu);
        }
    }

    void dispatch_deferred_remove(std::wstring mp) {
        if (mp.empty()) return;
        std::lock_guard<std::mutex> lk(deferred_stop_mu_);
        if (deferred_stop_thread_.joinable()) {
            // 不可能发生（unmount_guard_ 保证 <=1 次），兜底防御。
            return;
        }
        try {
            deferred_stop_thread_ = std::thread([mp = std::move(mp)]() {
                invoke_remove_mount_point_serialized(mp);
            });
        } catch (...) {
            invoke_remove_mount_point_serialized(mp);
        }
    }

    void join_deferred_stop_thread() {
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(deferred_stop_mu_);
            t = std::move(deferred_stop_thread_);
        }
        if (t.joinable()) {
            t.join();
        }
    }

    HANDLE ready_event_ = nullptr;
    std::atomic<int> ready_result_{EINPROGRESS};
    plyfs::frontends::dokany::DokanUnmountGuard unmount_guard_;
    std::mutex deferred_stop_mu_;
    std::thread deferred_stop_thread_;
    std::mutex view_mutex_;
    std::shared_ptr<OverlayViewSource> view_source_;
    std::mutex mutation_mutex_;
    std::shared_ptr<ViewMutationDispatcher> mutation_dispatcher_;
    bool mounted_ = false;
    bool read_only_ = false;
    bool upper_is_ntfs_ = false;
    std::wstring active_mount_point_;
    std::string error_;
    FrontendConfig config_;
};

// ------------------------------------------------------------------
// 插件导出（dokany-frontend.dll，LGPL 边界）
// ------------------------------------------------------------------
VFSBRIDGE_EXPORT_PLUGIN_ABI()

static std::unique_ptr<VfsFrontend> create_dokan_frontend(const FrontendConfig &config) {
    return std::make_unique<DokanFrontend>(config);
}

// Dokan 可用性：不仅确认 dokan2.dll 存在，还探测 dokan2 内核驱动处于运行态。
static bool dokan_available() {
    bool loaded_here = false;
    HMODULE mod = GetModuleHandleW(L"dokan2.dll");
    if (!mod) {
        mod = LoadLibraryExW(L"dokan2.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        loaded_here = (mod != nullptr);
    }
    if (!mod)
        return false;
    using DokanDriverVersionFn = ULONG(DOKANAPI *)();
    auto fn = reinterpret_cast<DokanDriverVersionFn>(
        GetProcAddress(mod, "DokanDriverVersion"));
    const bool ready = (fn != nullptr) && (fn() != 0);
    if (loaded_here)
        FreeLibrary(mod);
    return ready;
}

extern "C" __declspec(dllexport) void vfsbridge_plugin_init() {
    vfsbridge_register(FrontendType::Dokan, create_dokan_frontend, dokan_available);
    fprintf(stderr, "[Dokan] plugin registered\n");
}
