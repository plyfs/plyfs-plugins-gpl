#include "dwarfs_backend.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <mutex>

/* ----------------------------------------------------------------- */
/*  Path helper: convert Windows backslashes to forward slashes      */
/* ----------------------------------------------------------------- */

/// 将 Overlay 相对路径（反斜杠分隔）转换为 dwarfs 内部 POSIX 路径：
///   1. 去掉前导反斜杠
///   2. 反斜杠 → 正斜杠
///   3. 确保以 '/' 开头（dwarfs 内部 inode 表使用 / 开头的绝对路径）
static bool to_dwarfs_path(const std::wstring &path, std::string *out) {
    if (!out) return false;
    std::wstring norm = path;
    for (auto &ch : norm) {
        if (ch == L'/') ch = L'\\';
    }
    while (!norm.empty() && norm.front() == L'\\') {
        norm.erase(norm.begin());
    }
    while (!norm.empty() && norm.back() == L'\\') {
        norm.pop_back();
    }
    if (norm.empty()) {
        *out = "/";
        return true;
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, norm.data(), static_cast<int>(norm.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    std::string utf8(static_cast<size_t>(needed) + 1, '\0');
    utf8[0] = '/';
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, norm.data(), static_cast<int>(norm.size()),
        utf8.data() + 1, needed, nullptr, nullptr);
    if (written != needed) return false;
    for (size_t i = 1; i < utf8.size(); ++i) {
        if (utf8[i] == '\\') utf8[i] = '/';
    }
    *out = std::move(utf8);
    return true;
}

static bool utf8_to_wstring_checked(const char *src, std::wstring *out) {
    if (!src || !out) return false;
    const size_t slen = std::strlen(src);
    if (slen == 0) {
        out->clear();
        return true;
    }
    const int wlen = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(slen), nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring ws(static_cast<size_t>(wlen), L'\0');
    const int converted = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(slen), ws.data(), wlen);
    if (converted != wlen) return false;
    *out = std::move(ws);
    return true;
}

/// 将 unix 秒级 mtime 转换为 FILETIME（1601-01-01 epoch, 100-ns 单位）。
/// mtime <= 0 视为未知，返回 0。
static uint64_t mtime_to_filetime(int64_t mtime) {
    if (mtime <= 0) return 0;
    return (uint64_t)((mtime + 11644473600LL) * 10000000LL);
}

/* ----------------------------------------------------------------- */
/*  大小写不敏感查找                                                   */
/* ----------------------------------------------------------------- */

std::wstring DwarfsBackend::to_lower(const std::wstring &s) {
    std::wstring r = s;
    for (auto &c : r) c = towlower(c);
    return r;
}

uint64_t DwarfsBackend::now_ms() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

static bool read_backend_env_u64(const wchar_t *name, uint64_t *out) {
    wchar_t buf[64]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return false;
    uint64_t val = 0;
    bool has_digit = false;
    for (DWORD i = 0; i < n; ++i) {
        const wchar_t ch = buf[i];
        if (ch == L' ' || ch == L'\t') continue;
        if (ch < L'0' || ch > L'9') return false;
        has_digit = true;
        const uint64_t d = static_cast<uint64_t>(ch - L'0');
        if (val > (UINT64_MAX - d) / 10ULL) return false;
        val = val * 10ULL + d;
    }
    if (!has_digit) return false;
    *out = val;
    return true;
}

