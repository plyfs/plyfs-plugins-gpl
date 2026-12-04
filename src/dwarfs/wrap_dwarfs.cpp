#define WRAP_DWARFS_BUILD
#include "wrap_dwarfs.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifdef ERROR
#undef ERROR
#endif
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/reader/filesystem_options.h>
#include <dwarfs/reader/cache_tidy_config.h>
#include <dwarfs/logger.h>
#include <dwarfs/os_access_generic.h>
#include <dwarfs/file_view.h>
#include <dwarfs/detail/file_view_impl.h>
#include <dwarfs/detail/file_segment_impl.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// using dwarfs::null_logger

namespace {

// 只读 section 保持到最后一个 file_view/segment 消亡；不借助源文件路径。
class SectionFileView final : public dwarfs::detail::file_view_impl,
                              public std::enable_shared_from_this<SectionFileView> {
public:
    SectionFileView(HANDLE source, uint64_t size) : size_(size) {
        if (!source || source == INVALID_HANDLE_VALUE || !size ||
            size > static_cast<uint64_t>(std::numeric_limits<dwarfs::file_size_t>::max()) ||
            size > static_cast<uint64_t>(std::numeric_limits<SIZE_T>::max()) ||
            !DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(),
                             &section_, FILE_MAP_READ, FALSE, 0)) {
            throw std::system_error(std::make_error_code(std::errc::invalid_argument));
        }
        bytes_ = static_cast<std::byte const*>(
            MapViewOfFile(section_, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(size)));
        if (!bytes_) {
            const DWORD code = GetLastError();
            CloseHandle(section_);
            section_ = nullptr;
            throw std::system_error(static_cast<int>(code), std::system_category());
        }
        extent_ = {dwarfs::extent_kind::data,
                   dwarfs::file_range{0, static_cast<dwarfs::file_size_t>(size_)}};
    }

    ~SectionFileView() override {
        if (bytes_) UnmapViewOfFile(bytes_);
        if (section_) CloseHandle(section_);
    }

    dwarfs::file_size_t size() const override {
        return static_cast<dwarfs::file_size_t>(size_);
    }
    std::filesystem::path const& path() const override { return path_; }
    dwarfs::file_segment segment_at(dwarfs::file_range range) const override;
    dwarfs::file_extents_iterable
    extents(std::optional<dwarfs::file_range> range) const override {
        if (range && !in_bounds(*range)) throw std::out_of_range("section range");
        return {shared_from_this(), std::span{&extent_, 1},
                range.value_or(dwarfs::file_range{0, size()})};
    }
    bool supports_raw_bytes() const noexcept override { return true; }
    std::span<std::byte const> raw_bytes() const override {
        return {bytes_, static_cast<size_t>(size_)};
    }
    void copy_bytes(void* dest, dwarfs::file_range range,
                    std::error_code& ec) const override {
        if (!in_bounds(range) || (!dest && range.size())) {
            ec = std::make_error_code(std::errc::result_out_of_range);
            return;
        }
        std::memcpy(dest, bytes_ + range.offset(),
                    static_cast<size_t>(range.size()));
        ec.clear();
    }
    size_t default_segment_size() const override { return 1024 * 1024; }
    void release_until(dwarfs::file_off_t, std::error_code& ec) const override {
        // 释放工作集由 Windows 管理；section 与 final pin 仍必须保持有效。
        ec.clear();
    }

    bool in_bounds(dwarfs::file_range range) const {
        return range.offset() >= 0 && range.size() >= 0 &&
               range.offset() <= size() && range.size() <= size() - range.offset();
    }
    std::byte const* bytes() const { return bytes_; }

private:
    HANDLE section_ = nullptr;
    std::byte const* bytes_ = nullptr;
    uint64_t size_;
    std::filesystem::path path_{L"verified-section.dwarfs"};
    dwarfs::detail::file_extent_info extent_{};
};

