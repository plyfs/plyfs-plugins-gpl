/**
 * @file winfsp_frontend.cpp
 *
 * WinFspFrontend — 基于 WinFsp FSP_FILE_SYSTEM_INTERFACE 的 VfsFrontend 实现。
 *
 * 使用 FspServiceRun 服务模式（与 unionfs.dll 原版一致）：
 *   run() → FspServiceRun → SvcStart（创建 OverlayFs + StartDispatcher 阻塞）
 *                         → 服务控制循环（StopDispatcher 由服务停止触发）
 *
 * GPL 边界：WinFsp 相关代码只存在于本文件，
 * 隔离了 GPLv3+例外 的许可证影响。Overlay Engine / Backend 保持独立。
 */

#include "contracts/fastfs_runtime_contract.h"
#include "vfsbridge/vfsbridge.h"
#include "vfsbridge/view_mutation.h"
#include "unionfs/overlay_view_source.h"
#include "frontends/common/overlay_meta_cache.h"
#include <windows.h>
#ifdef _ReadWriteBarrier
#undef _ReadWriteBarrier
#endif
#include "winfsp_adapter.h"
#include <winfsp/winfsp.h>
#include <string>
#include <memory>
#include <cstdio>
#include <atomic>
#include <cerrno>
#include <mutex>
#include <thread>

// ------------------------------------------------------------------
// WinFspFrontend
// ------------------------------------------------------------------
class WinFspFrontend : public VfsFrontend {
public:
    WinFspFrontend(const FrontendConfig &config)
        : config_(config) {
        ready_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        trim_stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        mutation_dispatcher_ = std::make_shared<ViewMutationDispatcher>();
    }

    ~WinFspFrontend() override {
        unmount();
        stop_idle_trim_thread();
        if (trim_stop_event_) {
            CloseHandle(trim_stop_event_);
            trim_stop_event_ = nullptr;
        }
        if (stop_event_) {
            CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
        if (ready_event_) {
            CloseHandle(ready_event_);
            ready_event_ = nullptr;
        }
    }

    int mount() override {
        // 参数校验：只读挂载（显式 READ_ONLY，或仅提供 lower 而未传 upper）走零盘写入；
        // 可写挂载或未提供 lower 源时保持要求 upper_path 非空（兼容 SL-8 参数契约）。
        const bool has_lower =
            !config_.lower_path.empty() || !config_.lower_paths.empty();
        const bool flag_readonly =
            (config_.mount_flags & FASTFS_MOUNT_FLAG_READ_ONLY) != 0;
        read_only_ = flag_readonly ||
                     (config_.upper_path.empty() && has_lower &&
                      !config_.single_layer_writable);
        if (!read_only_ && config_.upper_path.empty()) {
            error_ = "WinFsp: upper_path 不能为空";
            return 1;
        }
        if (read_only_ && !has_lower) {
            error_ = "WinFsp: 只读挂载必须指定 lower 源";
            return 1;
        }
        if (config_.mount_point.empty()) {
            error_ = "WinFsp: mount_point 不能为空";
            return 1;
        }
        ResetEvent(ready_event_);
        ResetEvent(stop_event_);
        ready_result_ = EINPROGRESS;
        stop_requested_ = false;
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            if (!mutation_dispatcher_)
                mutation_dispatcher_ = std::make_shared<ViewMutationDispatcher>();
        }
        mounted_ = true;
        mounted_once_ = true;
        return 0;
    }