void DwarfsBackend::apply_env_cache_limits() {
    uint64_t val = 0;
    if (read_backend_env_u64(L"PLYFS_DIR_CACHE_MAX_ENTRIES", &val)) {
        dir_max_entries_ = static_cast<size_t>(std::clamp<uint64_t>(val, 1024ULL, 2000000ULL));
    }
    if (read_backend_env_u64(L"PLYFS_NEG_CACHE_MAX_ENTRIES", &val)) {
        neg_max_entries_ = static_cast<size_t>(std::clamp<uint64_t>(val, 256ULL, 500000ULL));
    }
    if (read_backend_env_u64(L"PLYFS_CACHE_IDLE_TTL_SEC", &val)) {
        const uint64_t clamped = std::min<uint64_t>(val, 86400ULL);
        neg_ttl_ms_ = (clamped == 0) ? 0 : std::min<uint64_t>(clamped, 60ULL) * 1000ULL;
    }
    if (read_backend_env_u64(L"PLYFS_DWARFS_DATA_CACHE_MB", &val)) {
        has_env_data_cache_override_ = true;
        const size_t mb = static_cast<size_t>(std::min<uint64_t>(val, 2048ULL));
        cache_.set_data_max_bytes(mb * 1024ULL * 1024ULL);
    } else if (!section_mode_ &&
               read_backend_env_u64(L"PLYFS_DWARFS_WINFSP_DATA_CACHE_MB", &val)) {
        const size_t mb = static_cast<size_t>(std::min<uint64_t>(val, 2048ULL));
        cache_.set_data_max_bytes(mb * 1024ULL * 1024ULL);
    }
    if (read_backend_env_u64(L"PLYFS_DWARFS_SMALL_FILE_MAX_KB", &val)) {
        const size_t kb = static_cast<size_t>(std::min<uint64_t>(val, 32768ULL));
        cache_.set_data_max_per_file(kb * 1024ULL);
    }
}

void DwarfsBackend::configure_cache(const BackendCacheHints &hints) {
    if (hints.has_idle_ttl_sec) {
        std::lock_guard<std::mutex> lk(cache_mutex_);
        neg_ttl_ms_ = (hints.idle_ttl_sec == 0)
            ? 0
            : std::min<uint64_t>(hints.idle_ttl_sec, 60ULL) * 1000ULL;
    }
    if (section_mode_ && hints.prefer_zero_data_cache) {
        cache_.set_data_max_bytes(0);
        return;
    }
    // 显式 PLYFS_DWARFS_DATA_CACHE_MB 环境变量优先于前端默认提示
    if (has_env_data_cache_override_) return;
    if (hints.prefer_zero_data_cache) {
        cache_.set_data_max_bytes(0);
    } else if (hints.has_data_cache_mb) {
        const size_t mb = std::min<size_t>(hints.data_cache_mb, 2048ULL);
        cache_.set_data_max_bytes(mb * 1024ULL * 1024ULL);
    }
}

void DwarfsBackend::set_metadata_cache_limits(size_t dir_max_entries, size_t neg_max_entries) {
    std::lock_guard<std::mutex> lk(cache_mutex_);
    dir_max_entries_ = dir_max_entries;
    neg_max_entries_ = neg_max_entries;
    while (dir_total_entries_ > dir_max_entries_ && dir_lru_.size() > 1) {
        const std::wstring victim = dir_lru_.back();
        dir_lru_.pop_back();
        auto vit = dir_cache_.find(victim);
        if (vit != dir_cache_.end()) {
            const size_t sz = vit->second.children.size();
            dir_total_entries_ = (dir_total_entries_ >= sz) ? (dir_total_entries_ - sz) : 0;
            dir_cache_.erase(vit);
        }
    }
    if (dir_max_entries_ == 0) {
        dir_cache_.clear();
        dir_lru_.clear();
        dir_total_entries_ = 0;
    }
    while (neg_cache_.size() > neg_max_entries_ && !neg_lru_.empty()) {
        const std::wstring victim = neg_lru_.back();
        neg_lru_.pop_back();
        neg_cache_.erase(victim);
    }
}

