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

#include "../../vfsbridge/vfsbridge.h"
#include "../../vfsbridge/view_mutation.h"
#include "../../runtime/mount_plan/format_probe.h"
#include "../../unionfs/overlayfs.h"
#include "../../unionfs/overlay_view_source.h"
#include "../../vfsbridge/backend.h"
#include <windows.h>
#include "dokan.h"
#include <string>
#include <memory>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <cerrno>
#include <mutex>
#include <vector>

// ------------------------------------------------------------------
// 文件上下文（存于 DOKAN_FILE_INFO.Context）
// ------------------------------------------------------------------
struct DokanFileCtx {
    FileHandle fh = nullptr;      // backend 文件句柄（目录为 nullptr）
    Layer layer = Layer::NotFound;
    int lower_index = -1;         // 来源 lower 下标（SL-9：多 lower 精确回读）
    bool is_dir = false;
    std::wstring rel_path;
    bool modified = false;
    bool deleted = false;
};

// ------------------------------------------------------------------
// DokanFrontend
// ------------------------------------------------------------------
class DokanFrontend : public VfsFrontend {
public:
    DokanFrontend(const FrontendConfig &config) : config_(config) {
        ready_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        mutation_dispatcher_ = std::make_shared<ViewMutationDispatcher>();
        g_self = this;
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

        // 组装 lower 层（从底到顶）
        std::vector<std::wstring> lower_paths = config_.lower_paths;
        if (lower_paths.empty() && !config_.lower_path.empty())
            lower_paths.push_back(config_.lower_path);

        // 创建 backends（通过注册表：支持自定义可写 upper 后端与插件 lower）
        const std::string upper_name =
            config_.upper_backend_name.empty() ? std::string("ntfs") : config_.upper_backend_name;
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
        auto upper = vfsbridge_create_backend_by_name(upper_name, config_.upper_path);
        if (!upper) {
            error_ = "create upper backend failed (" + upper_name +
                     ", err=" + std::to_string(GetLastError()) + ")";
            return 1;
        }
        std::vector<std::unique_ptr<Backend>> lowers;
        for (const auto &lp : lower_paths) {
            BackendPlan plan;
            std::string probe_error;
            if (!vfsbridge_resolve_backend(lp, &plan, &probe_error)) {
                error_ = probe_error + ": " + to_utf8(lp);
                return 1;
            }
            std::unique_ptr<Backend> bk;
            const std::string &bk_name = !plan.backend_name.empty()
                ? plan.backend_name
                : std::string(vfsbridge_backend_type_name(plan.backend));
            const std::wstring &effective_lp =
                !plan.effective_source_path.empty() ? plan.effective_source_path : lp;
            if (!vfsbridge_backend_registered_by_name(bk_name)) {
                const wchar_t *plugin = !plan.plugin_dll.empty()
                    ? plan.plugin_dll.c_str()
                    : vfsbridge_backend_plugin_name(plan.backend);
                error_ = "backend plugin not loaded: " +
                    (plugin ? to_utf8(plugin) : bk_name);
                return 1;
            }
            bk = vfsbridge_create_backend_by_name(bk_name, effective_lp);
            if (!bk) {
                error_ = "open lower failed: " + to_utf8(lp) + " (err=" + std::to_string(GetLastError()) + ")";
                return 1;
            }
            lowers.push_back(std::move(bk));
        }

        ovl_ = std::make_unique<OverlayFs>(std::move(upper), std::move(lowers));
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

        // Dokan 挂载点要求 "X:\" 或目录路径（尾部反斜杠）
        std::wstring mp = config_.mount_point;
        if (mp.size() == 2 && mp[1] == L':' && mp.back() != L'\\')
            mp.push_back(L'\\');

        DOKAN_OPTIONS opt = {};
        opt.Version = DOKAN_VERSION;
        opt.Options = DOKAN_OPTION_REMOVABLE;
        opt.MountPoint = const_cast<wchar_t *>(mp.c_str());
        opt.Timeout = 15000;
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
        ops.DeleteFile          = cb_delete_file;
        ops.DeleteDirectory     = cb_delete_dir;
        ops.MoveFile            = cb_move;
        ops.SetEndOfFile        = cb_set_eof;
        ops.SetFileAttributes   = cb_set_attrs;
        ops.SetFileTime         = cb_set_time;
        ops.GetDiskFreeSpace    = cb_free_space;
        ops.GetVolumeInformation = cb_volume_info;
        ops.Mounted             = cb_mounted;
        ops.Unmounted           = cb_unmounted;

DokanInit();
        int rc = DokanMain(&opt, &ops);
        DokanShutdown();

        // Dokany 卸载后常把挂载点留下成悬空联接（reparse point → 已消失的 DokanVolume）：
        // 目录"存在但不可访问"（ERROR_NO_SUCH_DEVICE），后续 restore / 重挂 / 目录清理
        // 全部失败。这里只清理联接本体，并把挂载点还原成普通空目录。
        cleanup_mount_point(mp);

        if (ready_result_ == EINPROGRESS)
            signal_ready(EIO);
        return rc == DOKAN_SUCCESS ? 0 : 1;
    }

