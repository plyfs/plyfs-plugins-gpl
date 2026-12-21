/**
 * @file winfsp_adapter.cpp
 *
 * WinFsp 适配器实现。
 *
 * 将 OverlayFs 的语义通过 WinFsp 原生 FSP_FILE_SYSTEM_INTERFACE 暴露为
 * Windows 文件系统。
 *
 * 架构：
 *   FSP_FILE_SYSTEM → UserContext = OverlayFsContext
 *   PFileContext     = OverlayFileContext* (per open file state)
 *
 * 每个回调中：
 *   1. 从 FileSystem->UserContext 获取 OverlayFs
 *   2. 查找/创建对应的 OverlayFileContext
 *   3. 调用 OverlayFs 或直接操作 Backend
 */

// IMPORTANT: Include windows.h BEFORE winfsp.h so we can undef the
// _ReadWriteBarrier macro that conflicts with WinFsp's function declaration.
#include <windows.h>
#ifdef _ReadWriteBarrier
#undef _ReadWriteBarrier
#endif

#include "winfsp_adapter.h"
#include "create_profile.h"
#include "unionfs/overlay_filters.h"
#include "unionfs/slab_backend.h"
#include "frontends/common/null_readonly_upper_backend.h"
#include "vfsbridge/vfsbridge.h"
#include "runtime/mount_plan/format_probe.h"
#include <strsafe.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>
#include <memory>
#include <algorithm>
#include <vector>
#include <unordered_map>
#include <mutex>

// A11 独立诊断构建启用；默认构建不产生记录或求值参数，不改变 callback 返回。
#ifdef FASTFS_WINFSP_DIRECTORY_DIAGNOSTICS
#include <cstdio>
static void trace_directory_callback(const char *event, const std::wstring &path,
                                     int rc = 0, unsigned long status = 0,
                                     unsigned options = 0, unsigned access = 0,
                                     size_t sd_size = 0) {
    static const char digits[] = "0123456789abcdef";
    std::string encoded;
    for (wchar_t unit : path) {
        for (int shift = 12; shift >= 0; shift -= 4)
            encoded += digits[(static_cast<unsigned>(unit) >> shift) & 15];
    }
    fprintf(stderr, "[SL7-A11]{\"event\":\"%s\",\"tick_ms\":%llu,\"thread\":%lu,"
            "\"path_utf16_hex\":\"%s\",\"rc\":%d,\"status\":%lu,"
            "\"options\":%u,\"access\":%u,\"sd_size\":%zu}\n",
            event, static_cast<unsigned long long>(GetTickCount64()), GetCurrentThreadId(),
            encoded.c_str(), rc, status, options, access, sd_size);
    fflush(stderr);
}
#else
#define trace_directory_callback(...) ((void)0)
#endif

/* ================================================================ */
/*  Metadata cache（Lower 层 stat 缓存，实例级有界 LRU）              */
/*  位于 OverlayFsContext::meta_cache，按挂载实例隔离、卸载释放。      */
/*  COW/whiteout/rename 时经 invalidate_lower_cache() 失效。        */
/* ================================================================ */

static void put_dir_case(OverlayFsContext *ctx, const std::wstring &exact_dir) {
    if (!ctx || ctx->dynamic_metadata || !ctx->has_case_sensitive_backend || exact_dir.empty()) return;
    const std::wstring key = OverlayMetaCache::normalize_key(exact_dir);
    if (key.empty()) return;
    std::lock_guard<std::mutex> lk(ctx->dir_case_mu);
    ctx->dir_case_cache.put(key, exact_dir);
}

static void invalidate_dir_case(OverlayFsContext *ctx, const std::wstring &path, bool is_tree) {
    if (!ctx || !ctx->has_case_sensitive_backend) return;
    const std::wstring key = OverlayMetaCache::normalize_key(path);
    std::lock_guard<std::mutex> lk(ctx->dir_case_mu);
    if (key.empty()) {
        ctx->dir_case_cache.clear();
        return;
    }
    if (!is_tree) {
        ctx->dir_case_cache.erase(key);
        return;
    }
    const std::wstring prefix = key + L"\\";
    ctx->dir_case_cache.erase_if([&](const std::wstring &k, const std::wstring &) {
        return k == key || (k.size() > prefix.size() && k.compare(0, prefix.size(), prefix) == 0);
    });
}

static std::wstring rewrite_prefix_from_dir_case_cache(OverlayFsContext *ctx,
                                                       const std::wstring &rel) {
    if (!ctx || !ctx->has_case_sensitive_backend || rel.empty()) return rel;
    std::wstring clean = rel;
    std::replace(clean.begin(), clean.end(), L'/', L'\\');
    while (!clean.empty() && clean.front() == L'\\') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == L'\\') clean.pop_back();
    if (clean.empty() || ctx->dynamic_metadata) return clean;

    std::lock_guard<std::mutex> lk(ctx->dir_case_mu);
    std::wstring exact;
    if (ctx->dir_case_cache.get(OverlayMetaCache::normalize_key(clean), &exact)) {
        return exact;
    }
    size_t pos = clean.find_last_of(L'\\');
    while (pos != std::wstring::npos) {
        const std::wstring prefix = clean.substr(0, pos);
        if (ctx->dir_case_cache.get(OverlayMetaCache::normalize_key(prefix), &exact)) {
            return exact + clean.substr(pos);
        }
        pos = (pos == 0) ? std::wstring::npos : clean.find_last_of(L'\\', pos - 1);
    }
    return clean;
}

static std::wstring path_basename(const std::wstring &rel) {
    if (rel.empty()) return {};
    const size_t pos = rel.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? rel : rel.substr(pos + 1);
}

static void invalidate_lower_cache(FSP_FILE_SYSTEM *fs,
                                   const std::wstring &path,
                                   bool is_tree = false) {
    if (!fs || !fs->UserContext) return;
    auto *ctx = (OverlayFsContext *)fs->UserContext;
    if (is_tree) ctx->meta_cache.invalidate_tree(path);
    else ctx->meta_cache.invalidate(path);
    invalidate_dir_case(ctx, path, is_tree);
}

static LookupResult cached_lookup_fs(FSP_FILE_SYSTEM *fs,
                                     const std::wstring &rel,
                                     int *out_lower_index = nullptr,
                                     std::wstring *out_canonical_name = nullptr) {
    auto *ctx = fs ? (OverlayFsContext *)fs->UserContext : nullptr;
    if (!ctx || !ctx->overlay) {
        if (out_lower_index) *out_lower_index = -1;
        if (out_canonical_name) out_canonical_name->clear();
        return {};
    }
    return ctx->meta_cache.cached_lookup(
        ctx->overlay.get(), ctx->read_only, rel, out_lower_index, out_canonical_name);
}

static std::wstring join_upper_path(const std::wstring &root, const std::wstring &rel) {
    std::wstring full = root;
    if (!rel.empty()) {
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/')
            full.push_back(L'\\');
        full += rel;
    }
    return full;
}

static bool is_reserved_overlay_leaf(const std::wstring &rel) {
    const size_t slash = rel.rfind(L'\\');
    const std::wstring name = (slash != std::wstring::npos) ? rel.substr(slash + 1) : rel;
    return is_whiteout_name(name) || is_internal_tmp_name(name);
}

static bool has_upper_whiteout(Backend *upper, const std::wstring &rel) {
    const size_t slash = rel.rfind(L'\\');
    const std::wstring name = (slash != std::wstring::npos) ? rel.substr(slash + 1) : rel;
    const std::wstring parent = (slash != std::wstring::npos) ? rel.substr(0, slash) : L"";
    const std::wstring wh = parent.empty() ? to_whiteout_name(name)
                                           : (parent + L"\\" + to_whiteout_name(name));
    return upper->exists(wh);
}

static bool query_handle_file_name(HANDLE h, std::wstring *out) {
    alignas(FILE_NAME_INFO) BYTE buf[sizeof(FILE_NAME_INFO) + 1024 * sizeof(WCHAR)];
    if (!GetFileInformationByHandleEx(h, FileNameInfo, buf, sizeof(buf)))
        return false;
    const auto *info = reinterpret_cast<const FILE_NAME_INFO *>(buf);
    const size_t chars = info->FileNameLength / sizeof(WCHAR);
    if (chars == 0 || (info->FileNameLength % sizeof(WCHAR)) != 0 ||
        sizeof(FILE_NAME_INFO) - sizeof(WCHAR) + info->FileNameLength > sizeof(buf))
        return false;
    out->assign(info->FileName, chars);
    while (out->size() > 1 && out->back() == L'\\')
        out->pop_back();
    return !out->empty();
}