void DwarfsBackend::trim_idle_caches(uint64_t idle_sec) {
    const uint64_t idle_ms = idle_sec * 1000ULL;
    cache_.trim_idle(idle_ms);
    if (fp_trim_idle && fs_) {
        fp_trim_idle(fs_, idle_sec);
    }

    const uint64_t now = now_ms();
    std::lock_guard<std::mutex> lk(cache_mutex_);
    if (idle_ms == 0) {
        dir_cache_.clear();
        dir_lru_.clear();
        dir_total_entries_ = 0;
        neg_cache_.clear();
        neg_lru_.clear();
        return;
    }
    while (!dir_lru_.empty()) {
        const std::wstring &victim = dir_lru_.back();
        auto it = dir_cache_.find(victim);
        if (it == dir_cache_.end()) {
            dir_lru_.pop_back();
            continue;
        }
        if (now >= it->second.last_access_ms && (now - it->second.last_access_ms) >= idle_ms) {
            const size_t sz = it->second.children.size();
            dir_total_entries_ = (dir_total_entries_ >= sz) ? (dir_total_entries_ - sz) : 0;
            dir_cache_.erase(it);
            dir_lru_.pop_back();
        } else {
            break;
        }
    }
    const uint64_t neg_cutoff = (neg_ttl_ms_ > 0) ? std::min<uint64_t>(idle_ms, neg_ttl_ms_) : idle_ms;
    while (!neg_lru_.empty()) {
        const std::wstring &victim = neg_lru_.back();
        auto it = neg_cache_.find(victim);
        if (it == neg_cache_.end()) {
            neg_lru_.pop_back();
            continue;
        }
        if (now >= it->second.last_access_ms && (now - it->second.last_access_ms) >= neg_cutoff) {
            neg_cache_.erase(it);
            neg_lru_.pop_back();
        } else {
            break;
        }
    }
}

DwarfsBackend::BackendCacheStats DwarfsBackend::cache_stats() const {
    BackendCacheStats s;
    {
        std::lock_guard<std::mutex> lk(cache_mutex_);
        s.dir_cache_dirs = dir_cache_.size();
        s.dir_cache_entries = dir_total_entries_;
        s.dir_cache_max_entries = dir_max_entries_;
        s.neg_cache_entries = neg_cache_.size();
        s.neg_cache_max_entries = neg_max_entries_;
    }
    s.dwarfs_cache = cache_.stats();
    return s;
}