    void stop() override {
        if (mounted_ && !config_.mount_point.empty())
            DokanRemoveMountPoint(config_.mount_point.c_str());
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
        ovl_.reset();
        mounted_ = false;
    }

    const char *name() const override { return "Dokan"; }

    const std::string &last_error() const override { return error_; }

private:
    // ------------------------------------------------------------------
    // 工具
    // ------------------------------------------------------------------
    static DokanFrontend *g_self;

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

    /// 清理 Dokany 卸载后残留的挂载点联接（悬空 junction）。
    ///
    /// Dokany 把目录挂载点实现成 reparse point；卸载后联接本体不会自动删除，
    /// 目标卷消失 → 目录"存在但不可访问"（ERROR_NO_SUCH_DEVICE）。只处理
    /// IO_REPARSE_TAG_MOUNT_POINT（挂载点联接），其它 reparse（ProjFS 占位符、
    /// 用户 symlink/junction）一律不动；盘符挂载（X:\）跳过。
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

        std::vector<BYTE> buf(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
        DWORD bytes = 0;
        BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0,
                                  buf.data(), (DWORD)buf.size(), &bytes, nullptr);
        CloseHandle(h);

        DWORD tag = 0;
        if (ok && bytes >= sizeof(DWORD))
            tag = *reinterpret_cast<const DWORD *>(buf.data());
        if (tag != IO_REPARSE_TAG_MOUNT_POINT) return;

        // RemoveDirectoryW 删的是联接本体（不触碰目标）；随后补回普通空目录
        if (RemoveDirectoryW(mp.c_str()))
            CreateDirectoryW(mp.c_str(), nullptr);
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
        std::wstring p = file_name ? file_name : L"";
        // Dokan 路径以 \ 开头（相对卷根）
        if (!p.empty() && p[0] == L'\\') p = p.substr(1);
        return p;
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