class SectionSegment final : public dwarfs::detail::file_segment_impl {
public:
    SectionSegment(std::shared_ptr<SectionFileView const> owner,
                   dwarfs::file_range range)
        : owner_(std::move(owner)), range_(range) {}
    dwarfs::file_off_t offset() const noexcept override { return range_.offset(); }
    dwarfs::file_size_t size() const noexcept override { return range_.size(); }
    dwarfs::file_range range() const noexcept override { return range_; }
    bool is_zero() const noexcept override { return false; }
    std::span<std::byte const> raw_bytes() const override {
        return {owner_->bytes() + range_.offset(), static_cast<size_t>(range_.size())};
    }
    void advise(dwarfs::io_advice, std::error_code& ec) const override { ec.clear(); }
    void lock(std::error_code& ec) const override {
        ec = std::make_error_code(std::errc::operation_not_supported);
    }
private:
    std::shared_ptr<SectionFileView const> owner_;
    dwarfs::file_range range_;
};

dwarfs::file_segment SectionFileView::segment_at(dwarfs::file_range range) const {
    if (!in_bounds(range)) throw std::out_of_range("section segment range");
    return dwarfs::file_segment{std::make_shared<SectionSegment>(shared_from_this(), range)};
}

struct ResolvedDwarfsCachePolicy {
    dwarfs::reader::filesystem_options fs_opts;
    uint64_t idle_ttl_sec = 180;
    uint32_t num_workers = 2;
    bool use_mmap = true;
};

static uint64_t steady_now_ms() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

static uint64_t detect_host_ram_mb(uint64_t* avail_mb_out = nullptr) noexcept {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        if (avail_mb_out) *avail_mb_out = static_cast<uint64_t>(ms.ullAvailPhys >> 20);
        return static_cast<uint64_t>(ms.ullTotalPhys >> 20);
    }
    if (avail_mb_out) *avail_mb_out = 4096ULL;
    return 8192ULL;
}

static uint64_t default_adaptive_block_cache_mb() noexcept {
    uint64_t avail_mb = 0;
    const uint64_t ram_mb = detect_host_ram_mb(&avail_mb);
    // 目标占用约为物理内存的 1/16，按 64 MiB 四舍五入并夹紧在 [256, 2048] MiB：
    //   8 GB -> 512 MiB, 16 GB -> 1024 MiB, 32+ GB -> 2048 MiB；
    // 若开机/挂载瞬间可用物理内存极低（< 2 GiB），自动保守收敛，避免挤压系统。
    const uint64_t raw = ram_mb / 16ULL;
    const uint64_t aligned = ((raw + 32ULL) / 64ULL) * 64ULL;
    uint64_t target = std::clamp<uint64_t>(aligned, 256ULL, 2048ULL);
    if (avail_mb > 0 && avail_mb < 2048ULL) {
        const uint64_t safe_cap = ((avail_mb / 4ULL) / 64ULL) * 64ULL;
        target = std::clamp<uint64_t>(std::min<uint64_t>(target, safe_cap), 256ULL, 2048ULL);
    }
    return target;
}

// 零缺页 VirtualAlloc 块缓冲复用池：
// 活跃换块期把被淘汰的 4/16 MiB 已提交块缓存在用户态 free-list 中，下一次新块解压
// 纳秒级原地复用，消除频繁 VirtualAlloc/VirtualFree 触发的数千万次零页缺页中断与
// TLB Shootdown；全局空闲 TTL 或析构时调用 drain() 确定性 VirtualFree 归还 OS。
class BlockBufferPool {
public:
    explicit BlockBufferPool(size_t max_pool_bytes) noexcept
        : max_pool_bytes_(max_pool_bytes) {}

    ~BlockBufferPool() {
        drain(true);
    }

