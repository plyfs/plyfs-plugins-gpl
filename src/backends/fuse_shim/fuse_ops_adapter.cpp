#include "fuse_ops_adapter.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>

namespace {

thread_local plyfs_fuse_context g_tls_fuse_ctx{};

struct ContextGuard {
    plyfs_fuse_context prev;
    explicit ContextGuard(void *priv) : prev(g_tls_fuse_ctx) {
        g_tls_fuse_ctx = {};
        g_tls_fuse_ctx.private_data = priv;
    }
    ~ContextGuard() {
        g_tls_fuse_ctx = prev;
    }
};

void fill_posix_stat_from_c_stat(const struct stat &st, plyfs::PosixStat *out) noexcept {
    *out = {};
    out->ino = static_cast<uint64_t>(st.st_ino);
    out->mode = static_cast<uint32_t>(st.st_mode);
    out->nlink = static_cast<uint32_t>(st.st_nlink);
    out->uid = static_cast<uint32_t>(st.st_uid);
    out->gid = static_cast<uint32_t>(st.st_gid);
    out->is_dir = S_ISDIR(st.st_mode);
    out->is_symlink = ((st.st_mode & S_IFMT) == 0120000u);
    out->size = out->is_dir ? 0 : static_cast<uint64_t>(st.st_size);
    out->atime_ns = static_cast<int64_t>(st.st_atime) * 1000000000LL;
    out->mtime_ns = static_cast<int64_t>(st.st_mtime) * 1000000000LL;
    out->ctime_ns = static_cast<int64_t>(st.st_ctime) * 1000000000LL;
}

} // namespace

extern "C" struct plyfs_fuse_context *plyfs_fuse_get_context(void) {
    return &g_tls_fuse_ctx;
}

namespace fuse_shim {

FuseOpsAdapter::FuseOpsAdapter(plyfs_fuse_operations ops,
                               void *initial_user_data,
                               bool readonly,
                               std::string root_utf8)
    : ops_(ops),
      private_data_(initial_user_data),
      readonly_(readonly),
      root_utf8_(std::move(root_utf8)) {
    if (ops_.init) {
        ContextGuard guard(private_data_);
        private_data_ = ops_.init(nullptr);
    }
}

FuseOpsAdapter::~FuseOpsAdapter() {
    std::lock_guard<std::mutex> lk(mu_);
    if (ops_.destroy) {
        ContextGuard guard(private_data_);
        ops_.destroy(private_data_);
    }
}

std::string FuseOpsAdapter::to_fuse_path(const char *rel) {
    if (!rel || rel[0] == '\0')
        return "/";
    std::string out;
    if (rel[0] != '/')
        out.push_back('/');
    out += rel;
    for (char &ch : out) {
        if (ch == '\\') ch = '/';
    }
    return out;
}

int FuseOpsAdapter::to_pos_errno(int rc) noexcept {
    if (rc == 0) return 0;
    return rc < 0 ? -rc : rc;
}

int FuseOpsAdapter::stat(const char *path, plyfs::PosixStat *out) {
    if (!ops_.getattr) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    const std::string fp = to_fuse_path(path);
    struct stat st{};
    const int rc = ops_.getattr(fp.c_str(), &st);
    if (rc != 0) return to_pos_errno(rc);
    if (out) fill_posix_stat_from_c_stat(st, out);
    return 0;
}

int FuseOpsAdapter::open(const char *path, bool writeable, void **fh_out) {
    if (writeable && readonly_) return EROFS;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    const std::string fp = to_fuse_path(path);

    auto *oh = new OpenHandle();
    oh->fuse_path = fp;
    oh->fi.flags = writeable ? O_RDWR : O_RDONLY;
    oh->fi.fh = 0;

    if (ops_.open) {
        const int rc = ops_.open(fp.c_str(), &oh->fi);
        if (rc != 0) {
            delete oh;
            return to_pos_errno(rc);
        }
    }
    *fh_out = oh;
    return 0;
}

int FuseOpsAdapter::create(const char *path, uint32_t mode, void **fh_out) {
    if (readonly_) return EROFS;
    if (!ops_.create) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    const std::string fp = to_fuse_path(path);

    auto *oh = new OpenHandle();
    oh->fuse_path = fp;
    oh->fi.flags = O_CREAT | O_RDWR;
    oh->fi.fh = 0;

    const int rc = ops_.create(fp.c_str(), mode, &oh->fi);
    if (rc != 0) {
        delete oh;
        return to_pos_errno(rc);
    }
    *fh_out = oh;
    return 0;
}

int FuseOpsAdapter::read(void *fh, void *buf, size_t size, uint64_t offset, size_t *bytes_read) {
    if (bytes_read) *bytes_read = 0;
    if (!ops_.read) return ENOTSUP;
    auto *oh = static_cast<OpenHandle *>(fh);
    if (!oh) return EBADF;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    const int rc = ops_.read(oh->fuse_path.c_str(), static_cast<char *>(buf),
                             size, static_cast<int64_t>(offset), &oh->fi);
    if (rc < 0) return -rc;
    if (bytes_read) *bytes_read = static_cast<size_t>(rc);
    return 0;
}

int FuseOpsAdapter::write(void *fh, const void *buf, size_t size, uint64_t offset, size_t *bytes_written) {
    if (bytes_written) *bytes_written = 0;
    if (readonly_) return EROFS;
    if (!ops_.write) return ENOTSUP;
    auto *oh = static_cast<OpenHandle *>(fh);
    if (!oh) return EBADF;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    const int rc = ops_.write(oh->fuse_path.c_str(), static_cast<const char *>(buf),
                              size, static_cast<int64_t>(offset), &oh->fi);
    if (rc < 0) return -rc;
    if (bytes_written) *bytes_written = static_cast<size_t>(rc);
    return 0;
}

int FuseOpsAdapter::close(void *fh) {
    auto *oh = static_cast<OpenHandle *>(fh);
    if (!oh) return 0;
    int rc = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (ops_.release) {
            ContextGuard guard(private_data_);
            rc = ops_.release(oh->fuse_path.c_str(), &oh->fi);
        }
    }
    delete oh;
    return to_pos_errno(rc);
}

