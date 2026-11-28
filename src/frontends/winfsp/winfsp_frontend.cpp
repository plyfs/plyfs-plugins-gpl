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

#include "../../vfsbridge/vfsbridge.h"
#include "../../vfsbridge/view_mutation.h"
#include "../../unionfs/overlay_view_source.h"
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

// ------------------------------------------------------------------
// WinFspFrontend
// ------------------------------------------------------------------
class WinFspFrontend : public VfsFrontend {
public:
    WinFspFrontend(const FrontendConfig &config)
        : config_(config) {
        ready_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        mutation_dispatcher_ = std::make_shared<ViewMutationDispatcher>();
    }

    ~WinFspFrontend() override {
        unmount();
        if (ready_event_) {
            CloseHandle(ready_event_);
            ready_event_ = nullptr;
        }
    }

    int mount() override {
        // WinFsp 服务模式下，mount 在 run() 的 SvcStart 中完成
        // 这里仅验证参数
        if (config_.upper_path.empty()) {
            error_ = "WinFsp: upper_path 不能为空";
            return 1;
        }
        if (config_.mount_point.empty()) {
            error_ = "WinFsp: mount_point 不能为空";
            return 1;
        }
        ResetEvent(ready_event_);
        ready_result_ = EINPROGRESS;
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

        g_instance = this;
        NTSTATUS result = FspServiceRun(L"unionfs-win",
                                        &WinFspFrontend::svc_start,
                                        &WinFspFrontend::svc_stop,
                                        nullptr);
        service_ = nullptr;
        if (ready_result_ == EINPROGRESS)
            signal_ready(EIO);
        // WinFsp 目录挂载点随卸载删除（FILE_DELETE_ON_CLOSE，见
        // winfsp_adapter.cpp prepare_directory_mount_point）→ 这里补建空目录，
        // 保证卸载后 <p> 仍是可用目录；强杀场景由产品层 ensure_mount_point_dir 兜底。
        restore_mount_point_dir();
        if (!NT_SUCCESS(result)) {
            error_ = "FspServiceRun failed: 0x" + ntstatus_hex(result);
            return 1;
        }
        // 服务控制循环正常退出不代表 SvcStart 成功；CLI 必须传播启动失败。
        if (ready_result_.load() != 0)
            return 1;
        return 0;
    }

    void stop() override {
        FSP_SERVICE *service = service_.load();
        if (service) {
            FspServiceStop(service);
        } else if (fs_ && running_) {
            FspFileSystemStopDispatcher(fs_);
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
        // FspServiceRun 返回后 fs_ 已由 SvcStop 清理
        detach_view_source();
        close_mutation_dispatcher();
        fs_ = nullptr;
        service_ = nullptr;
        running_ = false;
        mounted_ = false;
        restore_mount_point_dir();
    }

    const char *name() const override { return "WinFsp"; }

    const std::string &last_error() const override { return error_; }

    // 静态服务回调（FspServiceRun 需要 C 函数指针）
    static NTSTATUS svc_start(FSP_SERVICE *service, ULONG argc, PWSTR *argv) {
        (void)argc; (void)argv;
        WinFspFrontend *self = g_instance;
        if (!self) return STATUS_INTERNAL_ERROR;
        self->service_ = service;

        // Enable backup/restore privileges（与原版一致）
        HANDLE token;
        TOKEN_PRIVILEGES tp;
        tp.PrivilegeCount = 2;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        tp.Privileges[1].Attributes = SE_PRIVILEGE_ENABLED;
        LookupPrivilegeValueW(nullptr, L"SeBackupPrivilege", &tp.Privileges[0].Luid);
        LookupPrivilegeValueW(nullptr, L"SeRestorePrivilege", &tp.Privileges[1].Luid);
        OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token);
        AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
        CloseHandle(token);

        // 组装 lower 层列表（从底到顶）：显式 lower_paths 优先，
        // 否则回退单 lower_path（向后兼容）
        std::vector<std::wstring> lower_paths = self->config_.lower_paths;
        if (lower_paths.empty() && !self->config_.lower_path.empty())
            lower_paths.push_back(self->config_.lower_path);

        NTSTATUS result = OverlayFsCreateWithUpperBackend(
            self->config_.upper_path,
            self->config_.upper_backend_name,
            lower_paths,
            self->config_.mount_point,
            L"",
            &self->fs_);
        if (!NT_SUCCESS(result)) {
            self->error_ = "OverlayFsCreate failed: 0x" + self->ntstatus_hex(result);
            self->signal_ready(EIO);
            return result;
        }

        {
            std::lock_guard<std::mutex> lock(self->view_mutex_);
            self->view_source_ = OverlayFsViewSourceGet(self->fs_);
        }
        {
            std::lock_guard<std::mutex> lock(self->mutation_mutex_);
            OverlayFsSetMutationDispatcher(self->fs_, self->mutation_dispatcher_);
        }

        result = FspFileSystemStartDispatcher(self->fs_, 0);
        if (!NT_SUCCESS(result)) {
            self->error_ = "StartDispatcher failed: 0x" + self->ntstatus_hex(result);
            self->detach_view_source();
            OverlayFsDelete(self->fs_);
            self->fs_ = nullptr;
            self->signal_ready(EIO);
            return result;
        }
        self->running_ = true;
        self->signal_ready(0);
        return STATUS_SUCCESS;
    }

