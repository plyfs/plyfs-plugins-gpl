/**
 * @file overlay_meta_cache.h
 *
 * Windows 覆盖挂载前端共享的实例级有界 LRU 元数据缓存与缓存配置辅助函数：
 *   - 统一 WinFsp 与 Dokany 的 Lower 层查找缓存（基于 plyfs::BoundedLruCache）
 *   - 支持只读模式负查找缓存、目录枚举批量预填充（canonical_name + FileStat）
 *   - 支持前缀子树失效（invalidate_tree）与单调时钟空闲 TTL 裁剪
 */

#pragma once

#include "unionfs/overlayfs.h"
#include "vfsbridge/backend.h"
#include "vfsbridge/bounded_lru_cache.h"

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

struct OverlayCachedMeta {
    Layer layer = Layer::NotFound;
    int lower_index = -1;
    FileStat stat{};
    std::wstring canonical_name;
    std::wstring canonical_rel;
};

class OverlayMetaCache {
public:
    static constexpr size_t kDefaultCapacity = 65536;

    explicit OverlayMetaCache(size_t capacity = kDefaultCapacity)
        : cache_(capacity) {}

    static inline wchar_t fast_towlower(wchar_t c) noexcept {
        if (c >= L'A' && c <= L'Z') {
            return static_cast<wchar_t>(c - L'A' + L'a');
        }
        if (c < 128) {
            return c;
        }
        return static_cast<wchar_t>(towlower(c));
    }

    static std::wstring normalize_key(const std::wstring &rel) {
        std::wstring k;
        k.reserve(rel.size());
        size_t start = 0;
        while (start < rel.size() && (rel[start] == L'\\' || rel[start] == L'/'))
            ++start;
        for (size_t i = start; i < rel.size(); ++i) {
            wchar_t c = rel[i];
            if (c == L'/') c = L'\\';
            else c = fast_towlower(c);
            k.push_back(c);
        }
        while (!k.empty() && k.back() == L'\\')
            k.pop_back();
        return k;
    }

    bool get(const std::wstring &rel, OverlayCachedMeta *out) {
        if (!out || cache_.capacity() == 0) return false;
        const std::wstring key = normalize_key(rel);
        std::lock_guard<std::mutex> lk(mu_);
        return cache_.get(key, out);
    }

    void put(const std::wstring &rel, const OverlayCachedMeta &meta) {
        if (cache_.capacity() == 0) return;
        const std::wstring key = normalize_key(rel);
        std::lock_guard<std::mutex> lk(mu_);
        cache_.put(key, meta);
    }

    void put_dir_entries(const std::wstring &parent_rel,
                         const std::vector<DirEntry> &entries,
                         int lower_index) {
        if (cache_.capacity() == 0) return;
        const std::wstring parent_key = normalize_key(parent_rel);
        std::wstring parent_clean = parent_rel;
        while (!parent_clean.empty() && (parent_clean.front() == L'\\' || parent_clean.front() == L'/'))
            parent_clean.erase(parent_clean.begin());
        while (!parent_clean.empty() && (parent_clean.back() == L'\\' || parent_clean.back() == L'/'))
            parent_clean.pop_back();
        // 锁外构造归一化 key 与 OverlayCachedMeta，缩短 mu_ 临界区持有时间
        std::vector<std::pair<std::wstring, OverlayCachedMeta>> staged;
        staged.reserve(entries.size());
        for (const auto &e : entries) {
            if (e.name.empty() || e.name == L"." || e.name == L"..")
                continue;
            std::wstring key;
            key.reserve(parent_key.size() + 1 + e.name.size());
            if (!parent_key.empty()) {
                key.append(parent_key);
                key.push_back(L'\\');
            }
            for (wchar_t c : e.name) {
                key.push_back(fast_towlower(c));
            }
            OverlayCachedMeta m;
            m.layer = Layer::Lower;
            m.lower_index = lower_index;
            m.stat.file_size = e.file_size;
            m.stat.alloc_size = (e.file_size + 4095ULL) & ~4095ULL;
            m.stat.creation_time = e.creation_time;
            m.stat.last_access_time = e.last_access_time;
            m.stat.last_write_time = e.last_write_time;
            m.stat.attributes = e.attributes;
            m.stat.is_directory = (e.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            m.canonical_name = e.name;
            m.canonical_rel = parent_clean.empty() ? e.name : (parent_clean + L"\\" + e.name);
            staged.emplace_back(std::move(key), std::move(m));
        }

        const uint64_t now = Cache::monotonic_ms();
        std::lock_guard<std::mutex> lk(mu_);
        for (auto &kv : staged) {
            cache_.put(kv.first, std::move(kv.second), now);
        }
        // Only mark parent complete when entries comfortably fit inside cache capacity.
        if (entries.size() <= cache_.capacity() / 2) {
            indexed_dirs_.put(parent_key, true, now);
        }
    }

    bool is_dir_indexed_complete(const std::wstring &parent_rel) {
        if (cache_.capacity() == 0) return false;
        const std::wstring parent_key = normalize_key(parent_rel);
        std::lock_guard<std::mutex> lk(mu_);
        if (cache_.size() >= cache_.capacity()) return false;
        bool ok = false;
        return indexed_dirs_.get(parent_key, &ok) && ok;
    }

    LookupResult cached_lookup(OverlayFs *ovl,
                               bool read_only,
                               const std::wstring &rel,
                               int *out_lower_index,
                               std::wstring *out_canonical_name = nullptr,
                               std::wstring *out_canonical_rel = nullptr,
                               bool cache_negative = true) {
        const bool use_cache = (cache_.capacity() > 0);
        std::wstring key;
        if (use_cache) {
            key = normalize_key(rel);
            OverlayCachedMeta cm;
            bool hit = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                hit = cache_.get(key, &cm);
            }
            if (hit) {
                if (out_lower_index) *out_lower_index = cm.lower_index;
                if (out_canonical_name) *out_canonical_name = cm.canonical_name;
                if (out_canonical_rel) *out_canonical_rel = cm.canonical_rel;
                LookupResult r;
                r.layer = cm.layer;
                r.stat = cm.stat;
                r.lower_index = cm.lower_index;
                return r;
            }
        }
        LookupResult r = ovl ? ovl->lookup(rel) : LookupResult{};
        int li = -1;
        if (r.layer == Layer::Lower && ovl) {
            li = (r.lower_index >= 0)
                     ? r.lower_index
                     : ((ovl->lowers().size() == 1) ? 0 : ovl->visible_lower_index(rel));
            r.lower_index = li;
            if (use_cache) {
                OverlayCachedMeta m;
                m.layer = Layer::Lower;
                m.lower_index = li;
                m.stat = r.stat;
                m.canonical_rel = rel;
                std::lock_guard<std::mutex> lk(mu_);
                cache_.put(key, std::move(m));
            }
            if (out_canonical_rel) *out_canonical_rel = rel;
        } else if (read_only && cache_negative && r.layer == Layer::NotFound && use_cache) {
            OverlayCachedMeta m;
            m.layer = Layer::NotFound;
            m.lower_index = -1;
            std::lock_guard<std::mutex> lk(mu_);
            cache_.put(key, std::move(m));
            if (out_canonical_rel) out_canonical_rel->clear();
        } else {
            if (out_canonical_rel) out_canonical_rel->clear();
        }
        if (out_lower_index) *out_lower_index = li;
        if (out_canonical_name) out_canonical_name->clear();
        return r;
    }