    void* acquire(size_t size) {
        alloc_calls_.fetch_add(1, std::memory_order_relaxed);
        alloc_bytes_total_.fetch_add(size, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = free_list_.size(); i > 0; --i) {
                const size_t idx = i - 1;
                if (free_list_[idx].size == size) {
                    void* ptr = free_list_[idx].ptr;
                    free_list_[idx] = free_list_.back();
                    free_list_.pop_back();
                    pooled_bytes_ = (pooled_bytes_ >= size) ? (pooled_bytes_ - size) : 0;
                    pooled_bytes_atomic_.store(pooled_bytes_, std::memory_order_relaxed);
                    pool_hits_.fetch_add(1, std::memory_order_relaxed);
                    active_bytes_.fetch_add(size, std::memory_order_relaxed);
                    return ptr;
                }
            }
        }
        void* ptr = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!ptr) {
            throw std::bad_alloc();
        }
        os_allocs_.fetch_add(1, std::memory_order_relaxed);
        active_bytes_.fetch_add(size, std::memory_order_relaxed);
        return ptr;
    }

    void release(void* ptr, size_t size) noexcept {
        if (!ptr) return;
        const uint64_t prev = active_bytes_.load(std::memory_order_relaxed);
        active_bytes_.store(prev >= size ? (prev - size) : 0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!draining_ && pooled_bytes_ + size <= max_pool_bytes_) {
                free_list_.push_back(Entry{ptr, size});
                pooled_bytes_ += size;
                pooled_bytes_atomic_.store(pooled_bytes_, std::memory_order_relaxed);
                return;
            }
        }
        VirtualFree(ptr, 0, MEM_RELEASE);
        os_frees_.fetch_add(1, std::memory_order_relaxed);
    }

    void drain(bool permanent = false) noexcept {
        std::vector<Entry> to_free;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (permanent) draining_ = true;
            to_free.swap(free_list_);
            pooled_bytes_ = 0;
            pooled_bytes_atomic_.store(0, std::memory_order_relaxed);
        }
        for (const auto& e : to_free) {
            if (e.ptr) {
                VirtualFree(e.ptr, 0, MEM_RELEASE);
                os_frees_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void fill_stats(dwarfs_stats_t* out) const noexcept {
        if (!out) return;
        out->block_alloc_calls = alloc_calls_.load(std::memory_order_relaxed);
        out->block_pool_hits = pool_hits_.load(std::memory_order_relaxed);
        out->block_os_allocs = os_allocs_.load(std::memory_order_relaxed);
        out->block_os_frees = os_frees_.load(std::memory_order_relaxed);
        out->block_alloc_bytes_total = alloc_bytes_total_.load(std::memory_order_relaxed);
        out->block_active_bytes = active_bytes_.load(std::memory_order_relaxed);
        out->block_pooled_bytes = pooled_bytes_atomic_.load(std::memory_order_relaxed);
    }

private:
    struct Entry {
        void* ptr = nullptr;
        size_t size = 0;
    };

    size_t max_pool_bytes_ = 0;
    std::mutex mu_;
    bool draining_ = false;
    std::vector<Entry> free_list_;
    size_t pooled_bytes_ = 0;

    std::atomic<uint64_t> alloc_calls_{0};
    std::atomic<uint64_t> pool_hits_{0};
    std::atomic<uint64_t> os_allocs_{0};
    std::atomic<uint64_t> os_frees_{0};
    std::atomic<uint64_t> alloc_bytes_total_{0};
    std::atomic<uint64_t> active_bytes_{0};
    std::atomic<uint64_t> pooled_bytes_atomic_{0};
};

class PooledMemoryMappingImpl final : public dwarfs::detail::memory_mapping_impl {
public:
    PooledMemoryMappingImpl(std::shared_ptr<BlockBufferPool> pool, void* ptr, size_t size) noexcept
        : pool_(std::move(pool)), ptr_(ptr), size_(size) {}

    ~PooledMemoryMappingImpl() override {
        if (pool_ && ptr_) {
            pool_->release(ptr_, size_);
        }
    }

    dwarfs::file_range range() const override {
        return dwarfs::file_range{0, static_cast<dwarfs::file_size_t>(size_)};
    }

    std::span<std::byte> mutable_span() override {
        return {static_cast<std::byte*>(ptr_), size_};
    }

    std::span<std::byte const> const_span() const override {
        return {static_cast<std::byte const*>(ptr_), size_};
    }

    void advise(dwarfs::io_advice, size_t, size_t,
                dwarfs::io_advice_range, std::error_code* ec) const override {
        if (ec) ec->clear();
    }

    void lock(size_t, size_t, std::error_code* ec) const override {
        if (ec) *ec = std::make_error_code(std::errc::operation_not_supported);
    }

private:
    std::shared_ptr<BlockBufferPool> pool_;
    void* ptr_ = nullptr;
    size_t size_ = 0;
};

class PooledOsAccess final : public dwarfs::os_access_generic {
public:
    explicit PooledOsAccess(std::shared_ptr<BlockBufferPool> pool)
        : pool_(std::move(pool)) {}

    dwarfs::memory_mapping map_empty(size_t size) const override {
        if (!pool_ || size == 0) {
            return dwarfs::os_access_generic::map_empty(size);
        }
        void* ptr = pool_->acquire(size);
        return dwarfs::memory_mapping{
            std::make_unique<PooledMemoryMappingImpl>(pool_, ptr, size)};
    }

private:
    std::shared_ptr<BlockBufferPool> pool_;
};

static uint32_t default_worker_count() noexcept {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const DWORD cpus = si.dwNumberOfProcessors;
    // 4 核 8 线程机器限制为 2 个解压线程，避免打满物理核心抢占前台游戏算力；
    // 12+ 线程机器放宽到 3–4 个解压线程，兼顾吞吐与响应。
    if (cpus <= 4) return 1;
    if (cpus <= 8) return 2;
    return static_cast<uint32_t>(std::clamp<uint64_t>(cpus / 4ULL, 2ULL, 4ULL));
}

static bool read_env_u64(const char* name, uint64_t* out) {
    char buf[64]{};
    const DWORD n = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
    if (n == 0 || n >= sizeof(buf)) return false;
    uint64_t val = 0;
    bool has_digit = false;
    for (DWORD i = 0; i < n; ++i) {
        const char ch = buf[i];
        if (ch == ' ' || ch == '\t') continue;
        if (ch < '0' || ch > '9') return false;
        has_digit = true;
        const uint64_t d = static_cast<uint64_t>(ch - '0');
        if (val > (UINT64_MAX - d) / 10ULL) return false;
        val = val * 10ULL + d;
    }
    if (!has_digit) return false;
    *out = val;
    return true;
}

static ResolvedDwarfsCachePolicy resolve_dwarfs_cache_policy() {
    ResolvedDwarfsCachePolicy pol;
    uint64_t cache_mb = default_adaptive_block_cache_mb();
    if (read_env_u64("PLYFS_DWARFS_BLOCK_CACHE_MB", &cache_mb)) {
        cache_mb = std::clamp<uint64_t>(cache_mb, 16ULL, 8192ULL);
    }
    pol.fs_opts.block_cache.max_bytes = static_cast<size_t>(cache_mb) << 20;

    uint64_t workers = default_worker_count();
    if (read_env_u64("PLYFS_DWARFS_WORKERS", &workers)) {
        workers = std::clamp<uint64_t>(workers, 1ULL, 16ULL);
    }
    pol.num_workers = static_cast<uint32_t>(workers);
    pol.fs_opts.block_cache.num_workers = static_cast<size_t>(workers);

    uint64_t ttl_sec = 180;
    if (read_env_u64("PLYFS_CACHE_IDLE_TTL_SEC", &ttl_sec)) {
        ttl_sec = std::min<uint64_t>(ttl_sec, 86400ULL);
    }
    pol.idle_ttl_sec = ttl_sec;

    bool use_mmap = true;
    char mode_buf[32]{};
    const DWORD mode_len = GetEnvironmentVariableA(
        "PLYFS_DWARFS_ALLOC_MODE", mode_buf, static_cast<DWORD>(sizeof(mode_buf)));
    if (mode_len > 0 && mode_len < sizeof(mode_buf)) {
        std::string mode(mode_buf, mode_len);
        for (char& ch : mode) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (mode == "malloc" || mode == "heap") {
            use_mmap = false;
        } else if (mode == "mmap" || mode == "virtual") {
            use_mmap = true;
        }
    }
    pol.use_mmap = use_mmap;
    pol.fs_opts.block_cache.allocation_mode = use_mmap
        ? dwarfs::reader::block_cache_allocation_mode::MMAP
        : dwarfs::reader::block_cache_allocation_mode::MALLOC;
    return pol;
}

} // namespace

