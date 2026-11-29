/**
 * @file dwarfs_cache.h
 *
 * DwarFS 缓存层 — 为 ProjFS provider 消除重复的 dwarfs API 调用。
 *
 * 缓存三层：
 *   1. metadata cache:  path -> dwarfs_stat_t      (LRU)
 *   2. handle cache:    path -> dwarfs_file_t*     (LRU, 保持打开)
 *   3. data cache:      path -> 完整文件内容       (LRU + 总大小上限)
 *
 * 设计要点：
 *   - 模板化：通过函数指针注入 dwarfs.dll 的 API（与 provider 解耦）
 *   - LRU：简单双向链表 + unordered_map（O(1) 访问/淘汰）
 *   - 线程安全：provider 回调可能是多线程的，需要互斥锁
 *   - 缓存数据所有权：handle cache 负责关闭句柄，data cache 负责释放内存
 *
 * 用法：
 *   DwarfsCache cache;
 *   cache.init(open_fn, close_fn, stat_fn, open_file_fn, read_fn, close_file_fn);
 *   ...
 *   auto st = cache.stat("/path");        // 优先 metadata cache
 *   cache.read("/path", buf, len, off);   // 优先 data cache
 *   cache.invalidate("/path");            // 文件变化时失效
 */

#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <list>
#include <mutex>
#include <memory>
#include <atomic>
#include <cstring>

// ------------------------------------------------------------------
// 与 dwarfs.dll 交互的最小接口（函数指针注入）
// 存储为 void*（原始函数地址），使用时 reinterpret_cast 到具体签名
// ------------------------------------------------------------------
struct DwarfsApi {
    void *open = nullptr;         // void* (*)(const wchar_t*)
    void *close = nullptr;        // void   (*)(void*)
    void *stat = nullptr;         // int    (*)(void*, const char*, void*)
    void *open_file = nullptr;    // void*  (*)(void*, const char*)
    void *read = nullptr;         // int64_t(*)(void*, char*, uint64_t, uint64_t)
    void *close_file = nullptr;   // void   (*)(void*)
};

// ------------------------------------------------------------------
// dwarfs_stat_t 镜像（与 wrap_dwarfs.h 一致）
// ------------------------------------------------------------------
struct DwarfsStat {
    uint64_t size;
    uint64_t ino;
    uint32_t mode;
    uint32_t type;    // DWARFS_FILE=0100000, DWARFS_DIR=0040000
    int64_t  mtime;
};

// ------------------------------------------------------------------
// 缓存层
// ------------------------------------------------------------------
class DwarfsCache {
public:
    // 配置
    size_t meta_capacity    = 65536;   // metadata 条目上限
    size_t handle_capacity  = 512;     // 句柄上限
    size_t data_max_bytes   = 512 * 1024 * 1024;  // data cache 总大小上限 (512MB)
    size_t data_max_per_file = 64 * 1024 * 1024;  // 单文件缓存上限 (64MB)

    void init(DwarfsApi api, void *fs) {
        api_ = api;
        fs_ = fs;
    }