/// 枚举 parent 目录（空串 = 根），填充紧凑有界 dir_cache_；
/// 返回 name（大小写不敏感）在目录中的实际大小写，不存在返回空串。
std::wstring DwarfsBackend::find_child_case(const std::wstring &parent,
                                            const std::wstring &name) {
    const std::wstring pkey = to_lower(parent);
    const std::wstring nkey = to_lower(name);
    const uint64_t now = now_ms();

    auto lookup_sorted = [](const std::vector<std::pair<std::wstring, std::wstring>> &vec,
                            const std::wstring &key) -> std::wstring {
        auto it = std::lower_bound(
            vec.begin(), vec.end(), key,
            [](const std::pair<std::wstring, std::wstring> &elem, const std::wstring &k) {
                return elem.first < k;
            });
        if (it != vec.end() && it->first == key) {
            return it->second;
        }
        return L"";
    };

    {
        std::lock_guard<std::mutex> lk(cache_mutex_);
        auto it = dir_cache_.find(pkey);
        if (it != dir_cache_.end()) {
            it->second.last_access_ms = now;
            dir_lru_.splice(dir_lru_.begin(), dir_lru_, it->second.lru_it);
            return lookup_sorted(it->second.children, nkey);
        }
    }

    // 缓存未命中：锁外枚举整个目录并构造紧凑有序表
    std::string utf8;
    if (!to_dwarfs_path(parent, &utf8)) return L"";
    auto *dir = fp_opendir(fs_, utf8.c_str());
    if (!dir) return L"";

    std::vector<std::pair<std::wstring, std::wstring>> entries;
    dwarfs_dirent_t entry;
    int rrc = 0;
    while ((rrc = fp_readdir(dir, &entry)) > 0) {
        std::wstring wname;
        if (!utf8_to_wstring_checked(entry.name, &wname)) continue;
        std::wstring low = to_lower(wname);
        entries.emplace_back(std::move(low), std::move(wname));
    }
    fp_closedir(dir);
    if (rrc < 0) return L"";

    std::sort(entries.begin(), entries.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    entries.shrink_to_fit();
    const std::wstring match = lookup_sorted(entries, nkey);

    {
        std::lock_guard<std::mutex> lk(cache_mutex_);
        if (dir_max_entries_ > 0) {
            auto existing = dir_cache_.find(pkey);
            if (existing != dir_cache_.end()) {
                const size_t old_sz = existing->second.children.size();
                dir_total_entries_ = (dir_total_entries_ >= old_sz) ? (dir_total_entries_ - old_sz) : 0;
                dir_total_entries_ += entries.size();
                existing->second.children = std::move(entries);
                existing->second.last_access_ms = now;
                dir_lru_.splice(dir_lru_.begin(), dir_lru_, existing->second.lru_it);
            } else {
                const size_t add_sz = entries.size();
                dir_lru_.push_front(pkey);
                dir_cache_.emplace(pkey, DirCacheEntry{std::move(entries), dir_lru_.begin(), now});
                dir_total_entries_ += add_sz;
            }
            // 按总子项数淘汰旧目录；保留至少 1 个最近访问的大目录（单大目录豁免，防抖动）
            while (dir_total_entries_ > dir_max_entries_ && dir_lru_.size() > 1) {
                const std::wstring victim = dir_lru_.back();
                dir_lru_.pop_back();
                auto vit = dir_cache_.find(victim);
                if (vit != dir_cache_.end()) {
                    const size_t sz = vit->second.children.size();
                    dir_total_entries_ = (dir_total_entries_ >= sz) ? (dir_total_entries_ - sz) : 0;
                    dir_cache_.erase(vit);
                }
            }
        }
    }
    return match;
}

/// 将 Overlay 相对路径解析为镜像中的实际大小写路径（\ 分隔，相对根）。
/// 不存在返回空串；空路径（根）返回空串但视为存在。
std::wstring DwarfsBackend::resolve_case(const std::wstring &path) {
    if (path.empty()) return L"";

    std::wstring norm = path;
    for (auto &ch : norm) {
        if (ch == L'/') ch = L'\\';
    }
    while (!norm.empty() && norm.front() == L'\\') norm.erase(norm.begin());
    while (!norm.empty() && norm.back() == L'\\') norm.pop_back();
    if (norm.empty()) return L"";

    const std::wstring norm_low = to_lower(norm);
    const uint64_t now = now_ms();
    // negative 缓存快查（有界 LRU + 短 TTL）
    {
        std::lock_guard<std::mutex> lk(cache_mutex_);
        auto nit = neg_cache_.find(norm_low);
        if (nit != neg_cache_.end()) {
            if (neg_ttl_ms_ > 0 && now >= nit->second.last_access_ms &&
                (now - nit->second.last_access_ms) >= neg_ttl_ms_) {
                neg_lru_.erase(nit->second.lru_it);
                neg_cache_.erase(nit);
            } else {
                nit->second.last_access_ms = now;
                neg_lru_.splice(neg_lru_.begin(), neg_lru_, nit->second.lru_it);
                return L"";
            }
        }
    }

    // 逐组件解析，每级用父目录的条目映射做大小写不敏感匹配
    std::wstring resolved;
    size_t start = 0;
    while (start < norm.size()) {
        size_t slash = norm.find(L'\\', start);
        std::wstring comp = norm.substr(
            start, (slash == std::wstring::npos) ? std::wstring::npos : slash - start);
        if (comp.empty()) {
            if (slash == std::wstring::npos) break;
            start = slash + 1;
            continue;
        }
        std::wstring actual = find_child_case(resolved, comp);
        if (actual.empty()) {
            std::lock_guard<std::mutex> lk(cache_mutex_);
            if (neg_max_entries_ > 0) {
                auto nit = neg_cache_.find(norm_low);
                if (nit != neg_cache_.end()) {
                    nit->second.last_access_ms = now;
                    neg_lru_.splice(neg_lru_.begin(), neg_lru_, nit->second.lru_it);
                } else {
                    neg_lru_.push_front(norm_low);
                    neg_cache_.emplace(norm_low, NegCacheEntry{neg_lru_.begin(), now});
                    while (neg_cache_.size() > neg_max_entries_ && !neg_lru_.empty()) {
                        const std::wstring victim = neg_lru_.back();
                        neg_lru_.pop_back();
                        neg_cache_.erase(victim);
                    }
                }
            }
            return L"";
        }
        resolved = resolved.empty() ? actual : resolved + L"\\" + actual;
        if (slash == std::wstring::npos) break;
        start = slash + 1;
    }
    return resolved;
}

/* ----------------------------------------------------------------- */
/*  DLL loading                                                      */
/* ----------------------------------------------------------------- */

static HMODULE load_dwarfs_dll_safe() {
    auto try_in_dir_of = [](HMODULE mod) -> HMODULE {
        wchar_t mod_path[MAX_PATH * 4]{};
        const DWORD n = GetModuleFileNameW(mod, mod_path,
                                           static_cast<DWORD>(std::size(mod_path)));
        if (n == 0 || n >= std::size(mod_path)) return nullptr;
        std::wstring dir(mod_path, n);
        const size_t sep = dir.find_last_of(L"\\/");
        if (sep == std::wstring::npos) return nullptr;
        dir.resize(sep);
        const std::wstring candidate = dir + L"\\dwarfs.dll";
        HMODULE h = LoadLibraryExW(
            candidate.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (h) return h;
        // 若插件位于 bin\plugins\，再尝试上一级 bin\dwarfs.dll
        const size_t psep = dir.find_last_of(L"\\/");
        if (psep != std::wstring::npos) {
            const std::wstring parent_cand = dir.substr(0, psep) + L"\\dwarfs.dll";
            h = LoadLibraryExW(
                parent_cand.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (h) return h;
        }
        return nullptr;
    };

    HMODULE self_mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&load_dwarfs_dll_safe), &self_mod)) {
        if (HMODULE h = try_in_dir_of(self_mod)) return h;
    }
    if (HMODULE h = try_in_dir_of(nullptr)) return h;
    // 最后回退系统安全搜索顺序（避免 CWD 劫持）
    return LoadLibraryExW(L"dwarfs.dll", nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}

bool DwarfsBackend::load_dll() {
    dll_ = load_dwarfs_dll_safe();
    if (!dll_) return false;

#define LOAD_AND_CHECK(member, funcname, type) do { \
    member = reinterpret_cast<type>(GetProcAddress(dll_, funcname)); \
    if (!member) { unload_dll(); return false; } \
} while(0)

    LOAD_AND_CHECK(fp_open,       "dwarfs_open",       PFN_dwarfs_open);
    // 老版 DLL 仍可用于原路径挂载，但 section 构造器必须 fail-closed。
    fp_open_section = reinterpret_cast<PFN_dwarfs_open_section>(
        GetProcAddress(dll_, "dwarfs_open_section"));
    LOAD_AND_CHECK(fp_close,      "dwarfs_close",      PFN_dwarfs_close);
    LOAD_AND_CHECK(fp_stat,       "dwarfs_stat",       PFN_dwarfs_stat);
    LOAD_AND_CHECK(fp_error,      "dwarfs_error",      PFN_dwarfs_error);
    LOAD_AND_CHECK(fp_opendir,    "dwarfs_opendir",    PFN_dwarfs_opendir);
    LOAD_AND_CHECK(fp_readdir,    "dwarfs_readdir",    PFN_dwarfs_readdir);
    LOAD_AND_CHECK(fp_closedir,   "dwarfs_closedir",   PFN_dwarfs_closedir);
    LOAD_AND_CHECK(fp_open_file,  "dwarfs_open_file",  PFN_dwarfs_open_file);
    LOAD_AND_CHECK(fp_read,       "dwarfs_read",       PFN_dwarfs_read);
    LOAD_AND_CHECK(fp_close_file, "dwarfs_close_file", PFN_dwarfs_close_file);
    // 可选新版导出：支持全局空闲时联动回收 libdwarfs block_cache 与零开销运行态统计
    fp_trim_idle = reinterpret_cast<PFN_dwarfs_trim_idle>(
        GetProcAddress(dll_, "dwarfs_trim_idle"));
    fp_get_stats = reinterpret_cast<PFN_dwarfs_get_stats>(
        GetProcAddress(dll_, "dwarfs_get_stats"));

#undef LOAD_AND_CHECK
    return true;
}