    void invalidate(const std::wstring &rel) {
        const std::wstring key = normalize_key(rel);
        const size_t sep = key.find_last_of(L'\\');
        const std::wstring parent = (sep == std::wstring::npos) ? std::wstring() : key.substr(0, sep);
        std::lock_guard<std::mutex> lk(mu_);
        cache_.erase(key);
        indexed_dirs_.erase(key);
        indexed_dirs_.erase(parent);
    }

    size_t invalidate_tree(const std::wstring &rel) {
        const std::wstring key = normalize_key(rel);
        std::lock_guard<std::mutex> lk(mu_);
        if (key.empty()) {
            const size_t n = cache_.size();
            cache_.clear();
            indexed_dirs_.clear();
            return n;
        }
        const size_t sep = key.find_last_of(L'\\');
        const std::wstring parent = (sep == std::wstring::npos) ? std::wstring() : key.substr(0, sep);
        indexed_dirs_.erase(parent);
        const std::wstring prefix = key + L"\\";
        indexed_dirs_.erase_if([&](const std::wstring &k, bool) {
            return k == key ||
                   (k.size() > prefix.size() && k.compare(0, prefix.size(), prefix) == 0);
        });
        return cache_.erase_if([&](const std::wstring &k, const OverlayCachedMeta &) {
            return k == key ||
                   (k.size() > prefix.size() && k.compare(0, prefix.size(), prefix) == 0);
        });
    }

    size_t trim_idle_ms(uint64_t idle_ms) {
        std::lock_guard<std::mutex> lk(mu_);
        indexed_dirs_.trim_idle_ms(idle_ms);
        return cache_.trim_idle_ms(idle_ms);
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        cache_.clear();
        indexed_dirs_.clear();
    }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return cache_.size();
    }

private:
    using Cache = plyfs::BoundedLruCache<std::wstring, OverlayCachedMeta>;
    using IndexedDirCache = plyfs::BoundedLruCache<std::wstring, bool>;
    mutable std::mutex mu_;
    Cache cache_;
    IndexedDirCache indexed_dirs_{4096};
};

inline uint64_t read_overlay_env_u64(const wchar_t *name,
                                     uint64_t fallback,
                                     uint64_t max_val) noexcept {
    if (!name || !*name) return fallback;
    wchar_t buf[64]{};
    const DWORD n = GetEnvironmentVariableW(
        name, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= (sizeof(buf) / sizeof(buf[0]))) return fallback;
    uint64_t val = 0;
    bool has_digit = false;
    for (DWORD i = 0; i < n; ++i) {
        const wchar_t ch = buf[i];
        if (ch == L' ' || ch == L'\t') continue;
        if (ch < L'0' || ch > L'9') return fallback;
        has_digit = true;
        const uint64_t d = static_cast<uint64_t>(ch - L'0');
        if (val > ((std::numeric_limits<uint64_t>::max)() - d) / 10ULL) {
            return fallback;
        }
        val = val * 10ULL + d;
    }
    if (!has_digit) return fallback;
    return val > max_val ? max_val : val;
}

inline uint64_t read_overlay_cache_idle_ttl_sec(uint64_t fallback = 90ULL) noexcept {
    return read_overlay_env_u64(L"PLYFS_CACHE_IDLE_TTL_SEC", fallback, 86400ULL);
}

inline BackendCacheHints load_overlay_backend_cache_hints(
    size_t default_data_cache_mb = 256,
    uint64_t default_idle_ttl_sec = 180ULL) noexcept {
    BackendCacheHints hints;
    hints.prefer_zero_data_cache = false;
    hints.has_data_cache_mb = true;
    hints.data_cache_mb = static_cast<size_t>(read_overlay_env_u64(
        L"PLYFS_DWARFS_WINFSP_DATA_CACHE_MB",
        static_cast<uint64_t>(default_data_cache_mb),
        2048ULL));
    hints.has_idle_ttl_sec = true;
    hints.idle_ttl_sec = read_overlay_cache_idle_ttl_sec(default_idle_ttl_sec);
    return hints;
}