// Verify an upper-only, case-insensitive NTFS parent live and resolve its exact
// on-disk parent spelling in one handle check. The subsequent CREATE_NEW on NTFS
// then enforces upper case-insensitive collision atomically without re-scanning
// ancestor directories or repeating overlay lookups.
static bool slab_parent_absent_in_lowers(OverlayFsContext *ctx, const std::wstring &parent) {
    if (!ctx || !ctx->overlay) return false;
    if (!ctx->dynamic_metadata) {
        bool cached = false;
        {
            std::lock_guard<std::mutex> lk(ctx->slab_lower_absent_mu);
            if (ctx->slab_lower_absent_dirs.get(parent, &cached))
                return cached;
        }
        FileStat st{};
        bool absent = true;
        for (const auto &lower : ctx->overlay->lowers()) {
            if (lower->stat(parent, &st) != ENOENT) {
                absent = false;
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lk(ctx->slab_lower_absent_mu);
            ctx->slab_lower_absent_dirs.put(parent, absent);
        }
        return absent;
    }
    FileStat st{};
    for (const auto &lower : ctx->overlay->lowers()) {
        if (lower->stat(parent, &st) != ENOENT)
            return false;
    }
    return true;
}

static bool try_prepare_upper_only_create(OverlayFsContext *ctx,
                                          const std::wstring &rel,
                                          std::wstring *out_canonical_rel) {
    if (!ctx || ctx->read_only)
        return false;
    if (!ctx->upper_is_slab && (!ctx->dynamic_metadata || !ctx->upper_is_ntfs))
        return false;
    const size_t slash = rel.rfind(L'\\');
    if (slash == std::wstring::npos || slash == 0 || slash + 1 >= rel.size() ||
        rel.find_first_of(L"/*?:") != std::wstring::npos ||
        std::any_of(rel.begin(), rel.end(), [](wchar_t c) { return c > 127; }))
        return false;
    const std::wstring parent = rel.substr(0, slash);
    const std::wstring leaf = rel.substr(slash + 1);
    if (leaf == L"." || leaf == L".." || is_whiteout_name(leaf) || is_internal_tmp_name(leaf))
        return false;

    if (ctx->upper_is_slab) {
        PROFILE_CREATE(upper_only_create_probe);
        if (!slab_parent_absent_in_lowers(ctx, parent))
            return false;
        Backend *upper = ctx->overlay->upper_backend();
        std::wstring exact_parent;
        if (!plyfs::slab_backend_exact_path(upper, parent, &exact_parent))
            return false;
        FileStat st{};
        if (upper->stat(exact_parent, &st) != 0 || !st.is_directory)
            return false;
        const std::wstring canonical = exact_parent + L"\\" + leaf;
        if (ctx->overlay->is_protected_path(canonical) ||
            has_upper_whiteout(upper, exact_parent) ||
            has_upper_whiteout(upper, canonical))
            return false;
        *out_canonical_rel = canonical;
        return true;
    }

    if (ctx->upper_root.empty() || ctx->upper_root_file_name.empty())
        return false;
    const std::wstring dir = join_upper_path(ctx->upper_root, parent);
    if (dir.size() >= 240)
        return false;

    PROFILE_CREATE(upper_only_create_probe);
    FileStat st{};
    for (const auto &lower : ctx->overlay->lowers()) {
        if (lower->stat(parent, &st) != ENOENT)
            return false;
    }

    HANDLE h = CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION bhfi{};
    constexpr auto case_info = static_cast<FILE_INFO_BY_HANDLE_CLASS>(23);
    ULONG flags = 0;
    std::wstring vol_name;
    const bool ok =
        GetFileInformationByHandle(h, &bhfi) &&
        (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
        bhfi.dwVolumeSerialNumber == ctx->upper_root_volume_serial &&
        GetFileInformationByHandleEx(h, case_info, &flags, sizeof(flags)) &&
        flags == 0 &&
        query_handle_file_name(h, &vol_name);
    CloseHandle(h);
    if (!ok)
        return false;

    const std::wstring prefix = (ctx->upper_root_file_name == L"\\")
        ? L"\\" : (ctx->upper_root_file_name + L"\\");
    if (vol_name.size() <= prefix.size() ||
        vol_name.compare(0, prefix.size(), prefix) != 0)
        return false;
    const std::wstring exact_parent = vol_name.substr(prefix.size());
    if (exact_parent.size() != parent.size() ||
        _wcsicmp(exact_parent.c_str(), parent.c_str()) != 0)
        return false;

    const std::wstring canonical = exact_parent + L"\\" + leaf;
    Backend *upper = ctx->overlay->upper_backend();
    if (ctx->overlay->is_protected_path(canonical) ||
        has_upper_whiteout(upper, exact_parent) ||
        has_upper_whiteout(upper, canonical))
        return false;

    *out_canonical_rel = canonical;
    return true;
}

// Prove absence of a leaf in an NTFS-only directory after the caller already
// observed ERROR_FILE_NOT_FOUND from GetFileAttributesW(upper_path).
// Never caches across writes or HEAD changes.
static bool upper_only_miss_after_enoent(OverlayFsContext *ctx, const std::wstring &path) {
    if (!ctx)
        return false;
    if (!ctx->upper_is_slab && (!ctx->dynamic_metadata || !ctx->upper_is_ntfs))
        return false;
    const auto slash = path.rfind(L'\\');
    if (slash == std::wstring::npos || slash == 0 ||
        path.find_first_of(L"/*?:") != std::wstring::npos ||
        std::any_of(path.begin(), path.end(), [](wchar_t c) { return c > 127; }))
        return false;

    const std::wstring parent = path.substr(0, slash);
    if (ctx->upper_is_slab) {
        PROFILE_CREATE(upper_only_probe);
        if (!slab_parent_absent_in_lowers(ctx, parent)) return false;
        FileStat st{};
        return ctx->overlay->upper_backend()->stat(parent, &st) == 0 && st.is_directory;
    }

    if (ctx->upper_root.empty())
        return false;
    const std::wstring dir = join_upper_path(ctx->upper_root, parent);
    if (dir.size() >= 240)
        return false;

    PROFILE_CREATE(upper_only_probe);
    FileStat st{};
    for (const auto &lower : ctx->overlay->lowers()) {
        if (lower->stat(parent, &st) != ENOENT) return false;
    }

    HANDLE h = CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    // FileCaseSensitiveInfo is gated on NTDDI_VERSION in older SDK headers.
    constexpr auto case_info = static_cast<FILE_INFO_BY_HANDLE_CLASS>(23);
    ULONG flags = 0;
    const bool insensitive = GetFileInformationByHandleEx(h, case_info, &flags, sizeof(flags)) &&
                             flags == 0;
    CloseHandle(h);
    return insensitive;
}

// A new leaf in an NTFS-only directory does not require enumerating its
// siblings. Prove absence for this request, never across writes or HEAD changes.
// Mixed directories, case-sensitive NTFS and uncertain probes keep the merged scan.
static bool upper_only_miss(OverlayFsContext *ctx, const std::wstring &path) {
    if (!ctx || !ctx->dynamic_metadata || !ctx->upper_is_ntfs || ctx->upper_root.empty())
        return false;
    const std::wstring full = join_upper_path(ctx->upper_root, path);
    if (full.size() >= 240)
        return false;
    if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES ||
        GetLastError() != ERROR_FILE_NOT_FOUND)
        return false;
    return upper_only_miss_after_enoent(ctx, path);
}

/// 在 WinFsp CaseSensitiveSearch=0 卷上，将内核可能大写化的路径（如 CWD 相对打开产生的
/// "\REPO\.git\config"）还原为后端真实大小写路径（如 "repo\.git\config"）。
/// 纯 NTFS 卷零额外开销；非 NTFS 后端优先命中 dir_case_cache / exact lookup，仅 miss 时逐段 readdir。
static LookupResult resolve_lookup_fs(FSP_FILE_SYSTEM *fs,
                                      const std::wstring &rel,
                                      std::wstring *out_resolved = nullptr,
                                      int *out_lower_index = nullptr,
                                      std::wstring *out_canonical_name = nullptr,
                                      bool *confirmed_miss = nullptr) {
    PROFILE_CREATE(resolve_lookup_fs);
    if (confirmed_miss) *confirmed_miss = false;
    auto *ctx = fs ? (OverlayFsContext *)fs->UserContext : nullptr;
    if (!ctx || !ctx->overlay) {
        if (out_resolved) *out_resolved = rel;
        if (out_lower_index) *out_lower_index = -1;
        if (out_canonical_name) out_canonical_name->clear();
        return {};
    }
    if (!ctx->has_case_sensitive_backend || rel.empty()) {
        if (out_resolved) *out_resolved = rel;
        return ctx->meta_cache.cached_lookup(
            ctx->overlay.get(), ctx->read_only, rel, out_lower_index, out_canonical_name);
    }

    OverlayFs *ovl = ctx->overlay.get();
    const std::wstring candidate = rewrite_prefix_from_dir_case_cache(ctx, rel);

    // 1. 先检查 OverlayMetaCache（含 Lower 缓存与 RO 负缓存）
    OverlayCachedMeta cm;
    if (ctx->meta_cache.get(candidate, &cm)) {
        if (cm.layer == Layer::NotFound) {
            if (out_resolved) *out_resolved = candidate;
            if (out_lower_index) *out_lower_index = -1;
            if (out_canonical_name) out_canonical_name->clear();
            return {};
        }
        if (cm.layer == Layer::Lower && !cm.canonical_rel.empty()) {
            if (cm.stat.is_directory) put_dir_case(ctx, cm.canonical_rel);
            if (out_resolved) *out_resolved = cm.canonical_rel;
            if (out_lower_index) *out_lower_index = cm.lower_index;
            if (out_canonical_name) *out_canonical_name = cm.canonical_name;
            LookupResult r;
            r.layer = cm.layer;
            r.stat = cm.stat;
            r.lower_index = cm.lower_index;
            return r;
        }
    }

    // 2. 尝试改写前缀后的直接 lookup（绝大多数请求一次命中，零 readdir）
    LookupResult r;
    {
        PROFILE_CREATE(overlay_lookup);
        r = ovl->lookup(candidate);
    }
    if (r.layer == Layer::Upper || r.layer == Layer::Lower) {
        if (r.stat.is_directory) put_dir_case(ctx, candidate);
        int li = -1;
        if (r.layer == Layer::Lower) {
            li = (r.lower_index >= 0)
                     ? r.lower_index
                     : ((ovl->lowers().size() == 1) ? 0 : ovl->visible_lower_index(candidate));
            r.lower_index = li;
            OverlayCachedMeta m;
            m.layer = Layer::Lower;
            m.lower_index = li;
            m.stat = r.stat;
            m.canonical_rel = candidate;
            ctx->meta_cache.put(candidate, m);
        }
        if (out_resolved) *out_resolved = candidate;
        if (out_lower_index) *out_lower_index = li;
        if (out_canonical_name) out_canonical_name->clear();
        return r;
    }

    if (r.layer == Layer::NotFound && upper_only_miss(ctx, candidate)) {
        if (confirmed_miss) *confirmed_miss = true;
        if (out_resolved) *out_resolved = candidate;
        if (out_lower_index) *out_lower_index = -1;
        if (out_canonical_name) out_canonical_name->clear();
        return {};
    }

    // 3. 逐段大小写无关匹配（处理 WinFsp 上送的大写目录/文件名，如 REPO\.git\config）
    std::wstring cur;
    LookupResult last_r{};
    size_t i = 0;
    const size_t n = candidate.size();
    bool any_comp = false;
    while (i < n) {
        while (i < n && (candidate[i] == L'\\' || candidate[i] == L'/')) ++i;
        if (i >= n) break;
        size_t j = i;
        while (j < n && candidate[j] != L'\\' && candidate[j] != L'/') ++j;
        const std::wstring comp = candidate.substr(i, j - i);
        i = j;
        any_comp = true;

        const std::wstring trial = cur.empty() ? comp : (cur + L"\\" + comp);
        LookupResult tr = ovl->lookup(trial);
        if (tr.layer == Layer::Upper || tr.layer == Layer::Lower) {
            cur = trial;
            last_r = tr;
            if (tr.stat.is_directory) put_dir_case(ctx, cur);
            continue;
        }

        std::vector<DirEntry> entries;
        bool matched = false;
        PROFILE_CREATE(miss_scan);
        if (ovl->readdir(cur, &entries) == 0) {
            PROFILE_ENTRIES(miss_scan, entries.size());
            for (const auto &e : entries) {
                if (_wcsicmp(e.name.c_str(), comp.c_str()) == 0) {
                    const std::wstring next_path = cur.empty() ? e.name : (cur + L"\\" + e.name);
                    LookupResult er = ovl->lookup(next_path);
                    if (er.layer == Layer::Upper || er.layer == Layer::Lower) {
                        cur = next_path;
                        last_r = er;
                        if (er.stat.is_directory) put_dir_case(ctx, cur);
                        matched = true;
                        break;
                    }
                }
            }
        }
        if (!matched) {
            if (ctx->read_only) {
                OverlayCachedMeta nm;
                nm.layer = Layer::NotFound;
                nm.lower_index = -1;
                ctx->meta_cache.put(candidate, nm);
            }
            if (out_resolved) *out_resolved = candidate;
            if (out_lower_index) *out_lower_index = -1;
            if (out_canonical_name) out_canonical_name->clear();
            return {};
        }
    }

    if (!any_comp) {
        if (out_resolved) *out_resolved = candidate;
        if (out_lower_index) *out_lower_index = -1;
        if (out_canonical_name) out_canonical_name->clear();
        return {};
    }

    int li = -1;
    const std::wstring bname = path_basename(cur);
    if (last_r.layer == Layer::Lower) {
        li = (last_r.lower_index >= 0)
                 ? last_r.lower_index
                 : ((ovl->lowers().size() == 1) ? 0 : ovl->visible_lower_index(cur));
        last_r.lower_index = li;
        OverlayCachedMeta m;
        m.layer = Layer::Lower;
        m.lower_index = li;
        m.stat = last_r.stat;
        m.canonical_name = bname;
        m.canonical_rel = cur;
        ctx->meta_cache.put(cur, m);
    }
    if (out_resolved) *out_resolved = cur;
    if (out_lower_index) *out_lower_index = li;
    if (out_canonical_name) *out_canonical_name = bname;
    return last_r;
}

static std::wstring resolve_parent_case_fs(FSP_FILE_SYSTEM *fs, const std::wstring &rel) {
    PROFILE_CREATE(resolve_parent_case_fs);
    auto *ctx = fs ? (OverlayFsContext *)fs->UserContext : nullptr;
    if (!ctx || !ctx->has_case_sensitive_backend || rel.empty()) return rel;
    std::wstring clean = rel;
    std::replace(clean.begin(), clean.end(), L'/', L'\\');
    while (!clean.empty() && clean.front() == L'\\') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == L'\\') clean.pop_back();
    const size_t sep = clean.find_last_of(L'\\');
    if (sep == std::wstring::npos) return clean;
    const std::wstring parent = clean.substr(0, sep);
    const std::wstring leaf = clean.substr(sep + 1);
    if (ctx->dynamic_metadata) {
        // WinFsp can uppercase the destination parents. A case-insensitive
        // Git lookup succeeds with that spelling, but creating it in the
        // upper gives Git two directory names and invalidates the wrong one.
        // Resolve only existing parents, never the user's new leaf name.
        std::wstring dir;
        for (size_t start = 0; start < sep; ) {
            const size_t end = clean.find(L'\\', start);
            const std::wstring part = clean.substr(start, end - start);
            std::vector<DirEntry> entries;
            PROFILE_CREATE(parent_scan);
            if (ctx->overlay->readdir(dir, &entries) != 0) return clean;
            PROFILE_ENTRIES(parent_scan, entries.size());
            const DirEntry *match = nullptr;
            for (const auto &entry : entries) {
                if (!(entry.attributes & FILE_ATTRIBUTE_DIRECTORY) ||
                    _wcsicmp(entry.name.c_str(), part.c_str()) != 0)
                    continue;
                if (!match || entry.name == part) match = &entry;
            }
            if (!match) return clean;
            if (!dir.empty()) dir += L'\\';
            dir += match->name;
            start = end + 1;
        }
        return dir + L"\\" + leaf;
    }
    std::wstring resolved_parent;
    LookupResult pr = resolve_lookup_fs(fs, parent, &resolved_parent);
    if (pr.layer == Layer::Upper || pr.layer == Layer::Lower) {
        return resolved_parent.empty() ? leaf : (resolved_parent + L"\\" + leaf);
    }
    return clean;
}

/// Resolve the canonical on-backend spelling of an existing file/dir before copy-up,
/// deletion, or mutation notification. Prevents WinFsp CaseSensitiveSearch=0 uppercased
/// paths (e.g. `src\APP.PY` matching `GitBackend`'s icase_map) from landing in SlabUpper
/// or FSMonitor notifications with corrupted casing.
static std::wstring resolve_exact_existing_case_fs(FSP_FILE_SYSTEM *fs,
                                                   const std::wstring &rel,
                                                   Layer layer) {
    auto *ctx = fs ? static_cast<OverlayFsContext *>(fs->UserContext) : nullptr;
    if (!ctx || !ctx->overlay || rel.empty()) return rel;
    if (layer == Layer::Upper && ctx->upper_is_slab) {
        std::wstring exact;
        if (plyfs::slab_backend_exact_path(ctx->overlay->upper_backend(), rel, &exact) && !exact.empty()) {
            return exact;
        }
        return rel;
    }
    if (layer == Layer::Lower) {
        std::wstring clean = rel;
        std::replace(clean.begin(), clean.end(), L'/', L'\\');
        while (!clean.empty() && clean.front() == L'\\') clean.erase(clean.begin());
        while (!clean.empty() && clean.back() == L'\\') clean.pop_back();
        if (clean.empty()) return rel;
        std::wstring cur;
        size_t pos = 0;
        while (pos < clean.size()) {
            size_t next = clean.find(L'\\', pos);
            const std::wstring part = (next == std::wstring::npos)
                ? clean.substr(pos)
                : clean.substr(pos, next - pos);
            std::vector<DirEntry> entries;
            if (ctx->overlay->readdir(cur, &entries) != 0) return rel;
            const DirEntry *match = nullptr;
            for (const auto &entry : entries) {
                if (_wcsicmp(entry.name.c_str(), part.c_str()) != 0) continue;
                if (!match || entry.name == part) match = &entry;
                if (entry.name == part) break;
            }
            if (!match) return rel;
            if (!cur.empty()) cur += L'\\';
            cur += match->name;
            if (next == std::wstring::npos) break;
            pos = next + 1;
        }
        return cur.empty() ? rel : cur;
    }
    return rel;
}

static inline bool want_data_read(UINT32 granted_access) noexcept {
    return (granted_access & (FILE_READ_DATA | GENERIC_READ | GENERIC_ALL |
                              MAXIMUM_ALLOWED | FILE_EXECUTE)) != 0;
}

static NTSTATUS ensure_handle_open_for_read(OverlayFs *ovl, OverlayFileContext *fc) {
    if (!fc) return STATUS_INVALID_HANDLE;
    if (fc->handle_opened.load(std::memory_order_acquire) && fc->handle)
        return STATUS_SUCCESS;
    std::lock_guard<std::mutex> lk(fc->open_mu);
    if (fc->handle) {
        fc->handle_opened.store(true, std::memory_order_release);
        return STATUS_SUCCESS;
    }
    if (!ovl) return STATUS_INVALID_DEVICE_REQUEST;
    FileHandle h = nullptr;
    if (fc->layer == Layer::Lower && fc->lower_index >= 0) {
        Backend *bk = ovl->backend_of(Layer::Lower, fc->lower_index);
        const int rc = bk ? bk->open(fc->path, &h, false) : EIO;
        if (rc != 0)
            return (rc == ENOENT) ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_ACCESS_DENIED;
    } else {
        Layer out_layer = Layer::NotFound;
        int li = -1;
        const int rc = ovl->open_ex(fc->path, false, &h, &out_layer, &li);
        if (rc != 0)
            return (rc == ENOENT) ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_ACCESS_DENIED;
        fc->layer = out_layer;
        fc->lower_index = li;
        fc->is_sparse_cow = false;
        if (out_layer == Layer::Upper && ovl->upper_backend()) {
            bool dummy_blk = false;
            fc->is_sparse_cow = (ovl->upper_backend()->query_block(fc->path, 0, &dummy_blk) == 0);
        }
    }
    fc->handle = h;
    fc->handle_opened.store(true, std::memory_order_release);
    return STATUS_SUCCESS;
}

/* ================================================================ */
/*  Error / path helpers                                            */
/* ================================================================ */

/// Convert GetLastError() to NTSTATUS
static inline NTSTATUS ntstatus_from_win32(DWORD err) {
    return FspNtStatusFromWin32(err);
}

#ifndef STATUS_DISK_FULL
#define STATUS_DISK_FULL ((NTSTATUS)0xC000007FL)
#endif
#ifndef STATUS_NOT_SUPPORTED
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#endif

static inline NTSTATUS errno_to_ntstatus(int err) {
    switch (err) {
    case 0:       return STATUS_SUCCESS;
    case ENOENT:  return STATUS_OBJECT_NAME_NOT_FOUND;
    case EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
    case EACCES:
    case EPERM:   return STATUS_ACCESS_DENIED;
    case EROFS:   return STATUS_MEDIA_WRITE_PROTECTED;
    case ENOSPC:  return STATUS_DISK_FULL;
    case ENOTDIR: return STATUS_NOT_A_DIRECTORY;
    case EISDIR:  return STATUS_FILE_IS_A_DIRECTORY;
    case EINVAL:  return STATUS_INVALID_PARAMETER;
    case ENOTSUP:
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
    case EOPNOTSUPP:
#endif
                  return STATUS_NOT_SUPPORTED;
    default:      return STATUS_UNSUCCESSFUL;
    }
}

/// Get OverlayFs from FSP_FILE_SYSTEM
static inline OverlayFs *get_overlay(FSP_FILE_SYSTEM *fs) {
    return ((OverlayFsContext *)fs->UserContext)->overlay.get();
}

static void notify_view(FSP_FILE_SYSTEM *fs, ViewChangeKind kind,
                        const std::wstring &path) {
    PROFILE_CREATE(notify_view);
    OverlayFsNotifyChange(fs, ViewChange{kind, path, 0});
}

static void notify_mutation(FSP_FILE_SYSTEM *fs, ViewMutationKind kind,
                            ViewMutationScope scope, const std::wstring &path,
                            ViewMutationScope dst_scope = ViewMutationScope::Path,
                            const std::wstring &dst_path = L"") {
    PROFILE_CREATE(notify_mutation);
    if (!fs || !fs->UserContext || path.empty()) return;
    if (kind == ViewMutationKind::Renamed && dst_path.empty()) return;
    auto *ctx = (OverlayFsContext *)fs->UserContext;
    auto disp = ctx->mutation_dispatcher;
    if (!disp) return;
    ViewMutation ev{kind, scope, path};
    if (kind == ViewMutationKind::Renamed) {
        ev.destination_scope = dst_scope;
        ev.destination_path = dst_path;
    }
    disp->publish(ev);
}

