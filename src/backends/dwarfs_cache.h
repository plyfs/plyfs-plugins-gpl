/**
 * @file dwarfs_cache.h
 *
 * DwarFS 缓存层 — 消除重复的 dwarfs API 调用，并支持 PL01 有界内存与空闲 TTL 裁剪。
 *
 * 缓存三层：
 *   1. metadata cache:  path -> dwarfs_stat_t      (LRU + idle TTL)
 *   2. handle cache:    path -> dwarfs_file_t*     (LRU + idle TTL, 锁外安全释放)
 *   3. data cache:      path -> 完整文件内容       (LRU + 总字节上限 + idle TTL)
 *
 * 设计要点：
 *   - 模板化：通过函数指针注入 dwarfs.dll 的 API（与前端/宿主解耦）
 *   - 线程安全：所有 dwarfs I/O 及被淘汰句柄销毁均在锁外执行，杜绝死锁与 UAF
 *   - ProjFS 场景可将 data_max_bytes 设为 0（消除双重缓存），同时在 read()
 *     未命中 handles_ 时自动回填 handles_ LRU，避免大文件分块读退化为反复 open/close
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct DwarfsApi {
    void *open = nullptr;         // void* (*)(const wchar_t*)
    void *close = nullptr;        // void   (*)(void*)
    void *stat = nullptr;         // int    (*)(void*, const char*, void*)
    void *open_file = nullptr;    // void*  (*)(void*, const char*)
    void *read = nullptr;         // int64_t(*)(void*, char*, uint64_t, uint64_t)
    void *close_file = nullptr;   // void   (*)(void*)
};

struct DwarfsStat {
    uint64_t size;
    uint64_t ino;
    uint32_t mode;
    uint32_t type;    // DWARFS_FILE=0100000, DWARFS_DIR=0040000
    int64_t  mtime;
};

struct DwarfsCacheStats {
    size_t meta_entries = 0;
    size_t handle_entries = 0;
    size_t data_entries = 0;
    size_t data_bytes = 0;
    size_t data_max_bytes = 0;
    uint64_t l1_hits = 0;
    uint64_t l1_misses = 0;
    uint64_t l1_bypass_large = 0;
    uint64_t l1_bypass_peek = 0;
    uint64_t l1_evictions = 0;
};

class DwarfsCache {
public:
    // 配置（默认按零落盘前端小文件热缓存 L1：总上限 256 MiB，单文件上限 256 KiB；
    // >64 KiB 文件的 <=4 KiB 头部探测直接穿透 L2 防止贴图头读放大冲垮脚本缓存；
    // 大文件直接穿透 L2 block_cache；ProjFS 通过 configure_cache 将 data_max_bytes 置为 0）
    size_t meta_capacity     = 65536;              // metadata 条目上限
    size_t handle_capacity   = 512;                // 句柄上限
    size_t data_max_bytes    = 256 * 1024 * 1024;  // L1 小文件 data cache 总大小上限 (256MB)
    size_t data_max_per_file = 256 * 1024;         // L1 单文件上限 (256KB)

    void init(DwarfsApi api, void *fs) {
        api_ = api;
        fs_ = fs;
        data_max_bytes_fast_.store(data_max_bytes, std::memory_order_relaxed);
        data_max_per_file_fast_.store(data_max_per_file, std::memory_order_relaxed);
    }

    /// 运行时调整 L1 单文件上限（仅缓存 <= max_bytes 的热点小文件），并清理超标条目。
    void set_data_max_per_file(size_t max_bytes) {
        std::lock_guard<std::mutex> lk(mtx_);
        data_max_per_file = max_bytes;
        data_max_per_file_fast_.store(max_bytes, std::memory_order_release);
        size_t cur = data_bytes_.load(std::memory_order_relaxed);
        for (auto it = data_lru_.begin(); it != data_lru_.end(); ) {
            auto dit = data_.find(*it);
            if (dit == data_.end()) {
                it = data_lru_.erase(it);
                continue;
            }
            if (dit->second.content.size() > data_max_per_file) {
                cur = (cur >= dit->second.content.size())
                    ? (cur - dit->second.content.size()) : 0;
                data_.erase(dit);
                it = data_lru_.erase(it);
            } else {
                ++it;
            }
        }
        data_bytes_.store(cur, std::memory_order_relaxed);
    }

    /// 运行时调整 data_max_bytes，并立即按 LRU 淘汰超出新上限的整文件缓存。
    void set_data_max_bytes(size_t max_bytes) {
        std::lock_guard<std::mutex> lk(mtx_);
        data_max_bytes = max_bytes;
        data_max_bytes_fast_.store(max_bytes, std::memory_order_release);
        if (data_max_bytes == 0) {
            data_.clear();
            data_lru_.clear();
            data_bytes_.store(0, std::memory_order_relaxed);
            return;
        }
        size_t cur = data_bytes_.load(std::memory_order_relaxed);
        while (cur > data_max_bytes && !data_lru_.empty()) {
            std::string victim = data_lru_.back();
            data_lru_.pop_back();
            auto vit = data_.find(victim);
            if (vit != data_.end()) {
                cur = (cur >= vit->second.content.size()) ? (cur - vit->second.content.size()) : 0;
                data_.erase(vit);
            }
        }
        data_bytes_.store(cur, std::memory_order_relaxed);
    }

    // --------------------------------------------------------------
    // stat：优先 metadata cache
    // --------------------------------------------------------------
    int stat(const std::string &path, DwarfsStat *out) {
        const uint64_t now = now_ms();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = meta_.find(path);
            if (it != meta_.end()) {
                it->second.last_access_ms = now;
                meta_lru_.splice(meta_lru_.begin(), meta_lru_, it->second.lru_it);
                *out = it->second.st;
                return 0;
            }
        }
        // miss：在锁外调 dwarfs，避免阻塞其他线程命中缓存
        DwarfsStat st{};
        if (reinterpret_cast<int (*)(void *, const char *, void *)>(api_.stat)(fs_, path.c_str(), &st) != 0)
            return -1;
        *out = st;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            put_meta_locked(path, st, now);
        }
        return 0;
    }

    // --------------------------------------------------------------
    // read：优先 data cache，其次 dwarfs 直读（锁外并行）
    // --------------------------------------------------------------
    int64_t read(const std::string &path, char *buf, uint64_t size, uint64_t offset) {
        const uint64_t now = now_ms();
        // 1. data cache 命中（整文件缓存）—— 锁内
        size_t current_data_limit = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            current_data_limit = data_max_bytes;
            auto dit = data_.find(path);
            if (dit != data_.end()) {
                dit->second.last_access_ms = now;
                data_lru_.splice(data_lru_.begin(), data_lru_, dit->second.lru_it);
                const std::vector<char> &content = dit->second.content;
                l1_hits_.fetch_add(1, std::memory_order_relaxed);
                if (offset >= content.size()) return 0;
                uint64_t n = std::min<uint64_t>(size, content.size() - offset);
                memcpy(buf, content.data() + offset, static_cast<size_t>(n));
                return static_cast<int64_t>(n);
            }
        }

        // 2. 锁外：先取 stat（metadata cache 优先）
        DwarfsStat st{};
        if (stat(path, &st) != 0) {
            return -1;
        }

        const bool cacheable = (st.type == 0100000 &&
                                st.size > 0 && st.size <= data_max_per_file);
        const bool is_tiny_header_peek =
            (cacheable && st.size > 65536ULL && offset == 0 && size <= 4096ULL &&
             size * 4ULL < st.size);
        if (!cacheable || is_tiny_header_peek || current_data_limit == 0) {
            if (is_tiny_header_peek) {
                l1_bypass_peek_.fetch_add(1, std::memory_order_relaxed);
            } else {
                l1_bypass_large_.fetch_add(1, std::memory_order_relaxed);
            }
            // 大文件或禁用 data cache（如 ProjFS）：优先 handle cache；
            // 未命中时打开并回填 handles_ LRU，避免分块读反复 open/close。
            std::shared_ptr<void> fh_guard;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto hit = handles_.find(path);
                if (hit != handles_.end()) {
                    hit->second.last_access_ms = now;
                    fh_guard = hit->second.handle;
                    handles_lru_.splice(handles_lru_.begin(), handles_lru_,
                                        hit->second.lru_it);
                }
            }
            if (!fh_guard) {
                void *raw = reinterpret_cast<void *(*)(void *, const char *)>(api_.open_file)(fs_, path.c_str());
                if (!raw) return -1;
                auto close_fn = reinterpret_cast<void (*)(void *)>(api_.close_file);
                fh_guard = std::shared_ptr<void>(raw, [close_fn](void *p) {
                    if (p && close_fn) close_fn(p);
                });
                if (handle_capacity > 0) {
                    std::vector<std::shared_ptr<void>> evicted;
                    {
                        std::lock_guard<std::mutex> lk(mtx_);
                        auto hit = handles_.find(path);
                        if (hit == handles_.end()) {
                            put_handle_locked(path, fh_guard, now, evicted);
                        } else {
                            hit->second.last_access_ms = now;
                            handles_lru_.splice(handles_lru_.begin(), handles_lru_,
                                                hit->second.lru_it);
                        }
                    }
                }
            }
            return reinterpret_cast<int64_t (*)(void *, char *, uint64_t, uint64_t)>(api_.read)(
                fh_guard.get(), buf, size, offset);
        }

        // 3. 小文件且启用 data cache：整文件循环读入（锁外，并行；循环补齐短读）
        l1_misses_.fetch_add(1, std::memory_order_relaxed);
        std::vector<char> content(static_cast<size_t>(st.size));
        void *fh = reinterpret_cast<void *(*)(void *, const char *)>(api_.open_file)(fs_, path.c_str());
        if (!fh) return -1;
        uint64_t total_rd = 0;
        bool read_failed = false;
        while (total_rd < st.size) {
            int64_t rd = reinterpret_cast<int64_t (*)(void *, char *, uint64_t, uint64_t)>(api_.read)(
                fh, content.data() + total_rd, st.size - total_rd, total_rd);
            if (rd < 0) {
                read_failed = true;
                break;
            }
            if (rd == 0) break;
            total_rd += static_cast<uint64_t>(rd);
        }
        reinterpret_cast<void (*)(void *)>(api_.close_file)(fh);
        if (read_failed || total_rd != st.size) {
            return -1;
        }

        // 4. 先处理本次请求（从 content 复制），再锁内写回缓存
        uint64_t resp_n = 0;
        if (offset < st.size) {
            resp_n = std::min<uint64_t>(size, st.size - offset);
            memcpy(buf, content.data() + offset, static_cast<size_t>(resp_n));
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (data_max_bytes > 0 && st.size <= data_max_per_file && st.size <= data_max_bytes) {
                put_data_locked(path, std::move(content), now);
            }
        }
        return static_cast<int64_t>(resp_n);
    }

    // --------------------------------------------------------------
    // read_with_handle：后端已持有轻量 dwarfs_file_t* 时的零句柄争抢热路径
    //   - 小文件（<= data_max_per_file 且启用 L1）：优先命中 L1 data_；miss 时直接用已有 fh 读满缓存
    //   - 大文件（> data_max_per_file）或禁用 L1：完全无锁直调 api_.read，绕过 512 槽句柄 LRU
    // --------------------------------------------------------------
    int64_t read_with_handle(const std::string &path, void *fh, uint64_t file_size,
                             char *buf, uint64_t size, uint64_t offset) {
        if (!fh) return read(path, buf, size, offset);
        if (offset >= file_size) return 0;
        if (size == 0) return 0;

        const size_t limit_bytes = data_max_bytes_fast_.load(std::memory_order_acquire);
        const size_t limit_per_file = data_max_per_file_fast_.load(std::memory_order_acquire);
        if (limit_bytes == 0 || file_size == 0 || file_size > limit_per_file || file_size > limit_bytes) {
            l1_bypass_large_.fetch_add(1, std::memory_order_relaxed);
            return reinterpret_cast<int64_t (*)(void *, char *, uint64_t, uint64_t)>(api_.read)(
                fh, buf, size, offset);
        }

        const uint64_t now = now_ms();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto dit = data_.find(path);
            if (dit != data_.end()) {
                dit->second.last_access_ms = now;
                data_lru_.splice(data_lru_.begin(), data_lru_, dit->second.lru_it);
                const std::vector<char> &content = dit->second.content;
                l1_hits_.fetch_add(1, std::memory_order_relaxed);
                if (offset >= content.size()) return 0;
                const uint64_t n = std::min<uint64_t>(size, content.size() - offset);
                memcpy(buf, content.data() + offset, static_cast<size_t>(n));
                return static_cast<int64_t>(n);
            }
        }

        // 防头部探测读放大：>64 KiB 文件（如 .dds 贴图）仅读 <=4 KiB 文件头时，
        // 直接穿透 L2，不触发整文件读入 L1，避免冲垮高频小脚本缓存。
        if (file_size > 65536ULL && offset == 0 && size <= 4096ULL && size * 4ULL < file_size) {
            l1_bypass_peek_.fetch_add(1, std::memory_order_relaxed);
            return reinterpret_cast<int64_t (*)(void *, char *, uint64_t, uint64_t)>(api_.read)(
                fh, buf, size, offset);
        }
        l1_misses_.fetch_add(1, std::memory_order_relaxed);

        // L1 miss：用已有 fh 在锁外读入完整小文件，再回填 L1 LRU
        std::vector<char> content(static_cast<size_t>(file_size));
        uint64_t total_rd = 0;
        while (total_rd < file_size) {
            const int64_t rd = reinterpret_cast<int64_t (*)(void *, char *, uint64_t, uint64_t)>(api_.read)(
                fh, content.data() + total_rd, file_size - total_rd, total_rd);
            if (rd < 0) return -1;
            if (rd == 0) break;
            total_rd += static_cast<uint64_t>(rd);
        }
        if (total_rd != file_size) {
            content.resize(static_cast<size_t>(total_rd));
        }
        uint64_t resp_n = 0;
        if (offset < content.size()) {
            resp_n = std::min<uint64_t>(size, content.size() - offset);
            memcpy(buf, content.data() + offset, static_cast<size_t>(resp_n));
        }
        if (total_rd == file_size) {
            std::lock_guard<std::mutex> lk(mtx_);
            if (data_max_bytes > 0 && file_size <= data_max_per_file && file_size <= data_max_bytes) {
                put_data_locked(path, std::move(content), now);
            }
        }
        return static_cast<int64_t>(resp_n);
    }

    // --------------------------------------------------------------
    // 缓存句柄（供重复读同一文件时保持打开；open/close 均在锁外）
    // --------------------------------------------------------------
    void cache_handle(const std::string &path) {
        const uint64_t now = now_ms();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = handles_.find(path);
            if (it != handles_.end()) {
                it->second.last_access_ms = now;
                handles_lru_.splice(handles_lru_.begin(), handles_lru_, it->second.lru_it);
                return;
            }
        }
        void *raw = reinterpret_cast<void *(*)(void *, const char *)>(api_.open_file)(fs_, path.c_str());
        if (!raw) return;
        auto close_fn = reinterpret_cast<void (*)(void *)>(api_.close_file);
        std::shared_ptr<void> fh_guard(raw, [close_fn](void *p) {
            if (p && close_fn) close_fn(p);
        });
        std::vector<std::shared_ptr<void>> evicted;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (handles_.find(path) != handles_.end()) {
                evicted.push_back(std::move(fh_guard));
            } else if (handle_capacity > 0) {
                put_handle_locked(path, std::move(fh_guard), now, evicted);
            }
        }
    }

    // --------------------------------------------------------------
    // 空闲 TTL 裁剪（按 LRU 尾部扫描，O(被淘汰条数)；句柄锁外销毁）
    // idle_ms == 0 表示立即清空全部三层缓存
    // --------------------------------------------------------------
    size_t trim_idle(uint64_t idle_ms) {
        if (idle_ms == 0) {
            size_t dropped = 0;
            std::vector<std::shared_ptr<void>> doomed;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                dropped = meta_.size() + handles_.size() + data_.size();
                doomed.reserve(handles_.size());
                for (auto &kv : handles_) doomed.push_back(std::move(kv.second.handle));
                handles_.clear();
                handles_lru_.clear();
                meta_.clear();
                meta_lru_.clear();
                data_.clear();
                data_lru_.clear();
                data_bytes_.store(0, std::memory_order_relaxed);
            }
            return dropped;
        }

        const uint64_t now = now_ms();
        size_t dropped = 0;
        std::vector<std::shared_ptr<void>> doomed;
        {
            std::lock_guard<std::mutex> lk(mtx_);

            // 1. data LRU 尾部裁剪
            size_t cur_bytes = data_bytes_.load(std::memory_order_relaxed);
            while (!data_lru_.empty()) {
                const std::string &victim = data_lru_.back();
                auto it = data_.find(victim);
                if (it == data_.end()) {
                    data_lru_.pop_back();
                    continue;
                }
                if (now >= it->second.last_access_ms &&
                    (now - it->second.last_access_ms) >= idle_ms) {
                    const size_t sz = it->second.content.size();
                    cur_bytes = (cur_bytes >= sz) ? (cur_bytes - sz) : 0;
                    data_.erase(it);
                    data_lru_.pop_back();
                    ++dropped;
                } else {
                    break;
                }
            }
            data_bytes_.store(cur_bytes, std::memory_order_relaxed);

            // 2. handle LRU 尾部裁剪（句柄移出锁外销毁）
            while (!handles_lru_.empty()) {
                const std::string &victim = handles_lru_.back();
                auto it = handles_.find(victim);
                if (it == handles_.end()) {
                    handles_lru_.pop_back();
                    continue;
                }
                if (now >= it->second.last_access_ms &&
                    (now - it->second.last_access_ms) >= idle_ms) {
                    doomed.push_back(std::move(it->second.handle));
                    handles_.erase(it);
                    handles_lru_.pop_back();
                    ++dropped;
                } else {
                    break;
                }
            }

            // 3. meta LRU 尾部裁剪（仅清理超过 2 倍空闲时间或同样超时但冷的元数据）
            while (!meta_lru_.empty()) {
                const std::string &victim = meta_lru_.back();
                auto it = meta_.find(victim);
                if (it == meta_.end()) {
                    meta_lru_.pop_back();
                    continue;
                }
                if (now >= it->second.last_access_ms &&
                    (now - it->second.last_access_ms) >= idle_ms) {
                    meta_.erase(it);
                    meta_lru_.pop_back();
                    ++dropped;
                } else {
                    break;
                }
            }
        }
        return dropped;
    }

    void invalidate(const std::string &path) {
        std::shared_ptr<void> doomed;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            doomed = erase_locked(path);
        }
    }

    void clear() {
        trim_idle(0);
    }

    size_t data_bytes() const { return data_bytes_.load(std::memory_order_relaxed); }

    DwarfsCacheStats stats() const {
        std::lock_guard<std::mutex> lk(mtx_);
        DwarfsCacheStats s;
        s.meta_entries = meta_.size();
        s.handle_entries = handles_.size();
        s.data_entries = data_.size();
        s.data_bytes = data_bytes_.load(std::memory_order_relaxed);
        s.data_max_bytes = data_max_bytes;
        s.l1_hits = l1_hits_.load(std::memory_order_relaxed);
        s.l1_misses = l1_misses_.load(std::memory_order_relaxed);
        s.l1_bypass_large = l1_bypass_large_.load(std::memory_order_relaxed);
        s.l1_bypass_peek = l1_bypass_peek_.load(std::memory_order_relaxed);
        s.l1_evictions = l1_evictions_.load(std::memory_order_relaxed);
        return s;
    }

private:
    static uint64_t now_ms() noexcept {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    DwarfsApi api_;
    void *fs_ = nullptr;

    struct MetaEntry {
        DwarfsStat st;
        std::list<std::string>::iterator lru_it;
        uint64_t last_access_ms = 0;
    };
    std::unordered_map<std::string, MetaEntry> meta_;
    std::list<std::string> meta_lru_;

    struct HandleEntry {
        std::shared_ptr<void> handle;
        std::list<std::string>::iterator lru_it;
        uint64_t last_access_ms = 0;
    };
    std::unordered_map<std::string, HandleEntry> handles_;
    std::list<std::string> handles_lru_;

    struct DataEntry {
        std::vector<char> content;
        std::list<std::string>::iterator lru_it;
        uint64_t last_access_ms = 0;
    };
    std::unordered_map<std::string, DataEntry> data_;
    std::list<std::string> data_lru_;
    std::atomic<size_t> data_bytes_{0};
    std::atomic<size_t> data_max_bytes_fast_{256 * 1024 * 1024};
    std::atomic<size_t> data_max_per_file_fast_{256 * 1024};
    std::atomic<uint64_t> l1_hits_{0};
    std::atomic<uint64_t> l1_misses_{0};
    std::atomic<uint64_t> l1_bypass_large_{0};
    std::atomic<uint64_t> l1_bypass_peek_{0};
    std::atomic<uint64_t> l1_evictions_{0};

    mutable std::mutex mtx_;

    void put_meta_locked(const std::string &path, const DwarfsStat &st, uint64_t now) {
        if (meta_capacity == 0) return;
        auto it = meta_.find(path);
        if (it != meta_.end()) {
            it->second.st = st;
            it->second.last_access_ms = now;
            meta_lru_.splice(meta_lru_.begin(), meta_lru_, it->second.lru_it);
            return;
        }
        meta_lru_.push_front(path);
        meta_[path] = {st, meta_lru_.begin(), now};
        while (meta_.size() > meta_capacity && !meta_lru_.empty()) {
            std::string victim = meta_lru_.back();
            meta_lru_.pop_back();
            meta_.erase(victim);
        }
    }

    void put_handle_locked(const std::string &path, std::shared_ptr<void> fh,
                           uint64_t now,
                           std::vector<std::shared_ptr<void>> &evicted) {
        handles_lru_.push_front(path);
        handles_[path] = {std::move(fh), handles_lru_.begin(), now};
        while (handles_.size() > handle_capacity && !handles_lru_.empty()) {
            std::string victim = handles_lru_.back();
            handles_lru_.pop_back();
            auto vit = handles_.find(victim);
            if (vit != handles_.end()) {
                evicted.push_back(std::move(vit->second.handle));
                handles_.erase(vit);
            }
        }
    }

    void put_data_locked(const std::string &path, std::vector<char> &&content, uint64_t now) {
        size_t cur = data_bytes_.load(std::memory_order_relaxed);
        auto it = data_.find(path);
        if (it != data_.end()) {
            cur = (cur >= it->second.content.size()) ? (cur - it->second.content.size()) : 0;
            it->second.content = std::move(content);
            it->second.last_access_ms = now;
            cur += it->second.content.size();
            data_lru_.splice(data_lru_.begin(), data_lru_, it->second.lru_it);
        } else {
            data_lru_.push_front(path);
            const size_t add_sz = content.size();
            data_[path] = {std::move(content), data_lru_.begin(), now};
            cur += add_sz;
        }
        while (cur > data_max_bytes && !data_lru_.empty()) {
            std::string victim = data_lru_.back();
            data_lru_.pop_back();
            auto vit = data_.find(victim);
            if (vit != data_.end()) {
                cur = (cur >= vit->second.content.size()) ? (cur - vit->second.content.size()) : 0;
                data_.erase(vit);
                l1_evictions_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        data_bytes_.store(cur, std::memory_order_relaxed);
    }

    std::shared_ptr<void> erase_locked(const std::string &path) {
        std::shared_ptr<void> doomed;
        auto mit = meta_.find(path);
        if (mit != meta_.end()) {
            meta_lru_.erase(mit->second.lru_it);
            meta_.erase(mit);
        }
        auto hit = handles_.find(path);
        if (hit != handles_.end()) {
            handles_lru_.erase(hit->second.lru_it);
            doomed = std::move(hit->second.handle);
            handles_.erase(hit);
        }
        auto dit = data_.find(path);
        if (dit != data_.end()) {
            data_lru_.erase(dit->second.lru_it);
            const size_t cur = data_bytes_.load(std::memory_order_relaxed);
            const size_t sz = dit->second.content.size();
            data_bytes_.store(cur >= sz ? cur - sz : 0, std::memory_order_relaxed);
            data_.erase(dit);
        }
        return doomed;
    }
};