struct dwarfs_fs {
    dwarfs::null_logger                          log;
    std::shared_ptr<BlockBufferPool>     block_pool;
    std::shared_ptr<dwarfs::os_access>   os;
    ResolvedDwarfsCachePolicy            cache_policy;
    dwarfs::reader::filesystem_v2        fs;
    mutable std::mutex                   err_mu;
    char                                 last_error[512]{};

    std::atomic<uint64_t>                read_calls{0};
    std::atomic<uint64_t>                read_bytes{0};

    // 全局空闲才触发块缓存回收：活跃读取期仅按 LRU 容量淘汰，不按单块时间强踢热块；
    // 整个挂载点连续无读超过 idle_ttl_sec 后，再短暂启用 EXPIRY_TIME 清空并归还 OS 内存。
    std::atomic<uint64_t>                last_read_ms{steady_now_ms()};
    std::atomic<uint64_t>                last_tidied_read_ms{0};
    std::atomic<bool>                    tidy_armed{false};
    std::mutex                           tidy_mu;
    std::mutex                           monitor_mu;
    std::condition_variable              monitor_cv;
    bool                                 monitor_stop = false;
    std::thread                          monitor_thread;

    void disarm_tidy() noexcept {
        std::lock_guard<std::mutex> lk(tidy_mu);
        if (!tidy_armed.load(std::memory_order_relaxed)) return;
        try {
            dwarfs::reader::cache_tidy_config off{};
            off.strategy = dwarfs::reader::cache_tidy_strategy::NONE;
            fs.set_cache_tidy_config(off);
        } catch (...) {}
        tidy_armed.store(false, std::memory_order_release);
        monitor_cv.notify_all();
    }

