#include "ntfs_block_io.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unordered_map>

#ifndef __timespec_defined
#define __timespec_defined 1
#endif

extern "C" {
#include "config.h"
#include "ntfs-3g/types.h"
#include "ntfs-3g/device.h"
#include "ntfs-3g/device_io.h"
}

namespace {

struct PortRegistry {
    std::mutex mu;
    std::atomic<uint64_t> next_id{1};
    std::unordered_map<std::string, std::shared_ptr<unionfs_backends::BlockImagePort>> ports;
};

PortRegistry &registry() {
    static PortRegistry r;
    return r;
}

struct NtfsPortState {
    std::shared_ptr<unionfs_backends::BlockImagePort> port;
    s64 pos = 0;
};

int block_open(struct ntfs_device *dev, int flags) {
    if (!dev || !dev->d_name) {
        errno = EINVAL;
        return -1;
    }
    std::shared_ptr<unionfs_backends::BlockImagePort> port;
    {
        auto &reg = registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.ports.find(dev->d_name);
        if (it == reg.ports.end()) {
            errno = ENOENT;
            return -1;
        }
        port = it->second;
    }
    if (!port || !port->is_open()) {
        errno = EIO;
        return -1;
    }
    if ((flags & O_ACCMODE) != O_RDONLY && port->is_readonly()) {
        errno = EROFS;
        return -1;
    }
    auto *st = new NtfsPortState{std::move(port), 0};
    dev->d_private = st;
    NDevSetOpen(dev);
    if ((flags & O_ACCMODE) == O_RDONLY || st->port->is_readonly())
        NDevSetReadOnly(dev);
    return 0;
}

int block_close(struct ntfs_device *dev) {
    if (!dev || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    auto *st = static_cast<NtfsPortState *>(dev->d_private);
    if (st) {
        if (st->port && !st->port->is_readonly())
            st->port->flush();
        delete st;
        dev->d_private = nullptr;
    }
    NDevClearOpen(dev);
    return 0;
}

s64 block_seek(struct ntfs_device *dev, s64 offset, int whence) {
    auto *st = dev ? static_cast<NtfsPortState *>(dev->d_private) : nullptr;
    if (!st || !st->port) {
        errno = EBADF;
        return -1;
    }
    const s64 sz = static_cast<s64>(st->port->size());
    s64 target = 0;
    if (whence == SEEK_SET)
        target = offset;
    else if (whence == SEEK_CUR)
        target = st->pos + offset;
    else if (whence == SEEK_END)
        target = sz + offset;
    else {
        errno = EINVAL;
        return -1;
    }
    if (target < 0) {
        errno = EINVAL;
        return -1;
    }
    st->pos = target;
    return target;
}

s64 block_pread(struct ntfs_device *dev, void *buf, s64 count, s64 offset) {
    auto *st = dev ? static_cast<NtfsPortState *>(dev->d_private) : nullptr;
    if (!st || !st->port || offset < 0 || count < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count == 0)
        return 0;
    const uint64_t total = st->port->size();
    if (static_cast<uint64_t>(offset) >= total)
        return 0;
    uint64_t avail = total - static_cast<uint64_t>(offset);
    size_t to_read = static_cast<size_t>(
        static_cast<uint64_t>(count) < avail ? static_cast<uint64_t>(count) : avail);
    if (!st->port->pread(buf, to_read, static_cast<uint64_t>(offset))) {
        errno = EIO;
        return -1;
    }
    return static_cast<s64>(to_read);
}

s64 block_pwrite(struct ntfs_device *dev, const void *buf, s64 count, s64 offset) {
    auto *st = dev ? static_cast<NtfsPortState *>(dev->d_private) : nullptr;
    if (!st || !st->port || offset < 0 || count < 0) {
        errno = EINVAL;
        return -1;
    }
    if (st->port->is_readonly() || NDevReadOnly(dev)) {
        errno = EROFS;
        return -1;
    }
    if (count == 0)
        return 0;
    if (!st->port->pwrite(buf, static_cast<size_t>(count), static_cast<uint64_t>(offset))) {
        errno = EIO;
        return -1;
    }
    NDevSetDirty(dev);
    return count;
}

s64 block_read(struct ntfs_device *dev, void *buf, s64 count) {
    auto *st = dev ? static_cast<NtfsPortState *>(dev->d_private) : nullptr;
    if (!st) {
        errno = EBADF;
        return -1;
    }
    s64 n = block_pread(dev, buf, count, st->pos);
    if (n > 0)
        st->pos += n;
    return n;
}

s64 block_write(struct ntfs_device *dev, const void *buf, s64 count) {
    auto *st = dev ? static_cast<NtfsPortState *>(dev->d_private) : nullptr;
    if (!st) {
        errno = EBADF;
        return -1;
    }
    s64 n = block_pwrite(dev, buf, count, st->pos);
    if (n > 0)
        st->pos += n;
    return n;
}

int block_sync(struct ntfs_device *dev) {
    auto *st = dev ? static_cast<NtfsPortState *>(dev->d_private) : nullptr;
    if (!st || !st->port) {
        errno = EBADF;
        return -1;
    }
    if (!st->port->is_readonly() && !st->port->flush()) {
        errno = EIO;
        return -1;
    }
    NDevClearDirty(dev);
    return 0;
}

int block_stat(struct ntfs_device *dev, struct stat *buf) {
    auto *st = dev ? static_cast<NtfsPortState *>(dev->d_private) : nullptr;
    if (!st || !st->port || !buf) {
        errno = EINVAL;
        return -1;
    }
    std::memset(buf, 0, sizeof(*buf));
    buf->st_mode = S_IFREG | 0666;
    buf->st_size = static_cast<decltype(buf->st_size)>(st->port->size());
    return 0;
}

int block_ioctl(struct ntfs_device *dev, unsigned long request, void *argp) {
    (void)dev;
    (void)request;
    (void)argp;
    errno = ENOTSUP;
    return -1;
}

} // namespace

extern "C" {

struct ntfs_device_operations ntfs_device_win32_io_ops = {
    block_open,
    block_close,
    block_seek,
    block_read,
    block_write,
    block_pread,
    block_pwrite,
    block_sync,
    block_stat,
    block_ioctl,
};

} // extern "C"

namespace ntfs_backend {

std::string register_block_port(std::shared_ptr<unionfs_backends::BlockImagePort> port) {
    auto &reg = registry();
    uint64_t id = reg.next_id.fetch_add(1, std::memory_order_relaxed);
    std::string token = "ntfsport://" + std::to_string(id);
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.ports[token] = std::move(port);
    return token;
}

void unregister_block_port(const std::string &token) {
    auto &reg = registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.ports.erase(token);
}

} // namespace ntfs_backend