int FuseOpsAdapter::readdir(const char *path, std::vector<plyfs::PosixDirEntry> *out) {
    if (!ops_.readdir) return ENOTSUP;
    out->clear();
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    const std::string fp = to_fuse_path(path);

    struct CollectCtx {
        FuseOpsAdapter *self;
        std::string parent_fuse_path;
        std::vector<plyfs::PosixDirEntry> *out;
    } cctx{this, fp, out};

    auto filler = [](void *buf, const char *name, const struct stat *stbuf, int64_t) -> int {
        if (!name || std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0)
            return 0;
        auto *ctx = static_cast<CollectCtx *>(buf);
        struct stat st{};
        if (stbuf) {
            st = *stbuf;
        } else if (ctx->self->ops_.getattr) {
            std::string child = ctx->parent_fuse_path;
            if (child.back() != '/') child.push_back('/');
            child += name;
            ctx->self->ops_.getattr(child.c_str(), &st);
        }
        plyfs::PosixDirEntry de;
        de.name = name;
        de.ino = static_cast<uint64_t>(st.st_ino);
        de.mode = static_cast<uint32_t>(st.st_mode);
        de.is_dir = S_ISDIR(st.st_mode);
        de.size = de.is_dir ? 0 : static_cast<uint64_t>(st.st_size);
        de.atime_ns = static_cast<int64_t>(st.st_atime) * 1000000000LL;
        de.mtime_ns = static_cast<int64_t>(st.st_mtime) * 1000000000LL;
        de.ctime_ns = static_cast<int64_t>(st.st_ctime) * 1000000000LL;
        ctx->out->push_back(std::move(de));
        return 0;
    };

    plyfs_fuse_file_info fi{};
    const int rc = ops_.readdir(fp.c_str(), &cctx, filler, 0, &fi);
    return to_pos_errno(rc);
}

int FuseOpsAdapter::mkdir(const char *path, uint32_t mode) {
    if (readonly_) return EROFS;
    if (!ops_.mkdir) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    return to_pos_errno(ops_.mkdir(to_fuse_path(path).c_str(), mode));
}

int FuseOpsAdapter::unlink(const char *path) {
    if (readonly_) return EROFS;
    if (!ops_.unlink) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    return to_pos_errno(ops_.unlink(to_fuse_path(path).c_str()));
}

int FuseOpsAdapter::rmdir(const char *path) {
    if (readonly_) return EROFS;
    if (!ops_.rmdir) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    return to_pos_errno(ops_.rmdir(to_fuse_path(path).c_str()));
}

int FuseOpsAdapter::rename(const char *from, const char *to) {
    if (readonly_) return EROFS;
    if (!ops_.rename) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    return to_pos_errno(ops_.rename(to_fuse_path(from).c_str(), to_fuse_path(to).c_str()));
}

int FuseOpsAdapter::truncate(const char *path, uint64_t size) {
    if (readonly_) return EROFS;
    if (!ops_.truncate) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    return to_pos_errno(ops_.truncate(to_fuse_path(path).c_str(), size));
}

int FuseOpsAdapter::link(const char *target, const char *linkpath) {
    if (readonly_) return EROFS;
    if (!ops_.link) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    return to_pos_errno(ops_.link(to_fuse_path(target).c_str(), to_fuse_path(linkpath).c_str()));
}

int FuseOpsAdapter::symlink(const char *target, const char *linkpath) {
    if (readonly_) return EROFS;
    if (!ops_.symlink) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    return to_pos_errno(ops_.symlink(target, to_fuse_path(linkpath).c_str()));
}

int FuseOpsAdapter::readlink(const char *path, std::string *target_out) {
    if (!ops_.readlink) return ENOTSUP;
    std::lock_guard<std::mutex> lk(mu_);
    ContextGuard guard(private_data_);
    char buf[4096] = {};
    const int rc = ops_.readlink(to_fuse_path(path).c_str(), buf, sizeof(buf));
    if (rc != 0) return to_pos_errno(rc);
    *target_out = buf;
    return 0;
}

} // namespace fuse_shim