/// Get relative path from absolute NT path (strip volume prefix if any)
static std::wstring relative_path(FSP_FILE_SYSTEM *fs, PWSTR abs_path) {
    OverlayFsContext *ctx = (OverlayFsContext *)fs->UserContext;

    // If there's a volume prefix, strip it
    if (!ctx->volume_prefix.empty()) {
        size_t plen = ctx->volume_prefix.size();
        if (wcsncmp(abs_path, ctx->volume_prefix.c_str(), plen) == 0) {
            PWSTR rel = abs_path + plen;
            if (*rel == L'\\') rel++;
            return rel;
        }
    }

    // Otherwise, strip leading backslash
    PWSTR p = abs_path;
    if (*p == L'\\') p++;
    return p;
}

/* ================================================================ */
/*  FileInfo helper                                                 */
/* ================================================================ */

/// 获取宽松安全描述符：owner = 当前挂载用户，DACL = Everyone: FILE_ALL_ACCESS。
/// 结果为 self-relative 格式并在进程生命周期内静态缓存，避免每次回调重复查询进程令牌。
/// 实际授权由 overlay 语义控制（写 lower 文件 = copy-up 到 upper）。
struct CachedAllowAllSd {
    alignas(8) UINT8 bytes[512]{};
    SIZE_T size = 0;
    bool valid = false;

    CachedAllowAllSd() {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
            return;
        alignas(8) UINT8 user_sid_buf[SECURITY_MAX_SID_SIZE];
        DWORD token_info_len = 0;
        const BOOL ok = GetTokenInformation(
            tok, TokenUser, user_sid_buf, sizeof(user_sid_buf), &token_info_len);
        CloseHandle(tok);
        if (!ok || token_info_len < sizeof(TOKEN_USER))
            return;

        PSID user_sid = ((PTOKEN_USER)user_sid_buf)->User.Sid;
        DWORD sid_len = GetLengthSid(user_sid);

        alignas(8) UINT8 world_sid[SECURITY_MAX_SID_SIZE];
        DWORD world_len = sizeof(world_sid);
        if (!CreateWellKnownSid(WinWorldSid, nullptr, (PSID)world_sid, &world_len))
            return;

        constexpr SIZE_T kAceHdr = FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart);
        SIZE_T kAceLen = kAceHdr + world_len;
        SIZE_T kAclLen = 8 + kAceLen;
        SIZE_T kTotal = 20 + sid_len * 2 + kAclLen;
        if (kTotal > sizeof(bytes))
            return;

        memset(bytes, 0, sizeof(bytes));
        bytes[0] = 1;
        bytes[2] = 0x04;
        bytes[3] = 0x80;
        *(DWORD *)(bytes + 4) = 20;
        *(DWORD *)(bytes + 8) = 20 + (DWORD)sid_len;
        *(DWORD *)(bytes + 12) = 0;
        *(DWORD *)(bytes + 16) = 20 + (DWORD)sid_len * 2;

        for (int s = 0; s < 2; s++)
            memcpy(bytes + 20 + s * sid_len, user_sid, sid_len);

        UINT8 *acl = bytes + 20 + sid_len * 2;
        acl[0] = 2;
        *(WORD *)(acl + 2) = (WORD)kAclLen;
        *(WORD *)(acl + 4) = 1;

        UINT8 *ace = acl + 8;
        ace[0] = 0;
        *(WORD *)(ace + 2) = (WORD)kAceLen;
        *(DWORD *)(ace + 4) = 0x001F01FF;
        memcpy(ace + kAceHdr, world_sid, world_len);

        size = kTotal;
        valid = true;
    }
};

static void fill_allow_all_sd(PSECURITY_DESCRIPTOR security_descriptor,
                              SIZE_T *p_security_descriptor_size) {
    if (!p_security_descriptor_size) return;
    static const CachedAllowAllSd kCachedSd;
    if (!kCachedSd.valid) {
        *p_security_descriptor_size = 0;
        return;
    }
    const SIZE_T have = *p_security_descriptor_size;
    *p_security_descriptor_size = kCachedSd.size;
    if (security_descriptor && have >= kCachedSd.size)
        memcpy(security_descriptor, kCachedSd.bytes, kCachedSd.size);
}

static void stat_to_file_info(const FileStat &st, FSP_FSCTL_FILE_INFO *info) {
    info->FileAttributes   = st.attributes;
    info->ReparseTag       = 0;
    info->FileSize         = st.file_size;
    info->AllocationSize   = (st.file_size + OVERLAYFS_ALLOCATION_UNIT - 1)
                             / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;
    info->CreationTime     = st.creation_time;
    info->LastAccessTime   = st.last_access_time;
    info->LastWriteTime    = st.last_write_time;
    info->ChangeTime       = st.last_write_time;
    info->IndexNumber      = st.index_number;
    info->HardLinks        = 0;
}

static UINT64 fnv1a_path_index(const std::wstring &norm_key) noexcept;

static bool fill_upper_dir_info_from_attrs(const std::wstring &full_path,
                                           const std::wstring &rel,
                                           FSP_FSCTL_FILE_INFO *info) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(full_path.c_str(), GetFileExInfoStandard, &fad))
        return false;
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return false;
    FileStat st{};
    st.file_size        = 0;
    st.alloc_size       = 0;
    st.creation_time    = (static_cast<uint64_t>(fad.ftCreationTime.dwHighDateTime) << 32) |
                          fad.ftCreationTime.dwLowDateTime;
    st.last_access_time = (static_cast<uint64_t>(fad.ftLastAccessTime.dwHighDateTime) << 32) |
                          fad.ftLastAccessTime.dwLowDateTime;
    st.last_write_time  = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                          fad.ftLastWriteTime.dwLowDateTime;
    st.attributes       = fad.dwFileAttributes;
    st.index_number     = fnv1a_path_index(OverlayMetaCache::normalize_key(rel));
    st.is_directory     = true;
    if (info) stat_to_file_info(st, info);
    return true;
}

static bool fill_file_info_from_handle(HANDLE h, FSP_FSCTL_FILE_INFO *info,
                                       FileStat *out_stat = nullptr) {
    PROFILE_CREATE(handle_stat);
    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!GetFileInformationByHandle(h, &bhfi))
        return false;
    FileStat st{};
    st.file_size        = (static_cast<uint64_t>(bhfi.nFileSizeHigh) << 32) | bhfi.nFileSizeLow;
    st.alloc_size       = 0;
    st.creation_time    = (static_cast<uint64_t>(bhfi.ftCreationTime.dwHighDateTime) << 32) |
                          bhfi.ftCreationTime.dwLowDateTime;
    st.last_access_time = (static_cast<uint64_t>(bhfi.ftLastAccessTime.dwHighDateTime) << 32) |
                          bhfi.ftLastAccessTime.dwLowDateTime;
    st.last_write_time  = (static_cast<uint64_t>(bhfi.ftLastWriteTime.dwHighDateTime) << 32) |
                          bhfi.ftLastWriteTime.dwLowDateTime;
    st.attributes       = bhfi.dwFileAttributes;
    st.index_number     = (static_cast<uint64_t>(bhfi.nFileIndexHigh) << 32) | bhfi.nFileIndexLow;
    st.is_directory     = (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (out_stat) *out_stat = st;
    if (info) stat_to_file_info(st, info);
    return true;
}

/* ================================================================ */
/*  Per-file context helpers                                        */
/* ================================================================ */

static OverlayFileContext *alloc_file_context(const std::wstring &path) {
    try {
        auto ctx = std::make_unique<OverlayFileContext>();
        ctx->path = path;
        return ctx.release();
    } catch (...) {
        return nullptr;
    }
}

static void free_file_context(OverlayFileContext *ctx) {
    if (ctx) {
        if (ctx->dir_buffer) {
            FspFileSystemDeleteDirectoryBuffer(&ctx->dir_buffer);
        }
        delete ctx;
    }
}

/* ================================================================ */
/*  Callbacks                                                       */
/* ================================================================ */

