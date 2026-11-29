#define WRAP_DWARFS_BUILD
#include "wrap_dwarfs.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifdef ERROR
#undef ERROR
#endif
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/logger.h>
#include <dwarfs/os_access_generic.h>
#include <dwarfs/file_view.h>
#include <dwarfs/detail/file_view_impl.h>
#include <dwarfs/detail/file_segment_impl.h>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>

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

} // namespace

struct dwarfs_fs {
    dwarfs::null_logger                          log;
    std::shared_ptr<dwarfs::os_access>   os;
    dwarfs::reader::filesystem_v2        fs;
    mutable std::mutex                   err_mu;
    char                                 last_error[512]{};
    dwarfs_fs(const wchar_t* path)
        : os(std::make_shared<dwarfs::os_access_generic>())
        , fs(log, *os, std::filesystem::path(path)) {}
    dwarfs_fs(dwarfs::file_view view)
        : os(std::make_shared<dwarfs::os_access_generic>())
        , fs(log, *os, view) {}
};

struct dwarfs_dir {
    dwarfs::reader::filesystem_v2 const*          fs;
    dwarfs::reader::directory_view                *view = nullptr;
    size_t                                         size;
    size_t                                         pos;
};

struct dwarfs_file {
    dwarfs::reader::filesystem_v2 const* fs;
    uint32_t                            inode_num;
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
    try { return new dwarfs_fs(image_path); } catch (...) { return nullptr; }
}
dwarfs_fs_t* dwarfs_open_section(void* section_handle, uint64_t size) {
    try {
        auto mapping = std::make_shared<SectionFileView>(
            static_cast<HANDLE>(section_handle), size);
        return new dwarfs_fs(dwarfs::file_view{std::move(mapping)});
    } catch (...) { return nullptr; }
}
void dwarfs_close(dwarfs_fs_t* fs) {
    try { delete fs; } catch (...) {}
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
        return static_cast<int64_t>(
            f->fs->read(f->inode_num, buf, static_cast<size_t>(capped),
                        static_cast<int64_t>(offset)));
    } catch (...) { return -1; }
}

void dwarfs_close_file(dwarfs_file_t* f) {
    try { delete f; } catch (...) {}
}