    void on_read() noexcept {
        last_read_ms.store(steady_now_ms(), std::memory_order_relaxed);
        if (tidy_armed.load(std::memory_order_acquire)) {
            disarm_tidy();
        }
    }

    // 仅在满足全局空闲条件（或 idle_sec == 0 强制清空）时执行一次短暂 tidy 扫除，
    // 扫除后恢复 NONE，避免空闲期后台定时线程持续空转。
    void sweep_if_idle(uint64_t idle_sec) {
        const uint64_t lr = last_read_ms.load(std::memory_order_relaxed);
        if (idle_sec > 0) {
            if (lr == last_tidied_read_ms.load(std::memory_order_relaxed)) {
                return;
            }
            const uint64_t now = steady_now_ms();
            if (now < lr || (now - lr) < idle_sec * 1000ULL) {
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lk(tidy_mu);
            if (idle_sec > 0) {
                const uint64_t cur_lr = last_read_ms.load(std::memory_order_relaxed);
                const uint64_t now = steady_now_ms();
                if (cur_lr != lr || now < cur_lr || (now - cur_lr) < idle_sec * 1000ULL) {
                    return;
                }
            }
            try {
                dwarfs::reader::cache_tidy_config sweep{};
                sweep.strategy = dwarfs::reader::cache_tidy_strategy::EXPIRY_TIME;
                sweep.interval = std::chrono::milliseconds(100);
                sweep.expiry_time = std::chrono::milliseconds(1);
                fs.set_cache_tidy_config(sweep);
                tidy_armed.store(true, std::memory_order_release);
            } catch (...) {
                return;
            }
        }

        // 锁外等待一个周期让 tidy_runner_ 完成清扫（可被析构或新读即时打断）
        {
            std::unique_lock<std::mutex> mlk(monitor_mu);
            monitor_cv.wait_for(mlk, std::chrono::milliseconds(160), [this] {
                return monitor_stop || !tidy_armed.load(std::memory_order_acquire);
            });
        }

        {
            std::lock_guard<std::mutex> lk(tidy_mu);
            if (tidy_armed.load(std::memory_order_relaxed)) {
                try {
                    dwarfs::reader::cache_tidy_config off{};
                    off.strategy = dwarfs::reader::cache_tidy_strategy::NONE;
                    fs.set_cache_tidy_config(off);
                } catch (...) {}
                tidy_armed.store(false, std::memory_order_release);
            }
            if (idle_sec == 0 || last_read_ms.load(std::memory_order_relaxed) == lr) {
                last_tidied_read_ms.store(last_read_ms.load(std::memory_order_relaxed),
                                          std::memory_order_relaxed);
                if (block_pool) {
                    block_pool->drain(false);
                }
            }
        }
    }

    void start_idle_monitor() {
        if (cache_policy.idle_ttl_sec == 0) return;
        const uint64_t check_sec = std::clamp<uint64_t>(
            cache_policy.idle_ttl_sec / 4ULL, 1ULL, 15ULL);
        monitor_thread = std::thread([this, check_sec]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (;;) {
                {
                    std::unique_lock<std::mutex> lk(monitor_mu);
                    if (monitor_cv.wait_for(lk, std::chrono::seconds(check_sec),
                                            [this] { return monitor_stop; })) {
                        break;
                    }
                }
                sweep_if_idle(cache_policy.idle_ttl_sec);
            }
        });
    }