static NTSTATUS CbGetVolumeInfo(FSP_FILE_SYSTEM *fs,
                                FSP_FSCTL_VOLUME_INFO *volume_info)
{
    OverlayFsContext *ctx = (OverlayFsContext *)fs->UserContext;
    if (ctx && ctx->read_only) {
        // 只读零盘写入模式无宿主 upper 目录，直接汇报只读卷容量与卷标
        volume_info->TotalSize = 64ULL << 30;
        volume_info->FreeSize  = 0;
        wcscpy_s(volume_info->VolumeLabel,
                 sizeof(volume_info->VolumeLabel) / sizeof(WCHAR), L"PlyFS");
        volume_info->VolumeLabelLength =
            static_cast<UINT16>(wcslen(volume_info->VolumeLabel) * sizeof(WCHAR));
        return STATUS_SUCCESS;
    }

    PROFILE_CREATE(CbGetVolumeInfo);
    if (ctx && ctx->upper_is_slab) {
        const uint64_t now = GetTickCount64();
        std::lock_guard<std::mutex> lk(ctx->slab_vol_mu);
        if (ctx->slab_vol_tick_ms != 0 && (now - ctx->slab_vol_tick_ms) < 500ULL) {
            volume_info->TotalSize = ctx->slab_vol_total;
            volume_info->FreeSize  = ctx->slab_vol_free;
            return STATUS_SUCCESS;
        }
        ULARGE_INTEGER total{}, free{};
        std::wstring upper_root = ctx->overlay->upper_backend()->base_path();
        if (!upper_root.empty() && GetDiskFreeSpaceExW(upper_root.c_str(), nullptr, &total, &free)) {
            ctx->slab_vol_total = total.QuadPart;
            ctx->slab_vol_free  = free.QuadPart;
            ctx->slab_vol_tick_ms = now;
            volume_info->TotalSize = ctx->slab_vol_total;
            volume_info->FreeSize  = ctx->slab_vol_free;
            return STATUS_SUCCESS;
        }
    }
    // Report capacity from upper layer
    ULARGE_INTEGER total, free;
    std::wstring upper_root = ctx->overlay->upper_backend()->base_path();
    if (upper_root.empty()) {
        volume_info->TotalSize = 64ULL << 30;
        volume_info->FreeSize  = 0;
        return STATUS_SUCCESS;
    }

    // Query the directory on every request so junction changes and free space
    // stay live. A missing or inaccessible directory can still have a usable
    // volume root; keep the original lookup and its error mapping in that case.
    auto query_space = [&](LPCWSTR path) {
        PROFILE_CREATE(volume_free_space);
        return GetDiskFreeSpaceExW(path, nullptr, &total, &free);
    };
    if (!ctx->query_upper_space || !query_space(upper_root.c_str())) {
        WCHAR root[MAX_PATH];
        {
            PROFILE_CREATE(volume_path);
            if (!GetVolumePathNameW(upper_root.c_str(), root, MAX_PATH))
                return ntstatus_from_win32(GetLastError());
        }
        if (!query_space(root))
            return ntstatus_from_win32(GetLastError());
    }

    volume_info->TotalSize = total.QuadPart;
    volume_info->FreeSize  = free.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS CbSetVolumeLabel(FSP_FILE_SYSTEM *fs,
                                 PWSTR volume_label,
                                 FSP_FSCTL_VOLUME_INFO *volume_info)
{
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS CbGetSecurityByName(FSP_FILE_SYSTEM *fs,
                                    PWSTR file_name, PUINT32 p_file_attributes,
                                    PSECURITY_DESCRIPTOR security_descriptor,
                                    SIZE_T *p_security_descriptor_size)
{
    PROFILE_CREATE(CbGetSecurityByName);
    auto *ctx = static_cast<OverlayFsContext *>(fs->UserContext);
    OverlayFs *ovl = ctx->overlay.get();
    std::wstring rel = relative_path(fs, file_name);
    if (ctx->upper_is_slab && !ctx->read_only &&
        !rel.empty() && rel.find(L'/') == std::wstring::npos && !is_reserved_overlay_leaf(rel)) {
        FileStat st{};
        Backend *upper = ovl->upper_backend();
        if (upper->stat(rel, &st) == 0 && !has_upper_whiteout(upper, rel)) {
            PROFILE_CREATE(upper_security_hit);
            if (p_file_attributes)
                *p_file_attributes = st.attributes;
            fill_allow_all_sd(security_descriptor, p_security_descriptor_size);
            trace_directory_callback("security-return", rel, 0, 0, 0, 0,
                                     p_security_descriptor_size ? *p_security_descriptor_size : 0);
            return STATUS_SUCCESS;
        } else if (upper_only_miss_after_enoent(ctx, rel)) {
            trace_directory_callback("security-return", rel, ENOENT,
                                     static_cast<unsigned long>(STATUS_OBJECT_NAME_NOT_FOUND));
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
    }
    if (ctx->dynamic_metadata && ctx->upper_is_ntfs && !ctx->read_only &&
        !ctx->upper_root.empty() && !rel.empty() &&
        rel.find(L'/') == std::wstring::npos && !is_reserved_overlay_leaf(rel)) {
        const std::wstring full = join_upper_path(ctx->upper_root, rel);
        if (full.size() < 240) {
            const DWORD attrs = GetFileAttributesW(full.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES &&
                (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                !has_upper_whiteout(ovl->upper_backend(), rel)) {
                PROFILE_CREATE(upper_security_hit);
                if (p_file_attributes)
                    *p_file_attributes = attrs;
                fill_allow_all_sd(security_descriptor, p_security_descriptor_size);
                trace_directory_callback("security-return", rel, 0, 0, 0, 0,
                                         p_security_descriptor_size ? *p_security_descriptor_size : 0);
                return STATUS_SUCCESS;
            } else if (attrs == INVALID_FILE_ATTRIBUTES &&
                       GetLastError() == ERROR_FILE_NOT_FOUND &&
                       upper_only_miss_after_enoent(ctx, rel)) {
                trace_directory_callback("security-return", rel, ENOENT,
                                         static_cast<unsigned long>(STATUS_OBJECT_NAME_NOT_FOUND));
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }
        }
    }
    std::wstring resolved_rel;
    LookupResult r = resolve_lookup_fs(fs, rel, &resolved_rel);
    if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted) {
        trace_directory_callback("security-return", rel, ENOENT, static_cast<unsigned long>(STATUS_OBJECT_NAME_NOT_FOUND));
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    // Return file attributes
    if (p_file_attributes)
        *p_file_attributes = r.stat.attributes;

    // 返回缓存的宽松安全描述符（允许所有访问）。
    // 实际授权由 overlay 语义控制：写 lower 文件会触发 copy-up 到 upper，
    // ACL 不应在 WinFsp 安全检查阶段阻止 copy-up 发生。
    // 注意：查询阶段（security_descriptor==NULL）也必须返回正确的大小，
    // 否则 WinFsp 认为无 SD，写入请求会被默认拒绝。
    fill_allow_all_sd(security_descriptor, p_security_descriptor_size);
    trace_directory_callback("security-return", rel, 0, 0, 0, 0,
                             p_security_descriptor_size ? *p_security_descriptor_size : 0);
    return STATUS_SUCCESS;
}

static inline bool is_readonly(FSP_FILE_SYSTEM *fs) {
    OverlayFsContext *ctx = (OverlayFsContext *)fs->UserContext;
    return ctx ? ctx->read_only : false;
}

static inline bool upper_is_ntfs(FSP_FILE_SYSTEM *fs) {
    OverlayFsContext *ctx = (OverlayFsContext *)fs->UserContext;
    return ctx ? ctx->upper_is_ntfs : true;
}

static NTSTATUS CbCreate(FSP_FILE_SYSTEM *fs,
                         PWSTR file_name, UINT32 create_options, UINT32 granted_access,
                         UINT32 file_attributes, PSECURITY_DESCRIPTOR security_descriptor,
                         UINT64 allocation_size,
                         PVOID *p_file_context, FSP_FSCTL_FILE_INFO *file_info)
{
    PROFILE_CREATE(CbCreate);
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    auto *ctx = static_cast<OverlayFsContext *>(fs->UserContext);
    OverlayFs *ovl = ctx->overlay.get();
    std::wstring rel = relative_path(fs, file_name);

    const bool is_dir_create = (create_options & FILE_DIRECTORY_FILE) != 0 ||
        (!upper_is_ntfs(fs) && (file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0);

    std::wstring canonical_rel;
    if (!is_dir_create && try_prepare_upper_only_create(ctx, rel, &canonical_rel)) {
        rel = std::move(canonical_rel);
    } else {
        // Check if file already exists (case-insensitively on CaseSensitiveSearch=0 volumes)
        std::wstring existing_rel;
        LookupResult r = resolve_lookup_fs(fs, rel, &existing_rel);

        if (r.layer == Layer::Upper || r.layer == Layer::Lower) {
            // File exists. If create_options has FILE_DELETE_ON_CLOSE or similar,
            // we handle it. But for a regular create, existing file means collision.
            // However, WinFsp Create callback is called for CREATE_NEW/CREATE_ALWAYS.
            // We'll use Overwrite (called separately) for overwrite cases.
            return STATUS_OBJECT_NAME_COLLISION;
        }

        // Resolve parent directory casing so relative creates inside lowercase CWDs
        // (e.g. WinFsp passing "\REPO\.git\index.lock") land in "repo\.git\index.lock".
        rel = resolve_parent_case_fs(fs, rel);
    }

    // Create the file context
    OverlayFileContext *fc = alloc_file_context(rel);
    if (!fc) return STATUS_INSUFFICIENT_RESOURCES;

    // File doesn't exist (or was whiteouted) — create in upper via overlay
    if (is_dir_create) {
        int rc = ovl->mkdir(rel);
        if (rc != 0) {
            free_file_context(fc);
            return (rc == EEXIST) ? STATUS_OBJECT_NAME_COLLISION : STATUS_UNSUCCESSFUL;
        }
        invalidate_lower_cache(fs, rel, true);
        put_dir_case((OverlayFsContext *)fs->UserContext, rel);

        fc->handle = nullptr;
        fc->layer = Layer::Upper;
        fc->is_directory = true;

        FileStat st{};
        if (ovl->upper_backend()->stat(rel, &st) != 0) {
            free_file_context(fc);
            return STATUS_UNSUCCESSFUL;
        }
        *p_file_context = fc;
        stat_to_file_info(st, file_info);
        notify_view(fs, ViewChangeKind::Path, rel);
        notify_mutation(fs, ViewMutationKind::Changed, ViewMutationScope::Subtree, rel);
        return STATUS_SUCCESS;
    }

    FileHandle h;
    int rc;
    {
        PROFILE_CREATE(overlay_create);
        rc = ovl->create(rel, file_attributes, &h);
    }
    if (rc != 0) {
        free_file_context(fc);
        return (rc == EEXIST) ? STATUS_OBJECT_NAME_COLLISION : STATUS_UNSUCCESSFUL;
    }
    invalidate_lower_cache(fs, rel);

    fc->handle = h;
    fc->layer  = Layer::Upper;
    fc->opened_for_write = true;
    fc->handle_opened.store(h != nullptr, std::memory_order_release);

    FileStat st{};
    if (upper_is_ntfs(fs) && h != nullptr &&
        fill_file_info_from_handle(static_cast<HANDLE>(h), file_info, &st)) {
        fc->is_directory = st.is_directory;
        *p_file_context = fc;
    } else {
        if (ovl->upper_backend()->stat(rel, &st) != 0) {
            ovl->upper_backend()->close(h);
            free_file_context(fc);
            return STATUS_UNSUCCESSFUL;
        }
        fc->is_directory = st.is_directory;
        *p_file_context = fc;
        stat_to_file_info(st, file_info);
    }
    notify_view(fs, ViewChangeKind::Path, rel);
    if (fc->is_directory) {
        notify_mutation(fs, ViewMutationKind::Changed, ViewMutationScope::Subtree, rel);
    } else {
        fc->modified = true;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS CbOpen(FSP_FILE_SYSTEM *fs,
                       PWSTR file_name, UINT32 create_options, UINT32 granted_access,
                       PVOID *p_file_context, FSP_FSCTL_FILE_INFO *file_info)
{
    PROFILE_CREATE(CbOpen);
    auto *ctx = static_cast<OverlayFsContext *>(fs->UserContext);
    OverlayFs *ovl = ctx->overlay.get();
    std::wstring raw_rel = relative_path(fs, file_name);

    // Determine if write access is requested
    const bool for_write = (granted_access & (FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_WRITE)) != 0;
    const bool dir_needs_handle =
        for_write ||
        (granted_access & (DELETE | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | WRITE_DAC | WRITE_OWNER)) != 0;

    if (!for_write && (create_options & FILE_DIRECTORY_FILE) != 0 &&
        (create_options & FILE_NON_DIRECTORY_FILE) == 0 &&
        ctx->upper_is_slab && !ctx->read_only &&
        raw_rel.find(L'/') == std::wstring::npos &&
        (raw_rel.empty() || !is_reserved_overlay_leaf(raw_rel))) {
        PROFILE_CREATE(upper_dir_open);
        Backend *upper = ovl->upper_backend();
        FileStat st{};
        if (upper->stat(raw_rel, &st) == 0 && st.is_directory &&
            (raw_rel.empty() || !has_upper_whiteout(upper, raw_rel))) {
            OverlayFileContext *fc = alloc_file_context(raw_rel);
            if (!fc)
                return STATUS_INSUFFICIENT_RESOURCES;
            PROFILE_ENTRIES(CbOpen, 1);
            fc->handle = nullptr;
            fc->handle_opened.store(false, std::memory_order_release);
            fc->layer = Layer::Upper;
            fc->is_directory = true;
            *p_file_context = fc;
            stat_to_file_info(st, file_info);
            return STATUS_SUCCESS;
        }
    }

    // WinFsp opens existing NTFS upper directories (including root) repeatedly during
    // path traversal. Keep FILE_DIRECTORY_FILE gated so regular file opens never pay
    // an extra GetFileAttributesExW probe.
    if (!for_write && (create_options & FILE_DIRECTORY_FILE) != 0 &&
        (create_options & FILE_NON_DIRECTORY_FILE) == 0 &&
        ctx->dynamic_metadata && ctx->upper_is_ntfs && !ctx->read_only &&
        raw_rel.find(L'/') == std::wstring::npos &&
        (raw_rel.empty() || !is_reserved_overlay_leaf(raw_rel))) {
        PROFILE_CREATE(upper_dir_open);
        Backend *upper = ovl->upper_backend();
        if (!dir_needs_handle && !ctx->upper_root.empty()) {
            const std::wstring full = raw_rel.empty()
                ? ctx->upper_root
                : join_upper_path(ctx->upper_root, raw_rel);
            if (full.size() < 240 &&
                fill_upper_dir_info_from_attrs(full, raw_rel, file_info) &&
                (raw_rel.empty() || !has_upper_whiteout(upper, raw_rel))) {
                OverlayFileContext *fc = alloc_file_context(raw_rel);
                if (!fc)
                    return STATUS_INSUFFICIENT_RESOURCES;
                PROFILE_ENTRIES(CbOpen, 1);
#ifdef FASTFS_WINFSP_CREATE_DIAGNOSTICS
                create_profile::opened(raw_rel, true);
#endif
                fc->handle = nullptr;
                fc->handle_opened.store(false, std::memory_order_release);
                fc->layer = Layer::Upper;
                fc->is_directory = true;
                *p_file_context = fc;
                return STATUS_SUCCESS;
            }
        }
        if ((create_options & FILE_DIRECTORY_FILE) != 0 && !raw_rel.empty()) {
            FileHandle h = nullptr;
            if (upper->open(raw_rel, &h, false) == 0) {
                FileStat st{};
                if (fill_file_info_from_handle(static_cast<HANDLE>(h), file_info, &st) &&
                    st.is_directory && (st.attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                    !has_upper_whiteout(upper, raw_rel)) {
                    OverlayFileContext *fc = alloc_file_context(raw_rel);
                    if (!fc) {
                        upper->close(h);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }
                    PROFILE_ENTRIES(CbOpen, 1);
#ifdef FASTFS_WINFSP_CREATE_DIAGNOSTICS
                    create_profile::opened(raw_rel, true);
#endif
                    fc->handle = h;
                    fc->handle_opened.store(true, std::memory_order_release);
                    fc->layer = Layer::Upper;
                    fc->is_directory = true;
                    *p_file_context = fc;
                    return STATUS_SUCCESS;
                }
                upper->close(h);
            }
        }
    }

    int cached_li = -1;
    std::wstring rel;
    LookupResult r = resolve_lookup_fs(fs, raw_rel, &rel, &cached_li);
    if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (r.stat.is_directory && (create_options & FILE_NON_DIRECTORY_FILE))
        return STATUS_FILE_IS_A_DIRECTORY;
    if (!r.stat.is_directory && (create_options & FILE_DIRECTORY_FILE))
        return STATUS_NOT_A_DIRECTORY;

    PROFILE_ENTRIES(CbOpen, r.stat.is_directory ? 1 : 0);
#ifdef FASTFS_WINFSP_CREATE_DIAGNOSTICS
    create_profile::opened(raw_rel, r.stat.is_directory);
#endif
    if ((r.layer == Layer::Lower || !upper_is_ntfs(fs)) && r.stat.is_directory) {
        if (is_readonly(fs) &&
            (granted_access & (DELETE | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | GENERIC_WRITE)) != 0) {
            return STATUS_MEDIA_WRITE_PROTECTED;
        }
        // 目录 access 位与文件写位重叠；只建立路径上下文，不做文件 open / copy-up。
        int lower_index = -1;
        if (r.layer == Layer::Lower) {
            lower_index = cached_li >= 0 ? cached_li : ovl->visible_lower_index(rel);
            if (lower_index < 0)
                return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        OverlayFileContext *fc = alloc_file_context(rel);
        if (!fc) return STATUS_INSUFFICIENT_RESOURCES;
        fc->layer = r.layer;
        fc->lower_index = lower_index;
        fc->is_directory = true;
        if (r.layer == Layer::Lower) {
            fc->cached_stat = r.stat;
            fc->has_cached_stat = true;
        }
        stat_to_file_info(r.stat, file_info);
        *p_file_context = fc;
        trace_directory_callback("open-directory", rel, 0, 0, create_options, granted_access);
        return STATUS_SUCCESS;
    }

    if (is_readonly(fs) && (for_write || (granted_access & DELETE) != 0))
        return STATUS_MEDIA_WRITE_PROTECTED;

    // Canonicalize spelling before copy-up / delete / slab-upper open so WinFsp
    // uppercased paths never pollute SlabUpper node names or FSMonitor notifications.
    if (r.layer == Layer::Upper && ctx->upper_is_slab) {
        rel = resolve_exact_existing_case_fs(fs, rel, Layer::Upper);
    } else if (r.layer == Layer::Lower && (for_write || (granted_access & DELETE) != 0)) {
        rel = resolve_exact_existing_case_fs(fs, rel, Layer::Lower);
    }

    if (for_write)
        notify_view(fs, ViewChangeKind::Path, rel);

    OverlayFileContext *fc = alloc_file_context(rel);
    if (!fc) return STATUS_INSUFFICIENT_RESOURCES;

    // WinFsp opens ancestor directories repeatedly during path traversal.
    // For read/traverse opens, avoid allocating a kernel NTFS handle; metadata/write
    // callbacks open a writable handle on demand via ensure_upper_for_mutation().
    if (!for_write && r.layer == Layer::Upper && r.stat.is_directory &&
        ctx->dynamic_metadata && ctx->upper_is_ntfs) {
        PROFILE_CREATE(upper_dir_open);
        if (!dir_needs_handle) {
            fc->handle = nullptr;
            fc->handle_opened.store(false, std::memory_order_release);
            fc->layer = Layer::Upper;
            fc->is_directory = true;
            stat_to_file_info(r.stat, file_info);
            *p_file_context = fc;
            return STATUS_SUCCESS;
        }
        Backend *upper = ovl->upper_backend();
        FileHandle h = nullptr;
        if (upper->open(rel, &h, false) == 0) {
            BY_HANDLE_FILE_INFORMATION info{};
            if (GetFileInformationByHandle(static_cast<HANDLE>(h), &info) &&
                (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                ((UINT64(info.nFileIndexHigh) << 32) | info.nFileIndexLow) == r.stat.index_number) {
                fc->handle = h;
                fc->handle_opened.store(true, std::memory_order_release);
                fc->layer = Layer::Upper;
                fc->is_directory = true;
                stat_to_file_info(r.stat, file_info);
                *p_file_context = fc;
                return STATUS_SUCCESS;
            }
            upper->close(h);
        }
    }

    // Regular NTFS upper file already located by resolve_lookup_fs: avoid a second
    // overlay lookup, duplicate .cowmap probes and path-based stat when not sparse COW.
    if (r.layer == Layer::Upper && !r.stat.is_directory && ctx->upper_is_ntfs &&
        !(for_write && ovl->is_protected_path(rel)) &&
        !ovl->upper_backend()->exists(rel + L".cowmap")) {
        PROFILE_CREATE(upper_file_open);
        Backend *upper = ovl->upper_backend();
        FileHandle h = nullptr;
        if (upper->open(rel, &h, for_write) == 0) {
            FileStat st{};
            if (fill_file_info_from_handle(static_cast<HANDLE>(h), file_info, &st) &&
                !st.is_directory && st.index_number == r.stat.index_number) {
                if (for_write)
                    invalidate_lower_cache(fs, rel);
                fc->handle = h;
                fc->layer = Layer::Upper;
                fc->lower_index = -1;
                fc->opened_for_write = for_write;
                fc->is_sparse_cow = false;
                fc->is_directory = false;
                fc->handle_opened.store(true, std::memory_order_release);
                *p_file_context = fc;
                return STATUS_SUCCESS;
            }
            upper->close(h);
        }
    }

    if (!for_write && r.layer == Layer::Lower &&
        (cached_li >= 0 || !want_data_read(granted_access))) {
        FileHandle h = nullptr;
        if (want_data_read(granted_access) && cached_li >= 0) {
            Backend *bk = ovl->backend_of(Layer::Lower, cached_li);
            const int rc = bk ? bk->open(rel, &h, false) : EIO;
            trace_directory_callback("open-return", rel, rc,
                static_cast<unsigned long>(rc == 0 ? STATUS_SUCCESS :
                    (rc == ENOENT ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_ACCESS_DENIED)),
                create_options, granted_access);
            if (rc != 0) {
                free_file_context(fc);
                return (rc == ENOENT) ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_ACCESS_DENIED;
            }
        } else {
            trace_directory_callback("open-return", rel, 0, STATUS_SUCCESS,
                                     create_options, granted_access);
        }
        fc->handle = h;
        fc->layer = Layer::Lower;
        fc->lower_index = cached_li;
        fc->opened_for_write = false;
        fc->is_directory = false;
        fc->cached_stat = r.stat;
        fc->has_cached_stat = true;
        fc->handle_opened.store(h != nullptr, std::memory_order_release);
        *p_file_context = fc;
        stat_to_file_info(r.stat, file_info);
        return STATUS_SUCCESS;
    }

    Layer out_layer;
    FileHandle h;
    int lower_index = -1;
    int rc = ovl->open_ex(rel, for_write, &h, &out_layer, &lower_index);
    trace_directory_callback("open-return", rel, rc,
        static_cast<unsigned long>(rc == 0 ? STATUS_SUCCESS :
            (rc == ENOENT ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_ACCESS_DENIED)),
        create_options, granted_access);
    if (rc != 0) {
        free_file_context(fc);
        if (rc == ENOENT)
            return STATUS_OBJECT_NAME_NOT_FOUND;
        if (rc == ENOTDIR)
            return STATUS_NOT_A_DIRECTORY;
        if (rc == EISDIR)
            return STATUS_FILE_IS_A_DIRECTORY;
        return STATUS_ACCESS_DENIED;
    }
    if (for_write && out_layer == Layer::Upper)
        invalidate_lower_cache(fs, rel);

    fc->handle = h;
    fc->layer  = out_layer;
    fc->lower_index = lower_index;   // SL-9：记住这一层，读/关都回到同一后端
    fc->opened_for_write = (for_write && out_layer == Layer::Upper);
    fc->is_sparse_cow = false;
    if (out_layer == Layer::Upper && ovl->upper_backend()) {
        bool dummy_blk = false;
        fc->is_sparse_cow = (ovl->upper_backend()->query_block(rel, 0, &dummy_blk) == 0);
    }
    fc->handle_opened.store(h != nullptr, std::memory_order_release);

    FileStat st{};
    if (!for_write && out_layer == Layer::Lower) {
        st = r.stat;
        fc->cached_stat = st;
        fc->has_cached_stat = true;
        fc->is_directory = st.is_directory;
        *p_file_context = fc;
        stat_to_file_info(st, file_info);
    } else if (out_layer == Layer::Upper && upper_is_ntfs(fs) && h != nullptr &&
               fill_file_info_from_handle(static_cast<HANDLE>(h), file_info, &st)) {
        fc->is_directory = st.is_directory;
        *p_file_context = fc;
    } else {
        Backend *bk = ovl->backend_of(out_layer, lower_index);
        if (!bk || bk->stat(rel, &st) != 0) {
            if (bk) bk->close(h);
            free_file_context(fc);
            return STATUS_UNSUCCESSFUL;
        }
        fc->is_directory = st.is_directory;
        *p_file_context = fc;
        stat_to_file_info(st, file_info);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS CbOverwrite(FSP_FILE_SYSTEM *fs,
                            PVOID file_context, UINT32 file_attributes,
                            BOOLEAN replace_file_attributes, UINT64 allocation_size,
                            FSP_FSCTL_FILE_INFO *file_info)
{
    PROFILE_CREATE(CbOverwrite);
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    OverlayFileContext *fc = (OverlayFileContext *)file_context;

    // Write operations only ever touch the upper layer (NtfsBackend).
    // Open with write access performs copy-up first, so a lower-layer
    // context here indicates an internal error — refuse defensively.
    if (fc->layer != Layer::Upper)
        return STATUS_ACCESS_DENIED;

    // COW 已完成：该文件现在在 Upper，Lower 缓存条目失效
    invalidate_lower_cache(fs, fc->path);
    notify_view(fs, ViewChangeKind::Path, fc->path);
    fc->modified = true;

    if (!upper_is_ntfs(fs)) {
        OverlayFs *ovl = get_overlay(fs);
        int trc = ovl->upper_backend()->truncate(fc->path, 0);
        if (trc == ENOTSUP) {
            if (fc->handle) {
                ovl->close(fc->handle, Layer::Upper);
                fc->handle = nullptr;
            }
            ovl->upper_backend()->unlink(fc->path);
            FileHandle new_h = nullptr;
            int rc = ovl->upper_backend()->create(
                fc->path, file_attributes ? file_attributes : FILE_ATTRIBUTE_ARCHIVE, &new_h);
            if (rc != 0)
                return errno_to_ntstatus(rc);
            fc->handle = new_h;
        } else if (trc != 0) {
            return errno_to_ntstatus(trc);
        }
        FileStat st{};
        if (ovl->upper_backend()->stat(fc->path, &st) == 0)
            stat_to_file_info(st, file_info);
        return STATUS_SUCCESS;
    }

    HANDLE h = (HANDLE)fc->handle;

    // Truncate the file
    FILE_ALLOCATION_INFO alloc_info = {0};
    SetFileInformationByHandle(h, FileAllocationInfo, &alloc_info, sizeof(alloc_info));

    // Set attributes if specified
    if (file_attributes) {
        FILE_BASIC_INFO basic = {0};
        basic.FileAttributes = file_attributes;
        SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof(basic));
    }

    // Get updated info
    BY_HANDLE_FILE_INFORMATION bhfi;
    GetFileInformationByHandle(h, &bhfi);
    file_info->FileAttributes = bhfi.dwFileAttributes;
    file_info->FileSize = ((UINT64)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
    file_info->AllocationSize = (file_info->FileSize + OVERLAYFS_ALLOCATION_UNIT - 1)
                                / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;
    file_info->CreationTime = ((PLARGE_INTEGER)&bhfi.ftCreationTime)->QuadPart;
    file_info->LastAccessTime = ((PLARGE_INTEGER)&bhfi.ftLastAccessTime)->QuadPart;
    file_info->LastWriteTime = ((PLARGE_INTEGER)&bhfi.ftLastWriteTime)->QuadPart;
    file_info->ChangeTime = file_info->LastWriteTime;

    return STATUS_SUCCESS;
}

static VOID CbCleanup(FSP_FILE_SYSTEM *fs,
                      PVOID file_context, PWSTR file_name, ULONG flags)
{
    PROFILE_CREATE(CbCleanup);
    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    if (!fc) return;

    if ((flags & FspCleanupDelete) && !is_readonly(fs)) {
        // File marked for deletion
        OverlayFs *ovl = get_overlay(fs);
        std::wstring rel = fc->path;

        // Close the handle first (so file is not in use)
        Backend *bk = ovl->backend_of(fc->layer, fc->lower_index);
        if (bk && fc->handle)
            bk->close(fc->handle);

        fc->handle = nullptr;
        fc->handle_opened.store(false, std::memory_order_release);

        // Perform deletion with overlay semantics
        ovl->delete_path(rel);
        invalidate_lower_cache(fs, rel, fc->is_directory);
        fc->deleted = true;
        notify_view(fs, ViewChangeKind::Subtree, rel);
        notify_mutation(fs, ViewMutationKind::Deleted,
                        fc->is_directory ? ViewMutationScope::Subtree : ViewMutationScope::Path,
                        rel);
    } else if (fc->modified && !fc->deleted) {
        fc->modified = false;
        notify_mutation(fs, ViewMutationKind::Changed,
                        fc->is_directory ? ViewMutationScope::Subtree : ViewMutationScope::Path,
                        fc->path);
    }
}

static VOID CbClose(FSP_FILE_SYSTEM *fs,
                    PVOID file_context)
{
    PROFILE_CREATE(CbClose);
    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    if (!fc) return;

    OverlayFs *ovl = get_overlay(fs);

    // Close the handle if still open (not cleaned up)
    if (fc->handle) {
        PROFILE_CREATE(overlay_close);
        ovl->close_at(fc->handle, fc->layer, fc->lower_index);
    }
    if (fc->modified && !fc->deleted) {
        fc->modified = false;
        notify_mutation(fs, ViewMutationKind::Changed,
                        fc->is_directory ? ViewMutationScope::Subtree : ViewMutationScope::Path,
                        fc->path);
    }

    free_file_context(fc);
}

static NTSTATUS CbRead(FSP_FILE_SYSTEM *fs,
                       PVOID file_context, PVOID buffer, UINT64 offset, ULONG length,
                       PULONG p_bytes_transferred)
{
    OverlayFs *ovl = get_overlay(fs);
    OverlayFileContext *fc = (OverlayFileContext *)file_context;

    if (fc->is_directory) {
        *p_bytes_transferred = 0;
        return STATUS_FILE_IS_A_DIRECTORY;
    }

    NTSTATUS open_st = ensure_handle_open_for_read(ovl, fc);
    if (!NT_SUCCESS(open_st))
        return open_st;

    // Route read through OverlayFs only for sparse COW upper files; call Backend directly otherwise.
    size_t bytes_read = 0;
    int rc = 0;
    if (fc->layer == Layer::Upper && fc->is_sparse_cow) {
        rc = ovl->read(fc->handle, buffer, length, offset, &bytes_read);
        if (rc == ENOTSUP) {
            Backend *bk = ovl->backend_of(fc->layer, fc->lower_index);
            rc = bk ? bk->read(fc->handle, buffer, length, offset, &bytes_read) : EIO;
        }
    } else {
        Backend *bk = ovl->backend_of(fc->layer, fc->lower_index);
        rc = bk ? bk->read(fc->handle, buffer, length, offset, &bytes_read) : EIO;
    }
    if (rc != 0)
        return STATUS_IO_DEVICE_ERROR;  // rc 是 errno，不是 Win32 错误码
    if (bytes_read == 0 && length > 0) {
        *p_bytes_transferred = 0;
        return STATUS_END_OF_FILE;
    }
    *p_bytes_transferred = (ULONG)bytes_read;
    return STATUS_SUCCESS;
}

static NTSTATUS CbWrite(FSP_FILE_SYSTEM *fs,
                        PVOID file_context, PVOID buffer, UINT64 offset, ULONG length,
                        BOOLEAN write_to_end_of_file, BOOLEAN constrained_io,
                        PULONG p_bytes_transferred, FSP_FSCTL_FILE_INFO *file_info)
{
    PROFILE_CREATE(CbWrite);
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    if (fc->is_directory) {
        *p_bytes_transferred = 0;
        return STATUS_FILE_IS_A_DIRECTORY;
    }
    // Ensure file is in upper layer for writing
    if (fc->layer == Layer::Lower) {
        // This shouldn't happen if Open did copy-up, but guard just in case
        return STATUS_ACCESS_DENIED;
    }

    const bool is_sparse_cow = fc->is_sparse_cow;

    if (!upper_is_ntfs(fs) || is_sparse_cow) {
        OverlayFs *ovl = get_overlay(fs);
        FileStat st{};
        if (write_to_end_of_file || constrained_io) {
            if (ovl->upper_backend()->stat(fc->path, &st) != 0)
                return STATUS_UNSUCCESSFUL;
            if (write_to_end_of_file)
                offset = st.file_size;
            if (constrained_io) {
                if (offset >= st.file_size) {
                    *p_bytes_transferred = 0;
                    stat_to_file_info(st, file_info);
                    return STATUS_SUCCESS;
                }
                if (offset + length > st.file_size)
                    length = static_cast<ULONG>(st.file_size - offset);
            }
        }
        size_t bw = 0;
        int rc = ovl->write(fc->handle, buffer, length, offset, &bw);
        if (rc != 0)
            return (rc == ENOSPC) ? STATUS_DISK_FULL : STATUS_ACCESS_DENIED;
        *p_bytes_transferred = static_cast<ULONG>(bw);
        fc->modified = true;
        notify_view(fs, ViewChangeKind::Path, fc->path);
        if (ovl->upper_backend()->stat(fc->path, &st) == 0)
            stat_to_file_info(st, file_info);
        return STATUS_SUCCESS;
    }

    HANDLE h = (HANDLE)fc->handle;

    if (write_to_end_of_file) {
        LARGE_INTEGER file_size;
        if (!GetFileSizeEx(h, &file_size))
            return ntstatus_from_win32(GetLastError());
        offset = (UINT64)file_size.QuadPart;
    }

    if (constrained_io) {
        LARGE_INTEGER file_size;
        if (!GetFileSizeEx(h, &file_size))
            return ntstatus_from_win32(GetLastError());
        if (offset >= (UINT64)file_size.QuadPart) {
            *p_bytes_transferred = 0;
            BY_HANDLE_FILE_INFORMATION bhfi{};
            if (GetFileInformationByHandle(h, &bhfi)) {
                file_info->FileSize = ((UINT64)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
                file_info->AllocationSize = (file_info->FileSize + OVERLAYFS_ALLOCATION_UNIT - 1)
                                            / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;
                file_info->CreationTime = ((PLARGE_INTEGER)&bhfi.ftCreationTime)->QuadPart;
                file_info->LastAccessTime = ((PLARGE_INTEGER)&bhfi.ftLastAccessTime)->QuadPart;
                file_info->LastWriteTime = ((PLARGE_INTEGER)&bhfi.ftLastWriteTime)->QuadPart;
                file_info->ChangeTime = file_info->LastWriteTime;
            }
            return STATUS_SUCCESS;
        }
        if (offset + length > (UINT64)file_size.QuadPart)
            length = (ULONG)((UINT64)file_size.QuadPart - offset);
    }

    OVERLAPPED ov = {0};
    ov.Offset     = (DWORD)(offset & 0xFFFFFFFF);
    ov.OffsetHigh = (DWORD)(offset >> 32);

    {
        PROFILE_CREATE(ntfs_write);
        if (!WriteFile(h, buffer, length, p_bytes_transferred, &ov))
            return ntstatus_from_win32(GetLastError());
    }

    fc->modified = true;
    notify_view(fs, ViewChangeKind::Path, fc->path);

    // Return updated file info
    BY_HANDLE_FILE_INFORMATION bhfi;
    GetFileInformationByHandle(h, &bhfi);
    file_info->FileSize = ((UINT64)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
    file_info->AllocationSize = (file_info->FileSize + OVERLAYFS_ALLOCATION_UNIT - 1)
                                / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;
    file_info->CreationTime = ((PLARGE_INTEGER)&bhfi.ftCreationTime)->QuadPart;
    file_info->LastAccessTime = ((PLARGE_INTEGER)&bhfi.ftLastAccessTime)->QuadPart;
    file_info->LastWriteTime = ((PLARGE_INTEGER)&bhfi.ftLastWriteTime)->QuadPart;
    file_info->ChangeTime = file_info->LastWriteTime;

    return STATUS_SUCCESS;
}

static NTSTATUS CbGetFileInfo(FSP_FILE_SYSTEM *fs,
                              PVOID file_context,
                              FSP_FSCTL_FILE_INFO *file_info);

static NTSTATUS CbFlush(FSP_FILE_SYSTEM *fs,
                        PVOID file_context,
                        FSP_FSCTL_FILE_INFO *file_info)
{
    PROFILE_CREATE(CbFlush);
    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    if (!fc) return STATUS_SUCCESS;

    OverlayFs *ovl = get_overlay(fs);
    if (!fc->handle || fc->layer != Layer::Upper) {
        if (file_info) {
            CbGetFileInfo(fs, file_context, file_info);
        }
        return STATUS_SUCCESS;
    }

    if (!upper_is_ntfs(fs)) {
        int frc = ovl->upper_backend()->flush(fc->handle);
        if (frc != 0 && frc != ENOTSUP)
            return errno_to_ntstatus(frc);
        if (file_info) {
            FileStat st{};
            if (ovl->upper_backend()->stat(fc->path, &st) == 0)
                stat_to_file_info(st, file_info);
        }
        return STATUS_SUCCESS;
    }

    HANDLE h = (HANDLE)fc->handle;
    if (!FlushFileBuffers(h))
        return ntstatus_from_win32(GetLastError());

    if (file_info) {
        BY_HANDLE_FILE_INFORMATION bhfi{};
        if (GetFileInformationByHandle(h, &bhfi)) {
            file_info->FileAttributes = bhfi.dwFileAttributes;
            file_info->FileSize = ((UINT64)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
            file_info->AllocationSize = (file_info->FileSize + OVERLAYFS_ALLOCATION_UNIT - 1)
                                        / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;
            file_info->CreationTime = ((PLARGE_INTEGER)&bhfi.ftCreationTime)->QuadPart;
            file_info->LastAccessTime = ((PLARGE_INTEGER)&bhfi.ftLastAccessTime)->QuadPart;
            file_info->LastWriteTime = ((PLARGE_INTEGER)&bhfi.ftLastWriteTime)->QuadPart;
            file_info->ChangeTime = file_info->LastWriteTime;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS CbGetFileInfo(FSP_FILE_SYSTEM *fs,
                              PVOID file_context,
                              FSP_FSCTL_FILE_INFO *file_info)
{
    OverlayFs *ovl = get_overlay(fs);
    OverlayFileContext *fc = (OverlayFileContext *)file_context;

    PROFILE_CREATE(CbGetFileInfo);
    // 不可变 Lower 句柄零锁快路径
    if (fc && fc->has_cached_stat && fc->layer == Layer::Lower &&
        !fc->modified && !fc->deleted) {
        stat_to_file_info(fc->cached_stat, file_info);
        return STATUS_SUCCESS;
    }

    FileStat st;
    if (fc->layer == Layer::Lower) {
        LookupResult r = cached_lookup_fs(fs, fc->path);
        if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted)
            return STATUS_INVALID_PARAMETER;
        st = r.stat;
        if (!fc->modified && !fc->deleted) {
            fc->cached_stat = st;
            fc->has_cached_stat = true;
        }
    } else {
        if (fc->layer == Layer::Upper && upper_is_ntfs(fs) && fc->handle != nullptr &&
            fill_file_info_from_handle(static_cast<HANDLE>(fc->handle), file_info)) {
            return STATUS_SUCCESS;
        }
        auto *fs_ctx = static_cast<OverlayFsContext *>(fs->UserContext);
        if (fc->layer == Layer::Upper && upper_is_ntfs(fs) && fc->handle == nullptr &&
            fc->is_directory && fs_ctx && !fs_ctx->upper_root.empty() &&
            !fc->path.empty() && fc->path.find(L'/') == std::wstring::npos) {
            const std::wstring full = join_upper_path(fs_ctx->upper_root, fc->path);
            if (full.size() < 240 && fill_upper_dir_info_from_attrs(full, fc->path, file_info)) {
                return STATUS_SUCCESS;
            }
        }
        // Upper 层：每次真实 stat（COW 后可能变化）
        Backend *bk = ovl->backend_of(fc->layer, fc->lower_index);
        if (!bk || bk->stat(fc->path, &st) != 0)
            return STATUS_INVALID_PARAMETER;
    }
    stat_to_file_info(st, file_info);
    return STATUS_SUCCESS;
}

/// Ensure file/directory context resides in Upper with a write-capable handle
/// before metadata or size mutations (mirrors Dokany copy-up semantics).
static NTSTATUS ensure_upper_for_mutation(FSP_FILE_SYSTEM *fs, OverlayFileContext *fc) {
    if (!fc)
        return STATUS_INVALID_HANDLE;
    OverlayFs *ovl = get_overlay(fs);
    if (!ovl)
        return STATUS_UNSUCCESSFUL;
    if (ovl->is_protected_path(fc->path))
        return STATUS_ACCESS_DENIED;

    const bool need_handle = upper_is_ntfs(fs);
    if (fc->layer == Layer::Upper &&
        (!need_handle || (fc->handle != nullptr && fc->opened_for_write))) {
        return STATUS_SUCCESS;
    }

    if (fc->layer == Layer::Lower) {
        fc->path = resolve_exact_existing_case_fs(fs, fc->path, Layer::Lower);
    }

    FileHandle new_h = nullptr;
    Layer out_layer = Layer::NotFound;
    int new_idx = -1;
    int rc = ovl->open_ex(fc->path, true, &new_h, &out_layer, &new_idx);
    if (rc != 0)
        return errno_to_ntstatus(rc);
    if (out_layer != Layer::Upper) {
        ovl->close_at(new_h, out_layer, new_idx);
        return STATUS_ACCESS_DENIED;
    }

    if (fc->handle)
        ovl->close_at(fc->handle, fc->layer, fc->lower_index);
    fc->handle = new_h;
    fc->layer = Layer::Upper;
    fc->lower_index = new_idx;
    fc->opened_for_write = true;
    fc->handle_opened.store(new_h != nullptr, std::memory_order_release);
    fc->has_cached_stat = false;
    invalidate_lower_cache(fs, fc->path, fc->is_directory);
    return STATUS_SUCCESS;
}

static NTSTATUS CbSetBasicInfo(FSP_FILE_SYSTEM *fs,
                               PVOID file_context, UINT32 file_attributes,
                               UINT64 creation_time, UINT64 last_access_time,
                               UINT64 last_write_time, UINT64 change_time,
                               FSP_FSCTL_FILE_INFO *file_info)
{
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    NTSTATUS mut_st = ensure_upper_for_mutation(fs, fc);
    if (!NT_SUCCESS(mut_st))
        return mut_st;

    if (!upper_is_ntfs(fs)) {
        OverlayFs *ovl = get_overlay(fs);
        FileStat st{};
        if (ovl->upper_backend()->stat(fc->path, &st) == 0)
            stat_to_file_info(st, file_info);
        return STATUS_SUCCESS;
    }

    HANDLE h = (HANDLE)fc->handle;

    FILE_BASIC_INFO basic = {0};
    if (file_attributes == INVALID_FILE_ATTRIBUTES)
        file_attributes = 0;
    else if (file_attributes == 0)
        file_attributes = FILE_ATTRIBUTE_NORMAL;

    basic.FileAttributes = file_attributes;
    basic.CreationTime.QuadPart = creation_time;
    basic.LastAccessTime.QuadPart = last_access_time;
    basic.LastWriteTime.QuadPart = last_write_time;

    if (!SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof(basic)))
        return ntstatus_from_win32(GetLastError());

    notify_view(fs, ViewChangeKind::Path, fc->path);

    // Return updated info
    BY_HANDLE_FILE_INFORMATION bhfi;
    GetFileInformationByHandle(h, &bhfi);
    file_info->FileAttributes = bhfi.dwFileAttributes;
    file_info->FileSize = ((UINT64)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
    file_info->AllocationSize = (file_info->FileSize + OVERLAYFS_ALLOCATION_UNIT - 1)
                                / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;
    file_info->CreationTime = ((PLARGE_INTEGER)&bhfi.ftCreationTime)->QuadPart;
    file_info->LastAccessTime = ((PLARGE_INTEGER)&bhfi.ftLastAccessTime)->QuadPart;
    file_info->LastWriteTime = ((PLARGE_INTEGER)&bhfi.ftLastWriteTime)->QuadPart;
    file_info->ChangeTime = file_info->LastWriteTime;

    return STATUS_SUCCESS;
}

static NTSTATUS CbSetFileSize(FSP_FILE_SYSTEM *fs,
                              PVOID file_context, UINT64 new_size,
                              BOOLEAN set_allocation_size,
                              FSP_FSCTL_FILE_INFO *file_info)
{
    PROFILE_CREATE(CbSetFileSize);
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    NTSTATUS mut_st = ensure_upper_for_mutation(fs, fc);
    if (!NT_SUCCESS(mut_st))
        return mut_st;

    if (!upper_is_ntfs(fs)) {
        OverlayFs *ovl = get_overlay(fs);
        bool should_truncate = !set_allocation_size;
        if (set_allocation_size) {
            FileStat cur_st{};
            if (ovl->upper_backend()->stat(fc->path, &cur_st) == 0 && new_size < cur_st.file_size) {
                should_truncate = true;
            }
        }
        if (should_truncate) {
            int trc = ovl->upper_backend()->truncate(fc->path, new_size);
            if (trc != 0 && trc != ENOTSUP)
                return errno_to_ntstatus(trc);
            fc->modified = true;
            notify_view(fs, ViewChangeKind::Path, fc->path);
        }
        FileStat st{};
        if (ovl->upper_backend()->stat(fc->path, &st) == 0)
            stat_to_file_info(st, file_info);
        return STATUS_SUCCESS;
    }

    HANDLE h = (HANDLE)fc->handle;

    if (set_allocation_size) {
        FILE_ALLOCATION_INFO alloc = {0};
        alloc.AllocationSize.QuadPart = new_size;
        if (!SetFileInformationByHandle(h, FileAllocationInfo, &alloc, sizeof(alloc)))
            return ntstatus_from_win32(GetLastError());
    } else {
        FILE_END_OF_FILE_INFO eof = {0};
        eof.EndOfFile.QuadPart = new_size;
        if (!SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof)))
            return ntstatus_from_win32(GetLastError());
    }

    fc->modified = true;
    notify_view(fs, ViewChangeKind::Path, fc->path);

    // Return updated info
    BY_HANDLE_FILE_INFORMATION bhfi;
    GetFileInformationByHandle(h, &bhfi);
    file_info->FileSize = ((UINT64)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
    file_info->AllocationSize = (file_info->FileSize + OVERLAYFS_ALLOCATION_UNIT - 1)
                                / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;

    return STATUS_SUCCESS;
}

static NTSTATUS CbRename(FSP_FILE_SYSTEM *fs,
                         PVOID file_context,
                         PWSTR file_name, PWSTR new_file_name,
                         BOOLEAN replace_if_exists)
{
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    OverlayFs *ovl = get_overlay(fs);
    auto *fs_ctx = (OverlayFsContext *)fs->UserContext;
    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    std::wstring from;
    if (fc && !fc->path.empty()) {
        from = fc->path;
    } else {
        std::wstring raw_from = relative_path(fs, file_name);
        resolve_lookup_fs(fs, raw_from, &from);
    }
    std::wstring to = resolve_parent_case_fs(fs, relative_path(fs, new_file_name));

    if (fs_ctx && fs_ctx->has_case_sensitive_backend &&
        _wcsicmp(from.c_str(), to.c_str()) != 0) {
        std::wstring existing_to;
        LookupResult tr = resolve_lookup_fs(fs, to, &existing_to);
        if ((tr.layer == Layer::Upper || tr.layer == Layer::Lower) &&
            existing_to != to && _wcsicmp(from.c_str(), existing_to.c_str()) != 0) {
            if (!replace_if_exists)
                return STATUS_OBJECT_NAME_COLLISION;
            ovl->delete_path(existing_to);
            invalidate_lower_cache(fs, existing_to, tr.stat.is_directory);
        }
    }

    // Handle rename across layers via overlay
    int rc = ovl->rename(from, to);
    if (rc != 0) {
        if (rc == ENOENT) return STATUS_OBJECT_NAME_NOT_FOUND;
        return STATUS_ACCESS_DENIED;
    }

    // rename 后 from/to 的 Lower 缓存子树失效
    const bool is_dir = (fc && fc->is_directory);
    invalidate_lower_cache(fs, from, is_dir);
    invalidate_lower_cache(fs, to, is_dir);
    if (is_dir) put_dir_case(fs_ctx, to);
    notify_view(fs, ViewChangeKind::Subtree, from);
    notify_view(fs, ViewChangeKind::Subtree, to);
    const auto scope = is_dir ? ViewMutationScope::Subtree : ViewMutationScope::Path;
    if (fc) {
        fc->path = to;
        fc->has_cached_stat = false;
    }
    notify_mutation(fs, ViewMutationKind::Renamed, scope, from, scope, to);

    return STATUS_SUCCESS;
}

static NTSTATUS CbGetSecurity(FSP_FILE_SYSTEM *fs,
                              PVOID file_context,
                              PSECURITY_DESCRIPTOR security_descriptor,
                              SIZE_T *p_security_descriptor_size)
{
    OverlayFileContext *fc = (OverlayFileContext *)file_context;

    if (p_security_descriptor_size) {
        if (fc->layer == Layer::Upper && upper_is_ntfs(fs) && fc->handle != nullptr) {
            // Upper: 返回真实 SD（NtfsBackend 的物理文件）
            HANDLE h = (HANDLE)fc->handle;
            DWORD size_needed = 0;
            DWORD have = (DWORD)*p_security_descriptor_size;
            if (!GetKernelObjectSecurity(h,
                    OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                    security_descriptor, have, &size_needed))
            {
                if (GetLastError() != ERROR_INSUFFICIENT_BUFFER)
                    *p_security_descriptor_size = 0;
            }
            *p_security_descriptor_size = size_needed;
        } else {
            // Lower (DwarfsBackend): 无内核对象，返回缓存的宽松 SD（只读文件也允许
            // 读写访问，写入会由 overlay 层触发 copy-up）
            fill_allow_all_sd(security_descriptor, p_security_descriptor_size);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS CbSetSecurity(FSP_FILE_SYSTEM *fs,
                              PVOID file_context,
                              SECURITY_INFORMATION security_information,
                              PSECURITY_DESCRIPTOR modification_descriptor)
{
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    NTSTATUS mut_st = ensure_upper_for_mutation(fs, fc);
    if (!NT_SUCCESS(mut_st))
        return mut_st;

    if (!upper_is_ntfs(fs))
        return STATUS_SUCCESS;

    HANDLE h = (HANDLE)fc->handle;

    if (!SetKernelObjectSecurity(h, security_information, modification_descriptor))
        return ntstatus_from_win32(GetLastError());

    return STATUS_SUCCESS;
}

static NTSTATUS CbReadDirectory(FSP_FILE_SYSTEM *fs,
                                PVOID file_context0, PWSTR pattern, PWSTR marker,
                                PVOID buffer, ULONG buffer_length,
                                PULONG p_bytes_transferred)
{
    OverlayFileContext *fc = (OverlayFileContext *)file_context0;
    OverlayFs *ovl = get_overlay(fs);

    if (!fc->is_directory) {
        *p_bytes_transferred = 0;
        return STATUS_NOT_A_DIRECTORY;
    }

    trace_directory_callback("readdir-enter", fc->path);

    // 手动分页实现（不使用 WinFsp 目录缓冲辅助）：
    //   marker == NULL/空  → 重建条目缓存（首次调用）
    //   marker 非空        → 从 marker（上次返回的最后一个条目名）之后继续
    if (marker == nullptr || marker[0] == L'\0') {
        std::wstring rel = fc->path;
        fc->readdir_cache.clear();
        int rc = ovl->readdir(rel, &fc->readdir_cache);
        trace_directory_callback("readdir-result", rel, rc,
            static_cast<unsigned long>(rc == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL));
        if (rc != 0)
            return STATUS_UNSUCCESSFUL;
        auto *fs_ctx = (OverlayFsContext *)fs->UserContext;
        if (fs_ctx && fs_ctx->read_only && ovl->lowers().size() == 1) {
            fs_ctx->meta_cache.put_dir_entries(rel, fc->readdir_cache, 0);
        } else if (fs_ctx && !fs_ctx->read_only && !rel.empty() && ovl->upper_backend() &&
                   !ovl->upper_backend()->exists(rel)) {
            const int prefill_li = (ovl->lowers().size() == 1) ? 0 : -1;
            fs_ctx->meta_cache.put_dir_entries(rel, fc->readdir_cache, prefill_li);
        }
        // WinFsp 非根目录必须返回 "." 与 ".." 条目，否则空子目录在 FindFirstFileW("*")
        // 下会收到 STATUS_NO_SUCH_FILE / ERROR_FILE_NOT_FOUND。
        if (!rel.empty()) {
            bool has_dot = false;
            bool has_dotdot = false;
            for (const auto &e : fc->readdir_cache) {
                if (e.name == L".") has_dot = true;
                else if (e.name == L"..") has_dotdot = true;
            }
            if (!has_dot || !has_dotdot) {
                FileStat dir_st{};
                if (fc->has_cached_stat) {
                    dir_st = fc->cached_stat;
                } else {
                    LookupResult lr = cached_lookup_fs(fs, rel);
                    dir_st = lr.stat;
                }
                auto make_dot = [&](const wchar_t *dot_name) {
                    DirEntry de{};
                    de.name = dot_name;
                    de.attributes = dir_st.attributes | FILE_ATTRIBUTE_DIRECTORY;
                    de.file_size = 0;
                    de.creation_time = dir_st.creation_time;
                    de.last_access_time = dir_st.last_access_time;
                    de.last_write_time = dir_st.last_write_time;
                    return de;
                };
                if (!has_dot) fc->readdir_cache.push_back(make_dot(L"."));
                if (!has_dotdot) fc->readdir_cache.push_back(make_dot(L".."));
            }
        }
        // 按名称排序（"."、".." 排在最前，其余大小写不敏感）
        std::sort(fc->readdir_cache.begin(), fc->readdir_cache.end(),
            [](const DirEntry &a, const DirEntry &b) {
                const int ra = (a.name == L".") ? 0 : ((a.name == L"..") ? 1 : 2);
                const int rb = (b.name == L".") ? 0 : ((b.name == L"..") ? 1 : 2);
                if (ra != rb) return ra < rb;
                return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
            });
        fc->readdir_index = 0;
    } else {
        // 在缓存中定位 marker，从其后继续；优先校验游标快路径，再二分定位
        if (fc->readdir_index > 0 && fc->readdir_index <= fc->readdir_cache.size() &&
            _wcsicmp(fc->readdir_cache[fc->readdir_index - 1].name.c_str(), marker) == 0) {
            // fc->readdir_index 已精确指向 marker 下一项
        } else {
            auto it = std::lower_bound(
                fc->readdir_cache.begin(), fc->readdir_cache.end(), marker,
                [](const DirEntry &a, const wchar_t *m) {
                    return _wcsicmp(a.name.c_str(), m) <= 0;
                });
            fc->readdir_index = static_cast<size_t>(it - fc->readdir_cache.begin());
        }
    }

    // Size 只包含结构头和文件名的 UTF-16 字节，不含终止 NUL 或对齐填充。
    // WinFsp 会据此计算 FileNameLength；把填充计入 Size 会暴露 "exclude\0"
    // 这类名称，导致按长度缓存名称的客户端（如 Git core.fscache）查找失败。
    // 缓冲区对齐及容量检查统一交给 WinFsp 的追加函数。
    alignas(8) UINT8 entry_buffer[sizeof(FSP_FSCTL_DIR_INFO)
                                 + FSP_FSCTL_TRANSACT_PATH_SIZEMAX];
    ULONG used = 0;
    while (fc->readdir_index < fc->readdir_cache.size()) {
        const DirEntry &e = fc->readdir_cache[fc->readdir_index];
        ULONG name_len = (ULONG)e.name.size();
        ULONG entry_size = (ULONG)(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf)
                                   + name_len * sizeof(WCHAR));
        if (entry_size > sizeof(entry_buffer))
            return STATUS_NAME_TOO_LONG;
        FSP_FSCTL_DIR_INFO *di = (FSP_FSCTL_DIR_INFO *)entry_buffer;
        memset(di, 0, entry_size);
        di->Size = (UINT16)entry_size;
        di->FileInfo.FileAttributes = e.attributes;
        di->FileInfo.FileSize       = e.file_size;
        di->FileInfo.AllocationSize = (e.file_size + OVERLAYFS_ALLOCATION_UNIT - 1)
                                      / OVERLAYFS_ALLOCATION_UNIT * OVERLAYFS_ALLOCATION_UNIT;
        di->FileInfo.CreationTime   = e.creation_time;
        di->FileInfo.LastAccessTime = e.last_access_time;
        di->FileInfo.LastWriteTime  = e.last_write_time;
        di->FileInfo.ChangeTime     = e.last_write_time;
        // 唯一文件 ID（WinFsp 内核按 IndexNumber 排序/去重，不能全为 0）
        di->FileInfo.IndexNumber    = fc->readdir_index + 1;
        di->FileInfo.HardLinks      = 1;
        memcpy(di->FileNameBuf, e.name.data(), name_len * sizeof(WCHAR));
        if (!FspFileSystemAddDirInfo(di, buffer, buffer_length, &used))
            break;  // 未追加的条目保留，内核用 marker 续读
        fc->readdir_index++;
    }
    *p_bytes_transferred = used;
    if (fc->readdir_index >= fc->readdir_cache.size()) {
        // 所有条目已返回：加终止标记（DirInfo == NULL）
        FspFileSystemAddDirInfo(nullptr, buffer, buffer_length, p_bytes_transferred);
    }
    return STATUS_SUCCESS;
}

static UINT64 fnv1a_path_index(const std::wstring &norm_key) noexcept {
    UINT64 h = 14695981039346656037ULL;
    for (wchar_t ch : norm_key) {
        h ^= static_cast<UINT64>(ch);
        h *= 1099511628211ULL;
    }
    return h | 1ULL;
}

static std::wstring resolve_ntfs_exact_basename(const std::wstring &root,
                                                const std::wstring &rel) {
    if (root.empty() || rel.empty()) return {};
    std::wstring full = root;
    if (full.back() != L'\\' && full.back() != L'/') full.push_back(L'\\');
    full += rel;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(full.c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return {};
    FindClose(h);
    return fd.cFileName;
}

static NTSTATUS CbGetDirInfoByName(FSP_FILE_SYSTEM *fs,
                                   PVOID file_context0,
                                   PWSTR file_name,
                                   FSP_FSCTL_DIR_INFO *dir_info)
{
    PROFILE_CREATE(CbGetDirInfoByName);
    OverlayFileContext *fc = (OverlayFileContext *)file_context0;
    if (!fc || !fc->is_directory)
        return STATUS_NOT_A_DIRECTORY;
    if (!file_name || file_name[0] == L'\0' || !dir_info)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    for (const wchar_t *p = file_name; *p; ++p) {
        if (*p == L'\\' || *p == L'/')
            return STATUS_OBJECT_NAME_INVALID;
    }
    if (wcscmp(file_name, L".") == 0 || wcscmp(file_name, L"..") == 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    std::wstring child_rel = fc->path.empty()
        ? std::wstring(file_name)
        : (fc->path + L"\\" + file_name);

    auto *fs_ctx = fs ? (OverlayFsContext *)fs->UserContext : nullptr;
    if (fs_ctx && fs_ctx->upper_is_slab && !fs_ctx->read_only &&
        child_rel.find(L'/') == std::wstring::npos && !is_reserved_overlay_leaf(child_rel)) {
        Backend *upper = fs_ctx->overlay->upper_backend();
        if (!upper->path_exists(child_rel) && upper_only_miss_after_enoent(fs_ctx, child_rel)) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
    }
    if (fs_ctx && fs_ctx->dynamic_metadata && fs_ctx->upper_is_ntfs && !fs_ctx->read_only &&
        !fs_ctx->upper_root.empty() && child_rel.find(L'/') == std::wstring::npos &&
        !is_reserved_overlay_leaf(child_rel)) {
        const std::wstring full = join_upper_path(fs_ctx->upper_root, child_rel);
        if (full.size() < 240 &&
            GetFileAttributesW(full.c_str()) == INVALID_FILE_ATTRIBUTES &&
            GetLastError() == ERROR_FILE_NOT_FOUND &&
            upper_only_miss_after_enoent(fs_ctx, child_rel)) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
    }

    int cached_li = -1;
    std::wstring canonical_name;
    std::wstring resolved_child;
    bool confirmed_miss = false;
    LookupResult r = resolve_lookup_fs(fs, child_rel, &resolved_child, &cached_li, &canonical_name,
                                       &confirmed_miss);
    if (confirmed_miss) return STATUS_OBJECT_NAME_NOT_FOUND;
    OverlayFs *ovl = fs_ctx ? fs_ctx->overlay.get() : nullptr;
    if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted) {
        if (ovl) {
            if (fs_ctx->read_only && ovl->lowers().size() == 1) {
                if (!fs_ctx->meta_cache.is_dir_indexed_complete(fc->path)) {
                    std::vector<DirEntry> entries;
                    if (ovl->readdir(fc->path, &entries) == 0) {
                        fs_ctx->meta_cache.put_dir_entries(fc->path, entries, 0);
                        r = cached_lookup_fs(fs, child_rel, &cached_li, &canonical_name);
                        if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted) {
                            for (const auto &e : entries) {
                                if (_wcsicmp(e.name.c_str(), file_name) == 0) {
                                    r.layer = Layer::Lower;
                                    r.lower_index = 0;
                                    r.stat.file_size = e.file_size;
                                    r.stat.alloc_size = (e.file_size + 4095ULL) & ~4095ULL;
                                    r.stat.creation_time = e.creation_time;
                                    r.stat.last_access_time = e.last_access_time;
                                    r.stat.last_write_time = e.last_write_time;
                                    r.stat.attributes = e.attributes;
                                    r.stat.is_directory = (e.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                                    canonical_name = e.name;
                                    break;
                                }
                            }
                        }
                    }
                }
            } else {
                // RW or multi-lower fallback when WinFsp passes uppercased FileName
                PROFILE_CREATE(dir_info_scan);
                std::vector<DirEntry> entries;
                if (ovl->readdir(fc->path, &entries) == 0) {
                    PROFILE_ENTRIES(dir_info_scan, entries.size());
                    for (const auto &e : entries) {
                        if (_wcsicmp(e.name.c_str(), file_name) == 0) {
                            r = ovl->lookup(fc->path.empty() ? e.name : (fc->path + L"\\" + e.name));
                            canonical_name = e.name;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    // WinFsp 在 CaseSensitiveSearch=0 卷上会传入全大写 FileName（如 BLD-L3）；
    // 必须还原真实磁盘/后端大小写，避免 CMake/Ninja/Git 等工具看到大写化路径。
    if (canonical_name.empty() && fs_ctx) {
        if (r.layer == Layer::Upper && fs_ctx->upper_is_ntfs && !fs_ctx->upper_root.empty()) {
            canonical_name = resolve_ntfs_exact_basename(fs_ctx->upper_root, child_rel);
        } else if (r.layer == Layer::Upper && fs_ctx->upper_is_slab && ovl) {
            plyfs::slab_backend_exact_path(ovl->upper_backend(), child_rel, nullptr, &canonical_name);
        } else if (r.layer == Layer::Upper && !fs_ctx->upper_is_ntfs && ovl) {
            std::vector<DirEntry> entries;
            if (ovl->readdir(fc->path, &entries) == 0) {
                for (const auto &e : entries) {
                    if (_wcsicmp(e.name.c_str(), file_name) == 0) {
                        canonical_name = e.name;
                        break;
                    }
                }
            }
        } else if (r.layer == Layer::Lower) {
            const int li = cached_li >= 0 ? cached_li : r.lower_index;
            if (li >= 0 && static_cast<size_t>(li) < fs_ctx->lower_ntfs_roots.size() &&
                !fs_ctx->lower_ntfs_roots[static_cast<size_t>(li)].empty()) {
                canonical_name = resolve_ntfs_exact_basename(
                    fs_ctx->lower_ntfs_roots[static_cast<size_t>(li)], child_rel);
            } else if (ovl) {
                std::vector<DirEntry> entries;
                if (ovl->readdir(fc->path, &entries) == 0) {
                    for (const auto &e : entries) {
                        if (_wcsicmp(e.name.c_str(), file_name) == 0) {
                            canonical_name = e.name;
                            break;
                        }
                    }
                }
            }
        }
    }

    const std::wstring &out_name = canonical_name.empty()
        ? std::wstring(file_name)
        : canonical_name;
    const ULONG name_bytes = static_cast<ULONG>(out_name.size() * sizeof(WCHAR));
    if (name_bytes > FSP_FSCTL_TRANSACT_PATH_SIZEMAX)
        return STATUS_NAME_TOO_LONG;

    memset(&dir_info->FileInfo, 0, sizeof(dir_info->FileInfo));
    stat_to_file_info(r.stat, &dir_info->FileInfo);
    if (dir_info->FileInfo.IndexNumber == 0) {
        dir_info->FileInfo.IndexNumber =
            fnv1a_path_index(OverlayMetaCache::normalize_key(child_rel));
    }
    dir_info->FileInfo.HardLinks = 1;
    dir_info->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) + name_bytes);
    memcpy(dir_info->FileNameBuf, out_name.data(), name_bytes);
    return STATUS_SUCCESS;
}

static NTSTATUS CbSetDelete(FSP_FILE_SYSTEM *fs,
                            PVOID file_context, PWSTR file_name,
                            BOOLEAN delete_file)
{
    if (is_readonly(fs))
        return STATUS_MEDIA_WRITE_PROTECTED;

    OverlayFileContext *fc = (OverlayFileContext *)file_context;
    fc->delete_on_cleanup = delete_file;

    if (delete_file) {
        // Mark: actual deletion happens in Cleanup
        // But we need to check if deletion is allowed
        OverlayFs *ovl = get_overlay(fs);
        std::wstring rel = fc->path;

        // 删除后文件隐藏（whiteout），Lower 缓存条目失效
        invalidate_lower_cache(fs, rel, fc->is_directory);

        LookupResult r = ovl->lookup(rel);
        if (r.layer == Layer::NotFound || r.layer == Layer::Whiteouted)
            return STATUS_OBJECT_NAME_NOT_FOUND;

        // If it's a directory, check if empty (in the union view)
        if (r.stat.is_directory) {
            std::vector<DirEntry> entries;
            ovl->readdir(rel, &entries);
            if (!entries.empty())
                return STATUS_DIRECTORY_NOT_EMPTY;
        }
    }

    return STATUS_SUCCESS;
}

/* ================================================================ */
/*  FSP_FILE_SYSTEM_INTERFACE table                                 */
/* ================================================================ */

static FSP_FILE_SYSTEM_INTERFACE OverlayFsInterface = {
    .GetVolumeInfo        = CbGetVolumeInfo,
    .SetVolumeLabel       = CbSetVolumeLabel,
    .GetSecurityByName    = CbGetSecurityByName,
    .Create               = CbCreate,
    .Open                 = CbOpen,
    .Overwrite            = CbOverwrite,
    .Cleanup              = CbCleanup,
    .Close                = CbClose,
    .Read                 = CbRead,
    .Write                = CbWrite,
    .Flush                = CbFlush,
    .GetFileInfo          = CbGetFileInfo,
    .SetBasicInfo         = CbSetBasicInfo,
    .SetFileSize          = CbSetFileSize,
    .Rename               = CbRename,
    .GetSecurity          = CbGetSecurity,
    .SetSecurity          = CbSetSecurity,
    .ReadDirectory        = CbReadDirectory,
    .GetDirInfoByName     = CbGetDirInfoByName,
    .SetDelete            = CbSetDelete,
};

/* ================================================================ */
/*  OverlayFsCreate / Delete                                        */
/* ================================================================ */

/* ----------------------------------------------------------------
 * WinFsp 目录挂载点准备
 *
 * WinFsp 的目录挂载点不是"打开已存在目录再设重解析点"，而是走
 * FspCreateDirectoryFileW(..., FILE_CREATE, ... | FILE_DELETE_ON_CLOSE)：
 *   - 路径必须**不存在**，否则 NtCreateFile 返回 STATUS_OBJECT_NAME_COLLISION
 *     (0xC0000035)。实测官方 memfs -m <已存在目录> 也是同一错误；
 *   - 卸载（含进程退出）时目录随句柄关闭被删除。
 * 因此挂载前只把已核对的空目录移除；现存重解析点、非空目录和普通文件
 * 明确拒绝。产品层按自己的生命周期合同处理残留，不由前端猜测联接归属；
 * 卸载后由 WinFspFrontend 补建空目录，产品层 ensure_mount_point_dir 兜底。
 * ---------------------------------------------------------------- */
static std::wstring trim_trailing_backslash(const std::wstring &in) {
    std::wstring s = in;
    while (s.size() > 3 && s.back() == L'\\')
        s.pop_back();
    return s;
}

static bool directory_is_empty(const std::wstring &path) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    bool empty = true;
    do {
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
            empty = false;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return empty;
}

static NTSTATUS prepare_directory_mount_point(const std::wstring &mp_in,
                                              std::string *err_msg) {
    const std::wstring mp = trim_trailing_backslash(mp_in);
    DWORD attrs = GetFileAttributesW(mp.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            return STATUS_SUCCESS;   // WinFsp 会自建联接目录
        if (err_msg) *err_msg = "挂载点不可访问（err=" + std::to_string(e) + "）";
        return ntstatus_from_win32(e);
    }

    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        if (err_msg) *err_msg = "挂载点是重解析点，拒绝自动替换";
        return STATUS_REPARSE_POINT_NOT_RESOLVED;
    }

    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        if (err_msg) *err_msg = "挂载点已存在且不是目录";
        return STATUS_NOT_A_DIRECTORY;
    }

    if (!directory_is_empty(mp)) {
        if (err_msg) *err_msg =
            "WinFsp 目录挂载点要求空目录：WinFsp 用 FILE_CREATE 自建联接、"
            "卸载时删除，已存在的目录一律失败（0xC0000035）。"
            "请先清空该目录（overlay 前端应挂到空目录）";
        return STATUS_DIRECTORY_NOT_EMPTY;
    }

    if (!RemoveDirectoryW(mp.c_str())) {
        DWORD e = GetLastError();
        if (err_msg) *err_msg = "移除空挂载点目录失败（err=" +
                                std::to_string(e) + "）";
        return ntstatus_from_win32(e);
    }
    return STATUS_SUCCESS;
}

NTSTATUS OverlayFsCreate(
    const std::wstring &upper_path,
    const std::vector<std::wstring> &lower_paths,
    const std::wstring &mount_point,
    const std::wstring &volume_prefix,
    FSP_FILE_SYSTEM **out_filesystem)
{
    return OverlayFsCreateWithUpperBackend(
        upper_path, "ntfs", lower_paths, mount_point, volume_prefix, out_filesystem);
}

NTSTATUS OverlayFsCreateWithUpperBackend(
    const std::wstring &upper_path,
    const std::string &upper_backend_name,
    const std::vector<std::wstring> &lower_paths,
    const std::wstring &mount_point,
    const std::wstring &volume_prefix,
    FSP_FILE_SYSTEM **out_filesystem,
    bool read_only,
    const FrontendConfig *overlay_config)
{
    *out_filesystem = nullptr;

    const std::string effective_upper =
        upper_backend_name.empty() ? std::string("ntfs") : upper_backend_name;

    if (read_only) {
        if (lower_paths.empty()) {
            return STATUS_INVALID_PARAMETER;
        }
    } else if (effective_upper == "ntfs") {
        // Validate upper directory
        HANDLE hUpper = CreateFileW(upper_path.c_str(), FILE_READ_ATTRIBUTES, 0, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (hUpper == INVALID_HANDLE_VALUE) {
            return ntstatus_from_win32(GetLastError());
        }
        CloseHandle(hUpper);
    } else {
        BackendDescriptor upper_desc;
        if (!vfsbridge_find_backend_desc(effective_upper, &upper_desc) ||
            !upper_desc.creator) {
            return STATUS_DLL_NOT_FOUND;
        }
        if ((upper_desc.capabilities & BACKEND_CAP_WRITABLE) == 0) {
            return STATUS_MEDIA_WRITE_PROTECTED;
        }
    }

    // 统一探测并验证 lower source。后续创建阶段复用同一份 plan，避免
    // 验证和实际创建分别判断后缀而产生分歧。
    const std::string forced_lower_bk =
        overlay_config ? overlay_config->lower_backend_name : std::string{};
    std::vector<BackendPlan> lower_plans;
    lower_plans.reserve(lower_paths.size());
    for (const auto &lower_path : lower_paths) {
        BackendPlan plan;
        if (!forced_lower_bk.empty()) {
            plan.backend_name = forced_lower_bk;
            plan.effective_source_path = lower_path;
        } else {
            std::string probe_error;
            if (!vfsbridge_resolve_backend(lower_path, &plan, &probe_error)) {
                return STATUS_INVALID_PARAMETER;
            }
        }
        lower_plans.push_back(plan);
    }


    // Create backends（通过 vfsbridge 注册表，许可证隔离）
    //   只读模式：零盘写入空 upper（不触碰宿主磁盘）
    //   Ntfs: 由 unionfs-win.dll 内置注册（MIT）
    //   Dwarfs: 由 dwarfs-backend.dll 插件注册（GPL）
    std::unique_ptr<Backend> upper;
    if (read_only) {
        upper = std::make_unique<plyfs::frontends::NullReadOnlyUpperBackend>();
    } else {
        upper = vfsbridge_create_backend_by_name(effective_upper, upper_path);
        if (!upper)
            return effective_upper == "ntfs" ? STATUS_DLL_NOT_FOUND : STATUS_INVALID_PARAMETER;
    }

    // 逐层创建 lower backend（从底到顶）
    const BackendCacheHints cache_hints = load_overlay_backend_cache_hints();

    std::vector<std::unique_ptr<Backend>> lowers;
    std::vector<std::wstring> lower_ntfs_roots;
    lower_ntfs_roots.reserve(lower_paths.size());
    bool dynamic_lower = false;
    for (size_t i = 0; i < lower_paths.size(); ++i) {
        const auto &lower_path = lower_paths[i];
        const BackendPlan &plan = lower_plans[i];
        const std::string &bk_name = !plan.backend_name.empty()
            ? plan.backend_name
            : std::string(vfsbridge_backend_type_name(plan.backend));
        const std::wstring &effective_lp =
            !plan.effective_source_path.empty() ? plan.effective_source_path : lower_path;
        BackendDescriptor desc;
        if (!vfsbridge_find_backend_desc(bk_name, &desc) || !desc.creator) {
            return STATUS_DLL_NOT_FOUND;
        }
        dynamic_lower |= (desc.capabilities & BACKEND_CAP_DYNAMIC_METADATA) != 0;
        auto lower = vfsbridge_create_backend_by_name(bk_name, effective_lp);
        if (!lower)
            return STATUS_INVALID_PARAMETER;
        lower->configure_cache(cache_hints);
        lowers.push_back(std::move(lower));
        lower_ntfs_roots.push_back(bk_name == "ntfs" ? effective_lp : std::wstring());
    }

    // Create overlay
    std::unique_ptr<OverlayFs> overlay = overlay_config
        ? create_filtered_overlay(std::move(upper), std::move(lowers), *overlay_config, cache_hints)
        : std::make_unique<OverlayFs>(std::move(upper), std::move(lowers));
    if (!overlay) return STATUS_INVALID_PARAMETER;

    trace_directory_callback("diagnostics-enabled", L"");


    // Setup volume params
    FILETIME creation_time;
    GetSystemTimeAsFileTime(&creation_time);

    FSP_FSCTL_VOLUME_PARAMS vp = {0};
    vp.SectorSize               = OVERLAYFS_ALLOCATION_UNIT;
    vp.SectorsPerAllocationUnit = 1;
    vp.VolumeCreationTime       = ((PLARGE_INTEGER)&creation_time)->QuadPart;
    vp.VolumeSerialNumber       = 0;
    // HEAD can move outside this mount. Use the backend's versioned metadata
    // rather than retaining a path-only result in the driver or the frontend.
    const bool is_slab_upper = !read_only && (effective_upper == "slab");
    const UINT32 default_meta_timeout_ms = dynamic_lower ? 0 : static_cast<UINT32>(read_overlay_env_u64(
        L"PLYFS_WINFSP_META_TIMEOUT_MS", read_only ? 30000ULL : 1000ULL, 3600000ULL));
    const UINT32 meta_timeout_ms = is_slab_upper
        ? static_cast<UINT32>(read_overlay_env_u64(
              L"PLYFS_WINFSP_SLAB_META_TIMEOUT_MS", default_meta_timeout_ms, 3600000ULL))
        : default_meta_timeout_ms;
    vp.FileInfoTimeout          = meta_timeout_ms;
    vp.DirInfoTimeout           = meta_timeout_ms;   // 目录与元数据内核缓存（只读卷默认 30s，读写卷默认 1s）
    vp.CaseSensitiveSearch      = 0;
    vp.CasePreservedNames       = 1;
    vp.UnicodeOnDisk            = 1;
    vp.PersistentAcls           = 0;
    vp.PostCleanupWhenModifiedOnly = 1;
    vp.PostDispositionWhenNecessaryOnly = is_slab_upper ? 1 : 0;
    vp.PassQueryDirectoryPattern  = 0;    // 通配符枚举返回全量条目；单文件名查询走 GetDirInfoByName O(1)
    vp.PassQueryDirectoryFileName = 1;
    vp.FlushAndPurgeOnCleanup   = (read_only || is_slab_upper) ? 0 : 1;
    vp.UmFileContextIsUserContext2 = 1;
    vp.ReadOnlyVolume           = read_only ? 1 : 0;

    if (!volume_prefix.empty())
        wcscpy_s(vp.Prefix, sizeof(vp.Prefix) / sizeof(WCHAR), volume_prefix.c_str());

    // 报告 NTFS 以保持与 Windows 工具链（git、MSVC、编辑器等）的兼容性
    wcscpy_s(vp.FileSystemName, sizeof(vp.FileSystemName) / sizeof(WCHAR), L"NTFS");

    // Create FSP file system
    FSP_FILE_SYSTEM *fs = nullptr;
    NTSTATUS result = FspFileSystemCreate(
        const_cast<PWSTR>(vp.Prefix[0] ? L"" FSP_FSCTL_NET_DEVICE_NAME : L"" FSP_FSCTL_DISK_DEVICE_NAME),
        &vp, &OverlayFsInterface, &fs);
    if (!NT_SUCCESS(result)) {
        fprintf(stderr, "FspFileSystemCreate failed: 0x%08x\n", result);
        return result;
    }

    // Set user context
    OverlayFsContext *ctx = new OverlayFsContext(dynamic_lower);
    ctx->overlay = std::move(overlay);
    ctx->view_source = std::make_shared<OverlayViewSource>(ctx->overlay.get());
    ctx->volume_prefix = volume_prefix;
    ctx->upper_is_ntfs = !read_only && (effective_upper == "ntfs");
    ctx->upper_is_slab = !read_only && (effective_upper == "slab");
    if (ctx->upper_is_ntfs || ctx->upper_is_slab) {
        ctx->upper_root = upper_path;
        // Keep relative, UNC, extended and mapped paths on the volume-root path.
        const auto base = ctx->overlay->upper_backend()->base_path();
        ctx->query_upper_space = base.size() >= 3 && base.size() < MAX_PATH &&
            base[1] == L':' && (base[2] == L'\\' || base[2] == L'/') &&
            GetDriveTypeW(base.substr(0, 3).c_str()) == DRIVE_FIXED;
        if (ctx->upper_is_ntfs) {
            HANDLE h_root = CreateFileW(upper_path.c_str(), FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h_root != INVALID_HANDLE_VALUE) {
                BY_HANDLE_FILE_INFORMATION bhfi{};
                std::wstring vol_name;
                if (GetFileInformationByHandle(h_root, &bhfi) &&
                    query_handle_file_name(h_root, &vol_name)) {
                    ctx->upper_root_volume_serial = bhfi.dwVolumeSerialNumber;
                    ctx->upper_root_file_name = std::move(vol_name);
                }
                CloseHandle(h_root);
            }
        }
    }
    ctx->lower_ntfs_roots = std::move(lower_ntfs_roots);
    ctx->read_only = read_only;
    bool any_non_ntfs_lower = false;
    for (const auto &lr : ctx->lower_ntfs_roots) {
        if (lr.empty()) {
            any_non_ntfs_lower = true;
            break;
        }
    }
    ctx->has_case_sensitive_backend =
        (!read_only && !ctx->upper_is_ntfs && !ctx->upper_is_slab) || any_non_ntfs_lower;
    fs->UserContext = ctx;
#ifdef FASTFS_WINFSP_CREATE_DIAGNOSTICS
    create_profile::install(fs, ctx);
#endif

    // Set mount point
    // 盘符挂载点（"X:" / "X:\"）与目录挂载点（"X:\path"）的判定：
    // 旧实现用 mp[1]==':' 判断，会把所有绝对路径当成盘符 → 跳过目录准备，
    // 于是 WinFsp 的 FILE_CREATE 撞上已存在目录（0xC0000035）。
    auto is_drive_point = [](const std::wstring &p) {
        return (p.size() == 2 && p[1] == L':') ||
               (p.size() == 3 && p[1] == L':' && p[2] == L'\\');
    };
    std::wstring mp = mount_point;
    const bool dir_mount = !is_drive_point(mp);
    if (dir_mount) {
        // 目录挂载点必须"不存在"（WinFsp 用 FILE_CREATE 自建联接）
        std::string perr;
        NTSTATUS pr = prepare_directory_mount_point(mp, &perr);
        if (!NT_SUCCESS(pr)) {
            if (!perr.empty())
                fprintf(stderr, "[winfsp] 挂载点准备失败: %s\n", perr.c_str());
            OverlayFsDelete(fs);
            return pr;
        }
    }
    result = FspFileSystemSetMountPoint(fs, const_cast<PWSTR>(mp.c_str()));
    if (!NT_SUCCESS(result)) {
        fprintf(stderr, "FspFileSystemSetMountPoint failed: 0x%08x\n", result);
        OverlayFsDelete(fs);
        return result;
    }

    FspFileSystemSetDebugLog(fs, 0);

    *out_filesystem = fs;
    return STATUS_SUCCESS;
}

void OverlayFsDelete(FSP_FILE_SYSTEM *filesystem) {
    if (!filesystem) return;

    OverlayFsContext *ctx = (OverlayFsContext *)filesystem->UserContext;
    if (ctx) {
#ifdef FASTFS_WINFSP_CREATE_DIAGNOSTICS
        create_profile::dump();
        create_profile::dump_timeline();
#endif
        ctx->meta_cache.clear();
        {
            std::lock_guard<std::mutex> lk(ctx->dir_case_mu);
            ctx->dir_case_cache.clear();
        }
        if (ctx->view_source)
            ctx->view_source->detach();
        ctx->view_source.reset();
        ctx->mutation_dispatcher.reset();
        delete ctx;
        filesystem->UserContext = nullptr;
    }

    FspFileSystemDelete(filesystem);
}

OverlayFs *OverlayFsGet(FSP_FILE_SYSTEM *filesystem) {
    if (!filesystem || !filesystem->UserContext)
        return nullptr;
    auto *ctx = (OverlayFsContext *)filesystem->UserContext;
    return ctx->overlay.get();
}

std::shared_ptr<OverlayViewSource> OverlayFsViewSourceGet(
    FSP_FILE_SYSTEM *filesystem) {
    if (!filesystem || !filesystem->UserContext)
        return nullptr;
    auto *ctx = (OverlayFsContext *)filesystem->UserContext;
    return ctx->view_source;
}

void OverlayFsNotifyChange(FSP_FILE_SYSTEM *filesystem,
                           const ViewChange &change) {
    if (!filesystem || !filesystem->UserContext)
        return;
    auto *ctx = (OverlayFsContext *)filesystem->UserContext;
    if (ctx->view_source)
        ctx->view_source->notify_change(change);
}

void OverlayFsSetMutationDispatcher(
    FSP_FILE_SYSTEM *filesystem,
    std::shared_ptr<ViewMutationDispatcher> dispatcher) {
    if (!filesystem || !filesystem->UserContext)
        return;
    auto *ctx = (OverlayFsContext *)filesystem->UserContext;
    ctx->mutation_dispatcher = std::move(dispatcher);
}

void OverlayFsTrimIdleCaches(FSP_FILE_SYSTEM *filesystem, uint64_t idle_sec) {
    if (!filesystem || !filesystem->UserContext)
        return;
    auto *ctx = (OverlayFsContext *)filesystem->UserContext;
    ctx->meta_cache.trim_idle_ms(idle_sec * 1000ULL);
    {
        std::lock_guard<std::mutex> lk(ctx->dir_case_mu);
        ctx->dir_case_cache.trim_idle_ms(idle_sec * 1000ULL);
    }
    if (ctx->overlay) {
        for (const auto &lower : ctx->overlay->lowers()) {
            if (lower) lower->trim_idle_caches(idle_sec);
        }
        if (auto *upper = ctx->overlay->upper_backend()) {
            upper->trim_idle_caches(idle_sec);
        }
    }
}