void DwarfsBackend::unload_dll() {
    if (fs_) { fp_close(fs_); fs_ = nullptr; }
    if (dll_) { FreeLibrary(dll_); dll_ = nullptr; }
    fp_open = nullptr; fp_close = nullptr; fp_stat = nullptr;
    fp_open_section = nullptr;
    fp_error = nullptr; fp_opendir = nullptr; fp_readdir = nullptr;
    fp_closedir = nullptr; fp_open_file = nullptr; fp_read = nullptr;
    fp_close_file = nullptr;
    fp_trim_idle = nullptr;
    fp_get_stats = nullptr;
}

std::string DwarfsBackend::format_cache_stats() const {
    const DwarfsCacheStats l1 = cache_.stats();
    char buf[512]{};
    const double l1_mb = static_cast<double>(l1.data_bytes) / (1024.0 * 1024.0);
    if (fp_get_stats && fs_) {
        dwarfs_stats_t l2{};
        if (fp_get_stats(fs_, &l2) == 0) {
            const double l2_read_mb = static_cast<double>(l2.read_bytes) / (1024.0 * 1024.0);
            const double l2_alloc_mb = static_cast<double>(l2.block_alloc_bytes_total) / (1024.0 * 1024.0);
            const double l2_active_mb = static_cast<double>(l2.block_active_bytes) / (1024.0 * 1024.0);
            const double l2_pooled_mb = static_cast<double>(l2.block_pooled_bytes) / (1024.0 * 1024.0);
            std::snprintf(
                buf, sizeof(buf),
                "l1_ent=%zu l1_mb=%.1f l1_hit=%llu l1_miss=%llu l1_byp_lg=%llu l1_byp_pk=%llu l1_evict=%llu "
                "l2_reads=%llu l2_read_mb=%.1f l2_blk_alloc=%llu l2_pool_hit=%llu l2_os_alloc=%llu l2_os_free=%llu "
                "l2_alloc_mb=%.1f l2_active_mb=%.1f l2_pooled_mb=%.1f",
                l1.data_entries, l1_mb,
                static_cast<unsigned long long>(l1.l1_hits),
                static_cast<unsigned long long>(l1.l1_misses),
                static_cast<unsigned long long>(l1.l1_bypass_large),
                static_cast<unsigned long long>(l1.l1_bypass_peek),
                static_cast<unsigned long long>(l1.l1_evictions),
                static_cast<unsigned long long>(l2.read_calls), l2_read_mb,
                static_cast<unsigned long long>(l2.block_alloc_calls),
                static_cast<unsigned long long>(l2.block_pool_hits),
                static_cast<unsigned long long>(l2.block_os_allocs),
                static_cast<unsigned long long>(l2.block_os_frees),
                l2_alloc_mb, l2_active_mb, l2_pooled_mb);
            return std::string(buf);
        }
    }
    std::snprintf(
        buf, sizeof(buf),
        "l1_ent=%zu l1_mb=%.1f l1_hit=%llu l1_miss=%llu l1_byp_lg=%llu l1_byp_pk=%llu l1_evict=%llu",
        l1.data_entries, l1_mb,
        static_cast<unsigned long long>(l1.l1_hits),
        static_cast<unsigned long long>(l1.l1_misses),
        static_cast<unsigned long long>(l1.l1_bypass_large),
        static_cast<unsigned long long>(l1.l1_bypass_peek),
        static_cast<unsigned long long>(l1.l1_evictions));
    return std::string(buf);
}