    static NTSTATUS svc_stop(FSP_SERVICE *service) {
        (void)service;
        WinFspFrontend *self = g_instance;
        if (!self) return STATUS_INTERNAL_ERROR;
        if (self->fs_) {
            if (self->running_) {
                FspFileSystemStopDispatcher(self->fs_);
                self->running_ = false;
            }
            self->detach_view_source();
            OverlayFsDelete(self->fs_);
            self->fs_ = nullptr;
        }
        self->service_ = nullptr;
        return STATUS_SUCCESS;
    }

private:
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

    static WinFspFrontend *g_instance;

    FrontendConfig config_;
    FSP_FILE_SYSTEM *fs_ = nullptr;
    std::atomic<FSP_SERVICE *> service_{nullptr};
    HANDLE ready_event_ = nullptr;
    std::atomic<int> ready_result_{EINPROGRESS};
    std::mutex view_mutex_;
    std::shared_ptr<OverlayViewSource> view_source_;
    std::mutex mutation_mutex_;
    std::shared_ptr<ViewMutationDispatcher> mutation_dispatcher_;
    bool mounted_ = false;
    bool mounted_once_ = false;
    bool running_ = false;
    std::string error_;
};

WinFspFrontend *WinFspFrontend::g_instance = nullptr;

// ------------------------------------------------------------------
// 插件导出（winfsp-frontend.dll）
// ------------------------------------------------------------------
VFSBRIDGE_EXPORT_PLUGIN_ABI()

static std::unique_ptr<VfsFrontend> create_winfsp_frontend(const FrontendConfig &config) {
    return std::make_unique<WinFspFrontend>(config);
}

// WinFsp 可用性检测（在本插件 DLL 内探测，不污染 vfsbridge 核心）
static bool winfsp_available() {
    // WinFsp 驱动存在检查（常见安装路径）
    const char *paths[] = {
        "C:\\Program Files (x86)\\WinFsp\\bin\\winfsp-x64.dll",
        "C:\\Program Files\\WinFsp\\bin\\winfsp-x64.dll",
    };
    for (auto p : paths) {
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES)
            return true;
    }
    // 兜底：尝试加载（驱动可能在其他路径）
    HMODULE h = LoadLibraryA("winfsp-x64.dll");
    if (h) {
        FreeLibrary(h);
        return true;
    }
    return false;
}

// 插件初始化入口：宿主 LoadLibrary 本 DLL 后调用
extern "C" __declspec(dllexport) void vfsbridge_plugin_init() {
    vfsbridge_register(FrontendType::WinFsp, create_winfsp_frontend,
                       winfsp_available);
}