    void stop_idle_monitor() noexcept {
        {
            std::lock_guard<std::mutex> lk(monitor_mu);
            monitor_stop = true;
        }
        monitor_cv.notify_all();
        if (monitor_thread.joinable()) {
            monitor_thread.join();
        }
        disarm_tidy();
    }

    static std::shared_ptr<BlockBufferPool> make_pool(const ResolvedDwarfsCachePolicy& pol) {
        if (!pol.use_mmap) return nullptr;
        const size_t pool_cap = std::clamp<size_t>(
            pol.fs_opts.block_cache.max_bytes / 4ULL,
            64ULL << 20,
            256ULL << 20);
        return std::make_shared<BlockBufferPool>(pool_cap);
    }

    static std::shared_ptr<dwarfs::os_access> make_os(const std::shared_ptr<BlockBufferPool>& pool) {
        if (pool) return std::make_shared<PooledOsAccess>(pool);
        return std::make_shared<dwarfs::os_access_generic>();
    }

    dwarfs_fs(const wchar_t* path, ResolvedDwarfsCachePolicy policy)
        : block_pool(make_pool(policy))
        , os(make_os(block_pool))
        , cache_policy(std::move(policy))
        , fs(log, *os, std::filesystem::path(path), cache_policy.fs_opts) {
        start_idle_monitor();
    }
    dwarfs_fs(dwarfs::file_view view, ResolvedDwarfsCachePolicy policy)
        : block_pool(make_pool(policy))
        , os(make_os(block_pool))
        , cache_policy(std::move(policy))
        , fs(log, *os, view, cache_policy.fs_opts) {
        start_idle_monitor();
    }
    ~dwarfs_fs() {
        stop_idle_monitor();
        if (block_pool) block_pool->drain(true);
    }
};

struct dwarfs_dir {
    dwarfs::reader::filesystem_v2 const*          fs;
    dwarfs::reader::directory_view                *view = nullptr;
    size_t                                         size;
    size_t                                         pos;
};

struct dwarfs_file {
    dwarfs_fs*                                    owner;
    dwarfs::reader::filesystem_v2 const*          fs;
    uint32_t                                      inode_num;
};

static void set_error(dwarfs_fs* fs, const char* msg) noexcept {
    if (!fs) return;
    std::lock_guard<std::mutex> lk(fs->err_mu);
    if (!msg) {
        fs->last_error[0] = '\0';
        return;
    }
    std::strncpy(fs->last_error, msg, sizeof(fs->last_error) - 1);
    fs->last_error[sizeof(fs->last_error) - 1] = '\0';
}