DwarfsBackend::DwarfsBackend(const std::wstring &image_path)
    : image_path_(image_path) {
    apply_env_cache_limits();
    if (!load_dll()) return;
    fs_ = fp_open(image_path.c_str());
}

DwarfsBackend::DwarfsBackend(HANDLE verified_readonly_section, uint64_t size)
    : image_path_(L"<verified-section>")
    , section_mode_(true) {
    apply_env_cache_limits();
    if (!verified_readonly_section || verified_readonly_section == INVALID_HANDLE_VALUE ||
        !size || !load_dll()) return;
    // 同一 Base 可以同时存在于多个用户进程；共享模式禁用额外整文件私有 data cache。
    cache_.set_data_max_bytes(0);
    // 不允许静默退回路径读取：共享域的源路径/权限可能与目标用户不同。
    if (!fp_open_section) { unload_dll(); return; }
    fs_ = fp_open_section(verified_readonly_section, size);
}

DwarfsBackend::~DwarfsBackend() {
    cache_.clear();   // 关闭所有缓存的 dwarfs 句柄
    unload_dll();
}

// 线程安全懒初始化三层缓存（首次 stat/open/read 时注入 dwarfs.dll 函数指针）
void DwarfsBackend::ensure_cache() {
    std::call_once(cache_once_, [this] {
        DwarfsApi api;
        api.open       = reinterpret_cast<void *>(fp_open);
        api.close      = reinterpret_cast<void *>(fp_close);
        api.stat       = reinterpret_cast<void *>(fp_stat);
        api.open_file  = reinterpret_cast<void *>(fp_open_file);
        api.read       = reinterpret_cast<void *>(fp_read);
        api.close_file = reinterpret_cast<void *>(fp_close_file);
        cache_.init(api, fs_);
    });
}