    int run() override {
        if (!mounted_)
            return 1;

        // 直接使用 FspFileSystemStartDispatcher + 实例级 stop_event_，
        // 避免 FspServiceRun + 静态单例带来的单挂载限制、信号劫持与停止竞态。
        enable_backup_restore_privileges();

        std::vector<std::wstring> lower_paths = config_.lower_paths;
        if (lower_paths.empty() && !config_.lower_path.empty())
            lower_paths.push_back(config_.lower_path);

        NTSTATUS result = OverlayFsCreateWithUpperBackend(
            config_.upper_path,
            config_.upper_backend_name,
            lower_paths,
            config_.mount_point,
            L"",
            &fs_,
            read_only_,
            &config_);
        if (!NT_SUCCESS(result)) {
            error_ = "OverlayFsCreate failed: 0x" + ntstatus_hex(result);
            signal_ready(EIO);
            restore_mount_point_dir();
            return 1;
        }

        {
            std::lock_guard<std::mutex> lock(view_mutex_);
            view_source_ = OverlayFsViewSourceGet(fs_);
        }
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            OverlayFsSetMutationDispatcher(fs_, mutation_dispatcher_);
        }

        result = FspFileSystemStartDispatcher(fs_, 0);
        if (!NT_SUCCESS(result)) {
            error_ = "StartDispatcher failed: 0x" + ntstatus_hex(result);
            detach_view_source();
            OverlayFsDelete(fs_);
            fs_ = nullptr;
            signal_ready(EIO);
            restore_mount_point_dir();
            return 1;
        }

        running_ = true;
        start_idle_trim_thread();
        signal_ready(0);

        if (!stop_requested_.load() && stop_event_) {
            WaitForSingleObject(stop_event_, INFINITE);
        }

        stop_idle_trim_thread();
        if (fs_) {
            if (running_) {
                FspFileSystemStopDispatcher(fs_);
                running_ = false;
            }
            detach_view_source();
            OverlayFsDelete(fs_);
            fs_ = nullptr;
        }

        // WinFsp 目录挂载点随卸载删除（FILE_DELETE_ON_CLOSE，见
        // winfsp_adapter.cpp prepare_directory_mount_point）→ 这里补建空目录，
        // 保证卸载后 <p> 仍是可用目录；强杀场景由产品层 ensure_mount_point_dir 兜底。
        restore_mount_point_dir();
        return 0;
    }

    void stop() override {
        stop_requested_ = true;
        if (stop_event_)
            SetEvent(stop_event_);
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
        detach_view_source();
        close_mutation_dispatcher();
        mounted_ = false;
        restore_mount_point_dir();
    }

    const char *name() const override { return "WinFsp"; }

    const std::string &last_error() const override { return error_; }

private:
    static void enable_backup_restore_privileges() {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token))
            return;
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 2;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        tp.Privileges[1].Attributes = SE_PRIVILEGE_ENABLED;
        if (LookupPrivilegeValueW(nullptr, L"SeBackupPrivilege", &tp.Privileges[0].Luid) &&
            LookupPrivilegeValueW(nullptr, L"SeRestorePrivilege", &tp.Privileges[1].Luid)) {
            AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
        }
        CloseHandle(token);
    }
    // WinFsp 目录挂载点由 WinFsp 用 FILE_CREATE 自建、卸载时随句柄删除；
    // 卸载/失败后补建空目录，保证挂载点路径仍可用（强杀场景另由产品层兜底）。
    void restore_mount_point_dir() {
        if (!mounted_once_)
            return;
        std::wstring p = config_.mount_point;
        // 盘符挂载点（"X:" / "X:\"）没有目录可补建；注意不能用 p[1]==':' 判定，
        // 那会把 "D:\..." 这类绝对路径误判为盘符。
        const bool drive_point =
            (p.size() == 2 && p[1] == L':') ||
            (p.size() == 3 && p[1] == L':' && p[2] == L'\\');
        if (p.empty() || drive_point)
            return;
        while (p.size() > 3 && p.back() == L'\\')
            p.pop_back();
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
            return;   // 仍在（未走到 WinFsp 建联接那步）
        if (!CreateDirectoryW(p.c_str(), nullptr) &&
            GetLastError() != ERROR_ALREADY_EXISTS)
            fprintf(stderr, "[winfsp] 重建挂载点目录失败（err=%lu）\n", GetLastError());
    }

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

    static std::string ntstatus_hex(NTSTATUS s) {
        char buf[16];
        sprintf(buf, "%08x", (unsigned)s);
        return buf;
    }

    static uint64_t read_idle_ttl_sec() noexcept {
        return read_overlay_cache_idle_ttl_sec(90ULL);
    }

    void start_idle_trim_thread() {
        stop_idle_trim_thread();
        const uint64_t ttl = read_idle_ttl_sec();
        if (ttl == 0 || !trim_stop_event_ || !fs_) return;
        ResetEvent(trim_stop_event_);
        trim_thread_ = std::thread([this, ttl]() {
            const DWORD interval_ms = 30000;
            for (;;) {
                const DWORD wr = WaitForSingleObject(trim_stop_event_, interval_ms);
                if (wr == WAIT_OBJECT_0) break;
                if (wr == WAIT_TIMEOUT) {
                    if (fs_ && running_) {
                        OverlayFsTrimIdleCaches(fs_, ttl);
                    }
                    continue;
                }
                break;
            }
        });
    }

    void stop_idle_trim_thread() {
        if (trim_stop_event_) {
            SetEvent(trim_stop_event_);
        }
        if (trim_thread_.joinable()) {
            trim_thread_.join();
        }
    }

    FrontendConfig config_;
    FSP_FILE_SYSTEM *fs_ = nullptr;
    HANDLE ready_event_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE trim_stop_event_ = nullptr;
    std::thread trim_thread_;
    std::atomic<int> ready_result_{EINPROGRESS};
    std::atomic<bool> stop_requested_{false};
    std::mutex view_mutex_;
    std::shared_ptr<OverlayViewSource> view_source_;
    std::mutex mutation_mutex_;
    std::shared_ptr<ViewMutationDispatcher> mutation_dispatcher_;
    bool mounted_ = false;
    bool mounted_once_ = false;
    bool running_ = false;
    bool read_only_ = false;
    std::string error_;
};