static auto get_inode(dwarfs_fs* fs, const char* path)
    -> std::optional<dwarfs::reader::inode_view>
{
    auto found = fs->fs.find(path);
    if (!found) return std::nullopt;
    return found->inode();
}

dwarfs_fs_t* dwarfs_open(const wchar_t* image_path) {
    if (!image_path || !image_path[0]) return nullptr;
    try { return new dwarfs_fs(image_path, resolve_dwarfs_cache_policy()); } catch (...) { return nullptr; }
}
dwarfs_fs_t* dwarfs_open_section(void* section_handle, uint64_t size) {
    try {
        auto mapping = std::make_shared<SectionFileView>(
            static_cast<HANDLE>(section_handle), size);
        return new dwarfs_fs(dwarfs::file_view{std::move(mapping)},
                             resolve_dwarfs_cache_policy());
    } catch (...) { return nullptr; }
}
void dwarfs_close(dwarfs_fs_t* fs) {
    try { delete fs; } catch (...) {}
}

int dwarfs_get_cache_config(dwarfs_fs_t* fs,
                            uint64_t* block_cache_max_bytes,
                            uint64_t* idle_ttl_sec,
                            int* alloc_mode_mmap) {
    if (!fs) return -1;
    if (block_cache_max_bytes) *block_cache_max_bytes = fs->cache_policy.fs_opts.block_cache.max_bytes;
    if (idle_ttl_sec) *idle_ttl_sec = fs->cache_policy.idle_ttl_sec;
    if (alloc_mode_mmap) *alloc_mode_mmap = fs->cache_policy.use_mmap ? 1 : 0;
    return 0;
}

int dwarfs_get_worker_count(dwarfs_fs_t* fs, uint32_t* num_workers) {
    if (!fs) return -1;
    if (num_workers) *num_workers = fs->cache_policy.num_workers;
    return 0;
}

int dwarfs_trim_idle(dwarfs_fs_t* fs, uint64_t idle_sec) {
    if (!fs) return -1;
    try {
        fs->sweep_if_idle(idle_sec);
        return 0;
    } catch (...) {
        return -1;
    }
}

int dwarfs_get_stats(dwarfs_fs_t* fs, dwarfs_stats_t* out) {
    if (!fs || !out) return -1;
    std::memset(out, 0, sizeof(*out));
    out->read_calls = fs->read_calls.load(std::memory_order_relaxed);
    out->read_bytes = fs->read_bytes.load(std::memory_order_relaxed);
    if (fs->block_pool) {
        fs->block_pool->fill_stats(out);
    }
    return 0;
}

int dwarfs_stat(dwarfs_fs_t* fs, const char* path, dwarfs_stat_t* out) {
    if (!fs || !path || !out) return -1;
    try {
        auto iv = get_inode(fs, path);
        if (!iv) { set_error(fs, "not found"); return -1; }
        std::error_code ec;
        auto st = fs->fs.getattr(*iv, ec);
        if (ec) { set_error(fs, ec.message().c_str()); return -1; }
        memset(out, 0, sizeof(*out));
        out->size  = static_cast<uint64_t>(st.size());
        out->ino   = st.ino_unchecked();
        out->mode  = st.mode_unchecked();
        out->mtime = st.mtime_unchecked();
        if (st.is_regular_file()) out->type = DWARFS_FILE;
        else if (st.is_directory()) out->type = DWARFS_DIR;
        else if (st.is_symlink())   out->type = DWARFS_SYMLINK;
        return 0;
    } catch (std::exception const& e) {
        set_error(fs, e.what()); return -1;
    } catch (...) {
        set_error(fs, "unknown exception"); return -1;
    }
}

const char* dwarfs_error(dwarfs_fs_t* fs) {
    if (!fs) return "";
    thread_local char tls_err[512];
    std::lock_guard<std::mutex> lk(fs->err_mu);
    std::memcpy(tls_err, fs->last_error, sizeof(tls_err));
    tls_err[sizeof(tls_err) - 1] = '\0';
    return tls_err;
}