/* ----------------------------------------------------------------- */
/*  Backend interface                                                 */
/* ----------------------------------------------------------------- */

int DwarfsBackend::stat(const std::wstring &path, FileStat *out) {
    if (!fs_ || !fp_stat || !out) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    std::string utf8;
    if (!to_dwarfs_path(resolved, &utf8)) return EINVAL;

    ensure_cache();
    DwarfsStat st;
    if (cache_.stat(utf8, &st) != 0) return ENOENT;
    memset(out, 0, sizeof(*out));
    out->file_size = st.size;
    out->alloc_size = st.size;
    out->index_number = st.ino;
    // 注意：不返回 FILE_ATTRIBUTE_READONLY。
    // overlay 语义下 lower 文件"逻辑可写"（写入触发 copy-up 到 upper），
    // 若呈现只读属性，WinFsp 会在内核层拒绝写请求（STATUS_ACCESS_DENIED），
    // copy-up 永远不会被触发。只读性由 Backend::is_readonly() 保证。
    out->attributes = FILE_ATTRIBUTE_NORMAL;
    out->is_directory = (st.type == DwarfsBackend::DWARFS_DIR);
    if (out->is_directory) {
        out->attributes |= FILE_ATTRIBUTE_DIRECTORY;
    } else if (st.type == DwarfsBackend::DWARFS_SYMLINK) {
        out->attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    }
    // dwarfs 只提供 mtime（Unix 秒数），转换为 Windows FILETIME
    out->last_write_time  = mtime_to_filetime(st.mtime);
    out->last_access_time = out->last_write_time;
    out->creation_time    = out->last_write_time;
    return 0;
}