// ------------------------------------------------------------------
// 插件导出（winfsp-frontend.dll）
// ------------------------------------------------------------------
VFSBRIDGE_EXPORT_PLUGIN_ABI()

static std::unique_ptr<VfsFrontend> create_winfsp_frontend(const FrontendConfig &config) {
    return std::make_unique<WinFspFrontend>(config);
}

// WinFsp 可用性检测（在本插件 DLL 内探测，不污染 vfsbridge 核心）
static bool winfsp_available() {
    // 若宿主（例如 service_owned Worker / cowgit）已通过受控校验并预加载
    // winfsp-x64.dll，直接复用已加载模块，绝不触发 PATH 回退。
    if (GetModuleHandleW(L"winfsp-x64.dll") != nullptr) {
        return true;
    }
    const wchar_t *reg_keys[] = {
        L"SOFTWARE\\WOW6432Node\\WinFsp",
        L"SOFTWARE\\WinFsp",
    };
    for (const wchar_t *subkey : reg_keys) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ, &key) == ERROR_SUCCESS) {
            wchar_t dir[MAX_PATH]{};
            DWORD bytes = sizeof(dir);
            DWORD type = 0;
            const LONG rc = RegQueryValueExW(
                key, L"InstallDir", nullptr, &type,
                reinterpret_cast<LPBYTE>(dir), &bytes);
            RegCloseKey(key);
            if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && dir[0] != L'\0') {
                std::wstring dll(dir);
                if (!dll.empty() && dll.back() != L'\\') dll.push_back(L'\\');
                dll += L"bin\\winfsp-x64.dll";
                const DWORD attr = GetFileAttributesW(dll.c_str());
                if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    return true;
                }
            }
        }
    }
    const char *paths[] = {
        "C:\\Program Files (x86)\\WinFsp\\bin\\winfsp-x64.dll",
        "C:\\Program Files\\WinFsp\\bin\\winfsp-x64.dll",
    };
    for (auto p : paths) {
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES)
            return true;
    }
    return false;
}

// 插件初始化入口：宿主 LoadLibrary 本 DLL 后调用
extern "C" __declspec(dllexport) void vfsbridge_plugin_init() {
    vfsbridge_register(FrontendType::WinFsp, create_winfsp_frontend,
                       winfsp_available);
}