    static bool want_write(ACCESS_MASK desired_access) {
        return (desired_access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    }

    // ------------------------------------------------------------------
    // 回调
    // ------------------------------------------------------------------
    static NTSTATUS cb_create(LPCWSTR FileName, PDOKAN_IO_SECURITY_CONTEXT,
                              ACCESS_MASK DesiredAccess, ULONG FileAttributes,
                              ULONG, ULONG CreateDisposition, ULONG CreateOptions,
                              PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = g_self;
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = rel_path(FileName);

        bool is_dir_request = (CreateOptions & FILE_DIRECTORY_FILE) != 0;
        bool overwrite = (CreateDisposition == FILE_OVERWRITE_IF ||
                          CreateDisposition == FILE_OVERWRITE ||
                          CreateDisposition == FILE_SUPERSEDE);

        auto *ctx = new DokanFileCtx();
        ctx->is_dir = is_dir_request;
        ctx->rel_path = rel;
        bool changed = false;

        LookupResult r = self->ovl_->lookup(rel);
        bool exists = (r.layer == Layer::Upper || r.layer == Layer::Lower);

        if (exists && (CreateDisposition == FILE_CREATE)) {
            // 已存在 + 要求新建 → 冲突
            delete ctx;
            return STATUS_OBJECT_NAME_COLLISION;
        }
        if (!exists && (CreateDisposition == FILE_OPEN)) {
            delete ctx;
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }

        // 目录：仅验证存在（mkdir 场景走 ovl_->mkdir）
        if (is_dir_request || (exists && r.stat.is_directory)) {
            if (!exists) {
                int rc = self->ovl_->mkdir(rel);
                if (rc != 0) {
                    delete ctx;
                    return rc == EEXIST ? STATUS_OBJECT_NAME_COLLISION : STATUS_ACCESS_DENIED;
                }
                ctx->layer = Layer::Upper;
                changed = true;
            } else {
                ctx->layer = r.layer;
                if (r.layer == Layer::Lower)
                    ctx->lower_index = self->ovl_->visible_lower_index(rel);
            }
            ctx->is_dir = true;
            fi->IsDirectory = TRUE;
            fi->Context = (ULONG64)ctx;
            if (changed) {
                self->notify_change(ViewChangeKind::Subtree, rel);
                self->notify_mutation(ViewMutationKind::Changed, ViewMutationScope::Subtree, rel);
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
        Layer layer = Layer::NotFound;
        int lower_index = -1;
        int rc;
        bool content_mutated = false;
        if (exists) {
            bool for_write = want_write(DesiredAccess) || overwrite;
            changed = for_write;
            rc = self->ovl_->open_ex(rel, for_write, &fh, &layer, &lower_index);
            if (rc != 0) { delete ctx; return map_overlay_err(rc, STATUS_ACCESS_DENIED); }
            if (overwrite && layer == Layer::Upper) {
                // 截断（overwrite 语义）
                HANDLE h = (HANDLE)fh;
                SetFilePointer(h, 0, nullptr, FILE_BEGIN);
                SetEndOfFile(h);
                content_mutated = true;
            }
        } else {
            uint32_t attrs = FileAttributes ? FileAttributes : FILE_ATTRIBUTE_NORMAL;
            rc = self->ovl_->create(rel, attrs, &fh);
            if (rc != 0) { delete ctx; return map_overlay_err(rc, STATUS_ACCESS_DENIED); }
            layer = Layer::Upper;
            changed = true;
            content_mutated = true;
        }
        ctx->fh = fh;
        ctx->layer = layer;
        ctx->lower_index = lower_index;
        ctx->modified = content_mutated;
        fi->Context = (ULONG64)ctx;
        if (changed)
            self->notify_change(ViewChangeKind::Path, rel);
        return STATUS_SUCCESS;
    }

    static void cb_cleanup(LPCWSTR FileName, PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        DokanFrontend *self = g_self;
        // 删除语义：Dokany 在 Cleanup 时处理 DeletePending
        // （DeleteFile/DeleteDirectory 仅标记意图，真正删除在此完成）
        if (fi->DeletePending) {
            if (self && self->ovl_) {
                if (ctx && ctx->fh) {
                    self->ovl_->close_at(ctx->fh, ctx->layer, ctx->lower_index);
                    ctx->fh = nullptr;
                }
                std::wstring rel = rel_path(FileName);
                self->ovl_->delete_path(rel);
                self->notify_change(ViewChangeKind::Subtree, rel);
                if (!ctx || !ctx->deleted) {
                    if (ctx) ctx->deleted = true;
                    const bool is_dir = (ctx && ctx->is_dir) || fi->IsDirectory;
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
        if (ctx && ctx->fh && self && self->ovl_) {
            self->ovl_->close_at(ctx->fh, ctx->layer, ctx->lower_index);
            ctx->fh = nullptr;
        }
    }

    static void cb_close(LPCWSTR, PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx) return;
        DokanFrontend *self = g_self;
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
        DokanFrontend *self = g_self;
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!self || !self->ovl_ || !ctx)
            return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = ctx->rel_path.empty() ? rel_path(FileName) : ctx->rel_path;
        self->notify_change(ViewChangeKind::Path, rel);
        FileHandle fh = ctx->fh;
        Layer layer = ctx->layer;
        int lower_index = ctx->lower_index;
        bool temp_open = false;
        if (!fh) {
            if (self->ovl_->open_ex(rel, false, &fh, &layer, &lower_index) != 0)
                return STATUS_OBJECT_NAME_NOT_FOUND;
            temp_open = true;
        }
        Backend *bk = self->ovl_->backend_of(layer, lower_index);
        if (!bk) {
            if (temp_open) self->ovl_->close_at(fh, layer, lower_index);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
        size_t rd = 0;
        int rc = bk->read(fh, Buffer, BufferLength, (uint64_t)Offset, &rd);
        if (temp_open) self->ovl_->close_at(fh, layer, lower_index);
        if (rc != 0) return STATUS_UNSUCCESSFUL;
        *pReadBytes = (DWORD)rd;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_write(LPCWSTR FileName, LPCVOID Buffer, DWORD NumberOfBytesToWrite,
                             LPDWORD pNumberOfBytesWritten, LONGLONG Offset,
                             PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = g_self;
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!self || !self->ovl_ || !ctx)
            return STATUS_INVALID_DEVICE_REQUEST;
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
            ctx->layer = layer;
            ctx->lower_index = lower_index;   // copy-up 后应为 Upper/-1
        }
        Backend *bk = self->ovl_->upper_backend();
        uint64_t write_offset = (Offset < 0) ? 0ULL : (uint64_t)Offset;
        if (fi->WriteToEndOfFile || Offset < 0) {
            LARGE_INTEGER fsz{};
            if (!GetFileSizeEx((HANDLE)fh, &fsz)) {
                if (temp_open) self->ovl_->close_at(fh, layer, lower_index);
                return STATUS_UNSUCCESSFUL;
            }
            write_offset = (uint64_t)fsz.QuadPart;
        }
        size_t written = 0;
        int rc = bk->write(fh, Buffer, NumberOfBytesToWrite,
                           write_offset, &written);
        if (temp_open) self->ovl_->close_at(fh, layer, lower_index);
        if (rc != 0) return STATUS_UNSUCCESSFUL;
        ctx->modified = true;
        self->notify_change(ViewChangeKind::Path, rel);
        *pNumberOfBytesWritten = (LONG)written;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_flush(LPCWSTR, PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx || !ctx->fh || ctx->layer != Layer::Upper)
            return STATUS_SUCCESS;
        if (!FlushFileBuffers((HANDLE)ctx->fh))
            return STATUS_UNSUCCESSFUL;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_get_info(LPCWSTR FileName, BY_HANDLE_FILE_INFORMATION *buf,
                                PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = g_self;
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = rel_path(FileName);
        FileStat st;
        if (ctx && ctx->layer == Layer::Upper) {
            Backend *bk = self->ovl_->backend_of(ctx->layer, ctx->lower_index);
            if (!bk || bk->stat(rel, &st) != 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        } else {
            LookupResult r = self->ovl_->lookup(rel);
            if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted)
                return STATUS_OBJECT_NAME_NOT_FOUND;
            st = r.stat;
        }
        stat_to_finfo(st, buf);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_find_files(LPCWSTR FileName,
                                  PFillFindData pFillFindData,
                                  PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = g_self;
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = rel_path(FileName);
        std::vector<DirEntry> entries;
        if (self->ovl_->readdir(rel, &entries) != 0)
            return STATUS_UNSUCCESSFUL;
        for (auto &e : entries) {
            WIN32_FIND_DATAW fd;
            stat_to_find(e, &fd);
            if (pFillFindData(&fd, fi))
                break;
        }
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_delete_file(LPCWSTR FileName, PDOKAN_FILE_INFO fi) {
        DokanFrontend *self = g_self;
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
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
        }
        // 立即执行删除（whiteout 语义，与 unionfs/WinFsp 一致）
        // 注：原实现仅设 DeletePending 等 Cleanup，但 Dokan 的 DeletePending
        //     标志在 DeleteFile 返回后时序不可靠（真挂载实测删除不生效），
        //     Cleanup 时检查常为 FALSE。改为 DeleteFile 立即删除 + Cleanup
        //     幂等兜底（cb_cleanup 已处理）。
        int rc = self->ovl_->delete_path(rel);
        if (rc != 0 && rc != ENOENT)
            return STATUS_UNSUCCESSFUL;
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
        DokanFrontend *self = g_self;
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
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
        if (ctx) ctx->rel_path = to;
        self->notify_change(ViewChangeKind::Subtree, from);
        self->notify_change(ViewChangeKind::Subtree, to);
        const auto scope = is_dir ? ViewMutationScope::Subtree : ViewMutationScope::Path;
        self->notify_mutation(ViewMutationKind::Renamed, scope, from, scope, to);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_set_eof(LPCWSTR FileName, LONGLONG Length, PDOKAN_FILE_INFO fi) {
        auto *ctx = (DokanFileCtx *)fi->Context;
        if (!ctx || !ctx->fh || ctx->layer != Layer::Upper)
            return STATUS_ACCESS_DENIED;
        LARGE_INTEGER li;
        li.QuadPart = Length;
        if (!SetFilePointerEx((HANDLE)ctx->fh, li, nullptr, FILE_BEGIN))
            return STATUS_UNSUCCESSFUL;
        if (!SetEndOfFile((HANDLE)ctx->fh))
            return STATUS_UNSUCCESSFUL;
        ctx->modified = true;
        if (g_self)
            g_self->notify_change(ViewChangeKind::Path, rel_path(FileName));
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_set_attrs(LPCWSTR FileName, DWORD FileAttributes,
                                 PDOKAN_FILE_INFO fi) {
        // lower 只读；upper 文件直接设置属性
        DokanFrontend *self = g_self;
        if (!self || !self->ovl_) return STATUS_INVALID_DEVICE_REQUEST;
        std::wstring rel = rel_path(FileName);
        Backend *bk = self->ovl_->upper_backend();
        if (!bk->exists(rel)) return STATUS_ACCESS_DENIED;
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
        (void)LastWriteTime; (void)fi;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_free_space(PULONGLONG FreeBytesAvailable,
                                  PULONGLONG TotalNumberOfBytes,
                                  PULONGLONG TotalNumberOfFreeBytes,
                                  PDOKAN_FILE_INFO fi) {
        (void)fi;
        ULARGE_INTEGER free_, total_;
        if (!GetDiskFreeSpaceExW(nullptr, &free_, &total_, nullptr))
            return STATUS_UNSUCCESSFUL;
        *FreeBytesAvailable = free_.QuadPart;
        *TotalNumberOfBytes = total_.QuadPart;
        *TotalNumberOfFreeBytes = free_.QuadPart;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_volume_info(LPWSTR VolumeNameBuffer,
                                   DWORD VolumeNameSize, LPDWORD VolumeSerialNumber,
                                   LPDWORD MaximumComponentLength,
                                   LPDWORD FileSystemFlags,
                                   LPWSTR FileSystemNameBuffer,
                                   DWORD FileSystemNameSize,
                                   PDOKAN_FILE_INFO fi) {
        (void)fi;
        // 受缓冲区大小限制的有界拷贝（Dokan 传入的缓冲区可能很小）
        if (VolumeNameSize > 0) {
            wcsncpy(VolumeNameBuffer, L"unionfs", VolumeNameSize - 1);
            VolumeNameBuffer[VolumeNameSize - 1] = L'\0';
        }
        if (FileSystemNameSize > 0) {
            wcsncpy(FileSystemNameBuffer, L"unionfs", FileSystemNameSize - 1);
            FileSystemNameBuffer[FileSystemNameSize - 1] = L'\0';
        }
        *VolumeSerialNumber = 0x556e696f;
        *MaximumComponentLength = 255;
        *FileSystemFlags = FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
                           FILE_UNICODE_ON_DISK | FILE_SUPPORTS_REMOTE_STORAGE;
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_mounted(LPCWSTR, PDOKAN_FILE_INFO) {
        if (g_self)
            g_self->signal_ready(0);
        return STATUS_SUCCESS;
    }

    static NTSTATUS cb_unmounted(PDOKAN_FILE_INFO) {
        if (g_self && g_self->ready_result_ == EINPROGRESS)
            g_self->signal_ready(EIO);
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

    std::unique_ptr<OverlayFs> ovl_;
    HANDLE ready_event_ = nullptr;
    std::atomic<int> ready_result_{EINPROGRESS};
    std::mutex view_mutex_;
    std::shared_ptr<OverlayViewSource> view_source_;
    std::mutex mutation_mutex_;
    std::shared_ptr<ViewMutationDispatcher> mutation_dispatcher_;
    bool mounted_ = false;
    std::string error_;
    FrontendConfig config_;
};

DokanFrontend *DokanFrontend::g_self = nullptr;

// ------------------------------------------------------------------
// 插件导出（dokany-frontend.dll，LGPL 边界）
// ------------------------------------------------------------------
VFSBRIDGE_EXPORT_PLUGIN_ABI()

static std::unique_ptr<VfsFrontend> create_dokan_frontend(const FrontendConfig &config) {
    return std::make_unique<DokanFrontend>(config);
}

// Dokan 可用性：dokan2.dll 存在（运行时库）
static bool dokan_available() {
    return GetFileAttributesA("C:\\Windows\\System32\\dokan2.dll")
           != INVALID_FILE_ATTRIBUTES;
}

extern "C" __declspec(dllexport) void vfsbridge_plugin_init() {
    vfsbridge_register(FrontendType::Dokan, create_dokan_frontend, dokan_available);
    fprintf(stderr, "[Dokan] plugin registered\n");
}