int DwarfsBackend::open(const std::wstring &path, FileHandle *out, bool writeable) {
    if (writeable) return EROFS;
    if (!fs_ || !fp_open_file || !out) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    std::string utf8;
    if (!to_dwarfs_path(resolved, &utf8)) return EINVAL;

    // 优先命中 metadata cache；目录无数据句柄，文件直接持有轻量 dwarfs_file*（零 OS 句柄）
    ensure_cache();
    DwarfsStat st{};
    if (cache_.stat(utf8, &st) != 0) {
        return ENOENT;
    }
    if (st.type == DwarfsBackend::DWARFS_DIR) {
        auto *h = new FileHandleInternal{std::move(utf8), nullptr, 0, true};
        *out = h;
        return 0;
    }

    dwarfs_file *dfh = fp_open_file(fs_, utf8.c_str());
    if (!dfh) {
        return ENOENT;
    }
    *out = new FileHandleInternal{std::move(utf8), dfh, st.size, false};
    return 0;
}

int DwarfsBackend::read(FileHandle fh, void *buf, size_t size, uint64_t offset,
                        size_t *bytes_read) {
    auto *h = static_cast<FileHandleInternal*>(fh);
    if (!h || h->is_dir) return EIO;
    ensure_cache();
    int64_t n = h->dfh
        ? cache_.read_with_handle(h->path, h->dfh, h->file_size,
                                  static_cast<char*>(buf), size, offset)
        : cache_.read(h->path, static_cast<char*>(buf), size, offset);
    if (n < 0) return EIO;
    *bytes_read = static_cast<size_t>(n);
    return 0;
}

int DwarfsBackend::write(FileHandle, const void*, size_t, uint64_t, size_t*) { return EROFS; }

int DwarfsBackend::close(FileHandle fh) {
    auto *h = static_cast<FileHandleInternal*>(fh);
    if (h) {
        if (h->dfh && fp_close_file) {
            fp_close_file(h->dfh);
        }
        delete h;
    }
    return 0;
}

int DwarfsBackend::readdir(const std::wstring &path, std::vector<DirEntry> *out) {
    if (!fs_ || !fp_opendir || !out) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    std::string utf8;
    if (!to_dwarfs_path(resolved, &utf8)) return EINVAL;

    auto *dir = fp_opendir(fs_, utf8.c_str());
    if (!dir) return ENOTDIR;

    dwarfs_dirent_t entry;
    int rrc = 0;
    while ((rrc = fp_readdir(dir, &entry)) > 0) {
        DirEntry de;
        if (!utf8_to_wstring_checked(entry.name, &de.name)) continue;
        de.file_size = entry.stat.size;
        // 与 stat 一致：不呈现只读属性（见 stat 注释）
        de.attributes = FILE_ATTRIBUTE_NORMAL;
        if (entry.stat.type == DwarfsBackend::DWARFS_DIR) {
            de.attributes |= FILE_ATTRIBUTE_DIRECTORY;
        } else if (entry.stat.type == DwarfsBackend::DWARFS_SYMLINK) {
            de.attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
        }
        de.last_write_time  = mtime_to_filetime(entry.stat.mtime);
        de.last_access_time = de.last_write_time;
        de.creation_time    = de.last_write_time;
        out->push_back(std::move(de));
    }
    fp_closedir(dir);
    return (rrc < 0) ? EIO : 0;
}

int DwarfsBackend::create(const std::wstring&, uint32_t, FileHandle*) { return EROFS; }
int DwarfsBackend::mkdir(const std::wstring&) { return EROFS; }
int DwarfsBackend::unlink(const std::wstring&) { return EROFS; }
int DwarfsBackend::rmdir(const std::wstring&) { return EROFS; }
int DwarfsBackend::rename(const std::wstring&, const std::wstring&) { return EROFS; }