    // --------------------------------------------------------------
    // stat：优先 metadata cache
    // --------------------------------------------------------------
    int stat(const std::string &path, DwarfsStat *out) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = meta_.find(path);
            if (it != meta_.end()) {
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
            put_meta_locked(path, st);
        }
        return 0;
    }

    // --------------------------------------------------------------
    // read：优先 data cache，其次 dwarfs 直读（锁外并行）
    // 锁只在访问缓存结构时持有；dwarfs 读操作（open/read/close）在锁外
    // --------------------------------------------------------------
    int64_t read(const std::string &path, char *buf, uint64_t size, uint64_t offset) {
        // 1. data cache 命中（整文件缓存）—— 锁内
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto dit = data_.find(path);
            if (dit != data_.end()) {
                data_lru_.splice(data_lru_.begin(), data_lru_, dit->second.lru_it);
                const std::vector<char> &content = dit->second.content;
                if (offset >= content.size()) return 0;
                uint64_t n = std::min<uint64_t>(size, content.size() - offset);
                memcpy(buf, content.data() + offset, n);
                return (int64_t)n;
            }
        }

        // 2. 锁外：dwarfs 实际读取（open/read/close，可并行）
        //    先取 stat（metadata cache 优先，miss 在锁外调 dwarfs）
        DwarfsStat st{};
        if (stat(path, &st) != 0) {
            return -1;
        }

        bool cacheable = (st.type == 0100000 &&
                          st.size > 0 && st.size <= data_max_per_file);
        if (!cacheable || data_max_bytes == 0) {
            // 大文件/目录：优先 handle cache（shared_ptr 保护生命周期，防并发淘汰 UAF）
            std::shared_ptr<void> fh_guard;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto hit = handles_.find(path);
                if (hit != handles_.end()) {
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
            }
            return reinterpret_cast<int64_t (*)(void *, char *, uint64_t, uint64_t)>(api_.read)(
                fh_guard.get(), buf, size, offset);
        }

        // 3. 小文件：整文件循环读入（锁外，并行；循环补齐短读）
        std::vector<char> content((size_t)st.size);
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
            memcpy(buf, content.data() + offset, resp_n);
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (data_bytes_.load(std::memory_order_relaxed) + st.size <= data_max_bytes)
                put_data_locked(path, std::move(content));
            // 容量满则不缓存（content 自动释放）
        }
        return (int64_t)resp_n;
    }

    // --------------------------------------------------------------
    // 缓存句柄（供重复读同一文件时保持打开；open/close 均在锁外）
    // --------------------------------------------------------------
    void cache_handle(const std::string &path) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (handles_.find(path) != handles_.end()) return;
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
            } else {
                put_handle_locked(path, std::move(fh_guard), evicted);
            }
        }
    }

    // --------------------------------------------------------------
    // 失效（文件变化/删除时调用）
    // --------------------------------------------------------------
    void invalidate(const std::string &path) {
        std::shared_ptr<void> doomed;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            doomed = erase_locked(path);
        }
    }

    void clear() {
        std::vector<std::shared_ptr<void>> doomed;
        {
            std::lock_guard<std::mutex> lk(mtx_);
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
    }

    size_t data_bytes() const { return data_bytes_.load(std::memory_order_relaxed); }

private:
    DwarfsApi api_;
    void *fs_ = nullptr;

    // metadata LRU
    struct MetaEntry {
        DwarfsStat st;
        std::list<std::string>::iterator lru_it;
    };
    std::unordered_map<std::string, MetaEntry> meta_;
    std::list<std::string> meta_lru_;

    // handle LRU
    struct HandleEntry {
        std::shared_ptr<void> handle;
        std::list<std::string>::iterator lru_it;
    };
    std::unordered_map<std::string, HandleEntry> handles_;
    std::list<std::string> handles_lru_;

    // data LRU
    struct DataEntry {
        std::vector<char> content;
        std::list<std::string>::iterator lru_it;
    };
    std::unordered_map<std::string, DataEntry> data_;
    std::list<std::string> data_lru_;
    std::atomic<size_t> data_bytes_{0};

    std::mutex mtx_;

    void put_meta_locked(const std::string &path, const DwarfsStat &st) {
        auto it = meta_.find(path);
        if (it != meta_.end()) {
            it->second.st = st;
            meta_lru_.splice(meta_lru_.begin(), meta_lru_, it->second.lru_it);
            return;
        }
        meta_lru_.push_front(path);
        meta_[path] = {st, meta_lru_.begin()};
        while (meta_.size() > meta_capacity) {
            std::string victim = meta_lru_.back();
            meta_lru_.pop_back();
            meta_.erase(victim);
        }
    }

    void put_handle_locked(const std::string &path, std::shared_ptr<void> fh,
                           std::vector<std::shared_ptr<void>> &evicted) {
        handles_lru_.push_front(path);
        handles_[path] = {std::move(fh), handles_lru_.begin()};
        while (handles_.size() > handle_capacity) {
            std::string victim = handles_lru_.back();
            handles_lru_.pop_back();
            auto vit = handles_.find(victim);
            if (vit != handles_.end()) {
                evicted.push_back(std::move(vit->second.handle));
                handles_.erase(vit);
            }
        }
    }

    void put_data_locked(const std::string &path, std::vector<char> &&content) {
        size_t cur = data_bytes_.load(std::memory_order_relaxed);
        auto it = data_.find(path);
        if (it != data_.end()) {
            cur -= it->second.content.size();
            it->second.content = std::move(content);
            cur += it->second.content.size();
            data_bytes_.store(cur, std::memory_order_relaxed);
            data_lru_.splice(data_lru_.begin(), data_lru_, it->second.lru_it);
            return;
        }
        data_lru_.push_front(path);
        data_[path] = {std::move(content), data_lru_.begin()};
        cur += data_[path].content.size();
        while (cur > data_max_bytes && !data_lru_.empty()) {
            std::string victim = data_lru_.back();
            data_lru_.pop_back();
            auto vit = data_.find(victim);
            if (vit != data_.end()) {
                cur -= vit->second.content.size();
                data_.erase(vit);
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