dwarfs_dir_t* dwarfs_opendir(dwarfs_fs_t* fs, const char* path) {
    if (!fs || !path) return nullptr;
    try {
        auto iv = get_inode(fs, path);
        if (!iv) { set_error(fs, "dir not found"); return nullptr; }
        auto dirview = fs->fs.opendir(*iv);
        if (!dirview) { set_error(fs, "opendir failed"); return nullptr; }
        auto dir = std::make_unique<dwarfs_dir>();
        dir->fs   = &fs->fs;
        dir->view = new dwarfs::reader::directory_view(std::move(*dirview));
        dir->size = fs->fs.dirsize(*dir->view);
        dir->pos  = 0;
        return dir.release();
    } catch (std::exception const& e) {
        set_error(fs, e.what()); return nullptr;
    } catch (...) {
        set_error(fs, "unknown exception"); return nullptr;
    }
}

int dwarfs_readdir(dwarfs_dir_t* dir, dwarfs_dirent_t* entry) {
    if (!dir || !dir->fs || !dir->view || !entry) return -1;
    try {
        if (dir->pos >= dir->size) return 0;
        auto dev = dir->fs->readdir(*dir->view, dir->pos);
        if (!dev) return -1;
        memset(entry, 0, sizeof(*entry));
        std::string name = dev->name();
        if (name.size() >= sizeof(entry->name)) return -1;
        std::memcpy(entry->name, name.data(), name.size());
        entry->name[name.size()] = '\0';
        auto iv = dev->inode();
        std::error_code ec;
        auto st = dir->fs->getattr(iv, ec);
        if (!ec) {
            entry->stat.size  = static_cast<uint64_t>(st.size());
            entry->stat.ino   = st.ino_unchecked();
            entry->stat.mode  = st.mode_unchecked();
            entry->stat.mtime = st.mtime_unchecked();
            if (st.is_regular_file()) entry->stat.type = DWARFS_FILE;
            else if (st.is_directory()) entry->stat.type = DWARFS_DIR;
            else if (st.is_symlink())   entry->stat.type = DWARFS_SYMLINK;
        }
        dir->pos++;
        return 1;
    } catch (...) {
        return -1;
    }
}

void dwarfs_closedir(dwarfs_dir_t* dir) {
    if (!dir) return;
    try { delete dir->view; delete dir; } catch (...) {}
}

dwarfs_file_t* dwarfs_open_file(dwarfs_fs_t* fs, const char* path) {
    if (!fs || !path) return nullptr;
    try {
        auto iv = get_inode(fs, path);
        if (!iv) { set_error(fs, "file not found"); return nullptr; }
        auto f = std::make_unique<dwarfs_file>();
        f->owner     = fs;
        f->fs        = &fs->fs;
        f->inode_num = iv->inode_num();
        return f.release();
    } catch (std::exception const& e) {
        set_error(fs, e.what()); return nullptr;
    } catch (...) {
        set_error(fs, "unknown exception"); return nullptr;
    }
}

int64_t dwarfs_read(dwarfs_file_t* f, char* buf, uint64_t size, uint64_t offset) {
    if (!f || !f->fs) return -1;
    if (size == 0) return 0;
    if (!buf) return -1;
    if (offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return -1;
    const uint64_t capped = std::min<uint64_t>(
        size, static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
    try {
        if (f->owner) f->owner->on_read();
        const int64_t n = static_cast<int64_t>(
            f->fs->read(f->inode_num, buf, static_cast<size_t>(capped),
                        static_cast<int64_t>(offset)));
        if (f->owner) {
            f->owner->read_calls.fetch_add(1, std::memory_order_relaxed);
            if (n > 0) {
                f->owner->read_bytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
            }
        }
        return n;
    } catch (...) { return -1; }
}

void dwarfs_close_file(dwarfs_file_t* f) {
    try { delete f; } catch (...) {}
}
