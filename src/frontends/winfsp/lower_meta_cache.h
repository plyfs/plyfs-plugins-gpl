/**
 * @file lower_meta_cache.h
 *
 * PL01: 实例级、有界 LRU + 空闲 TTL 的 Lower 层元数据缓存（WinFsp 前端）。
 * 替代旧版无界全局静态 g_lower_meta_cache：
 *   - 按挂载实例隔离（嵌入 OverlayFsContext，卸载即释放，杜绝跨挂载串读与常驻泄漏）
 *   - 默认上限 65,536 条，LRU 淘汰
 *   - 支持空闲 TTL 裁剪
 *   - 不依赖 <winfsp/winfsp.h>，便于单元测试与多线程压测直接覆盖
 */

#pragma once

#include "../../vfsbridge/backend.h"
#include <chrono>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>

class LowerMetaLruCache {
public:
    static constexpr size_t kDefaultCapacity = 65536;

    explicit LowerMetaLruCache(size_t capacity = kDefaultCapacity)
        : capacity_(capacity) {}

    bool get(const std::wstring &path, FileStat *out) {
        if (!out) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(path);
        if (it == map_.end()) return false;
        it->second.last_access_ms = now_ms();
        lru_.splice(lru_.begin(), lru_, it->second.lru_it);
        *out = it->second.stat;
        return true;
    }

    void put(const std::wstring &path, const FileStat &st) {
        std::lock_guard<std::mutex> lk(mu_);
        if (capacity_ == 0) return;
        const uint64_t now = now_ms();
        auto it = map_.find(path);
        if (it != map_.end()) {
            it->second.stat = st;
            it->second.last_access_ms = now;
            lru_.splice(lru_.begin(), lru_, it->second.lru_it);
            return;
        }
        lru_.push_front(path);
        map_.emplace(path, Entry{st, lru_.begin(), now});
        while (map_.size() > capacity_ && !lru_.empty()) {
            const std::wstring victim = lru_.back();
            lru_.pop_back();
            map_.erase(victim);
        }
    }

    void invalidate(const std::wstring &path) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(path);
        if (it == map_.end()) return;
        lru_.erase(it->second.lru_it);
        map_.erase(it);
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        map_.clear();
        lru_.clear();
    }

    size_t trim_idle_ms(uint64_t idle_ms) {
        std::lock_guard<std::mutex> lk(mu_);
        if (idle_ms == 0) {
            const size_t n = map_.size();
            map_.clear();
            lru_.clear();
            return n;
        }
        const uint64_t now = now_ms();
        size_t evicted = 0;
        while (!lru_.empty()) {
            const std::wstring &victim = lru_.back();
            auto it = map_.find(victim);
            if (it == map_.end()) {
                lru_.pop_back();
                continue;
            }
            if (now >= it->second.last_access_ms &&
                (now - it->second.last_access_ms) >= idle_ms) {
                map_.erase(it);
                lru_.pop_back();
                ++evicted;
            } else {
                break;
            }
        }
        return evicted;
    }

    void set_capacity(size_t capacity) {
        std::lock_guard<std::mutex> lk(mu_);
        capacity_ = capacity;
        while (map_.size() > capacity_ && !lru_.empty()) {
            const std::wstring victim = lru_.back();
            lru_.pop_back();
            map_.erase(victim);
        }
    }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return map_.size();
    }

    size_t capacity() const {
        std::lock_guard<std::mutex> lk(mu_);
        return capacity_;
    }

private:
    struct Entry {
        FileStat stat{};
        std::list<std::wstring>::iterator lru_it;
        uint64_t last_access_ms = 0;
    };

    static uint64_t now_ms() noexcept {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    mutable std::mutex mu_;
    std::unordered_map<std::wstring, Entry> map_;
    std::list<std::wstring> lru_;
    size_t capacity_ = kDefaultCapacity;
};
