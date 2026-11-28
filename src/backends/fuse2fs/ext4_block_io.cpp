#include "ext4_block_io.h"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <mutex>
#include <objbase.h>
#include <sys/stat.h>
#include <unordered_map>

#define NO_INLINE_FUNCS 1
extern "C" {
#include "ext2fs/ext2_fs.h"
#include "ext2fs/ext2fs.h"
extern io_manager unix_io_manager;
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

struct Ext4ChannelPriv {
    std::shared_ptr<unionfs_backends::BlockImagePort> port;
    struct struct_io_stats stats{};
    bool readonly = false;
};

static errcode_t port_open(const char *name, int flags, io_channel *channel) {
    if (!name || !channel)
        return EXT2_ET_INVALID_ARGUMENT;
    *channel = nullptr;

    std::shared_ptr<unionfs_backends::BlockImagePort> port;
    {
        auto &reg = registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.ports.find(name);
        if (it == reg.ports.end())
            return ENOENT;
        port = it->second;
    }
    if (!port || !port->is_open())
        return EIO;

    const bool req_rw = (flags & IO_FLAG_RW) != 0;
    if (req_rw && port->is_readonly())
        return EROFS;

    io_channel io = nullptr;
    errcode_t retval = ext2fs_get_mem(sizeof(struct struct_io_channel), &io);
    if (retval)
        return retval;
    std::memset(io, 0, sizeof(struct struct_io_channel));
    io->magic = EXT2_ET_MAGIC_IO_CHANNEL;
    io->manager = unix_io_manager;
    retval = ext2fs_get_mem(std::strlen(name) + 1, &io->name);
    if (retval) {
        ext2fs_free_mem(&io);
        return retval;
    }
    std::strcpy(io->name, name);
    io->block_size = 1024;
    io->refcount = 1;

    auto *priv = new Ext4ChannelPriv();
    priv->port = std::move(port);
    priv->readonly = !req_rw || priv->port->is_readonly();
    priv->stats.num_fields = 2;
    io->private_data = priv;
    *channel = io;
    return 0;
}

static errcode_t port_close(io_channel channel) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    if (--channel->refcount > 0)
        return 0;
    auto *priv = static_cast<Ext4ChannelPriv *>(channel->private_data);
    if (priv) {
        if (priv->port && !priv->readonly)
            priv->port->flush();
        delete priv;
        channel->private_data = nullptr;
    }
    if (channel->name)
        ext2fs_free_mem(&channel->name);
    ext2fs_free_mem(&channel);
    return 0;
}

static errcode_t port_set_blksize(io_channel channel, int blksize) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    if (blksize <= 0)
        return EXT2_ET_INVALID_ARGUMENT;
    channel->block_size = blksize;
    return 0;
}

static errcode_t port_read_blk64(io_channel channel, unsigned long long block,
                                 int count, void *buf) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    auto *priv = static_cast<Ext4ChannelPriv *>(channel->private_data);
    if (!priv || !priv->port)
        return EBADF;
    size_t bytes = (count < 0)
        ? static_cast<size_t>(-count)
        : static_cast<size_t>(count) * static_cast<size_t>(channel->block_size);
    if (bytes == 0)
        return 0;
    uint64_t off = static_cast<uint64_t>(block) * static_cast<uint64_t>(channel->block_size);
    if (off + bytes > priv->port->size())
        return EXT2_ET_SHORT_READ;
    if (!priv->port->pread(buf, bytes, off))
        return EIO;
    priv->stats.bytes_read += bytes;
    return 0;
}

static errcode_t port_read_blk(io_channel channel, unsigned long block,
                               int count, void *buf) {
    return port_read_blk64(channel, static_cast<unsigned long long>(block), count, buf);
}

static errcode_t port_write_blk64(io_channel channel, unsigned long long block,
                                  int count, const void *buf) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    auto *priv = static_cast<Ext4ChannelPriv *>(channel->private_data);
    if (!priv || !priv->port)
        return EBADF;
    if (priv->readonly)
        return EROFS;
    size_t bytes = (count < 0)
        ? static_cast<size_t>(-count)
        : static_cast<size_t>(count) * static_cast<size_t>(channel->block_size);
    if (bytes == 0)
        return 0;
    uint64_t off = static_cast<uint64_t>(block) * static_cast<uint64_t>(channel->block_size);
    if (off + bytes > priv->port->size())
        return EXT2_ET_SHORT_WRITE;
    if (!priv->port->pwrite(buf, bytes, off))
        return EIO;
    priv->stats.bytes_written += bytes;
    return 0;
}

static errcode_t port_write_blk(io_channel channel, unsigned long block,
                                int count, const void *buf) {
    return port_write_blk64(channel, static_cast<unsigned long long>(block), count, buf);
}

static errcode_t port_flush(io_channel channel) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    auto *priv = static_cast<Ext4ChannelPriv *>(channel->private_data);
    if (!priv || !priv->port)
        return EBADF;
    if (!priv->readonly && !priv->port->flush())
        return EIO;
    return 0;
}

static errcode_t port_write_byte(io_channel channel, unsigned long offset,
                                 int count, const void *data) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    auto *priv = static_cast<Ext4ChannelPriv *>(channel->private_data);
    if (!priv || !priv->port)
        return EBADF;
    if (priv->readonly)
        return EROFS;
    if (count <= 0)
        return 0;
    if (!priv->port->pwrite(data, static_cast<size_t>(count), static_cast<uint64_t>(offset)))
        return EIO;
    priv->stats.bytes_written += static_cast<unsigned long long>(count);
    return 0;
}

static errcode_t port_set_option(io_channel channel, const char *option, const char *arg) {
    (void)channel;
    (void)option;
    (void)arg;
    return 0;
}

static errcode_t port_get_stats(io_channel channel, io_stats *stats) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    auto *priv = static_cast<Ext4ChannelPriv *>(channel->private_data);
    if (!priv || !stats)
        return EXT2_ET_INVALID_ARGUMENT;
    *stats = &priv->stats;
    return 0;
}

static errcode_t port_discard(io_channel channel, unsigned long long block,
                              unsigned long long count) {
    (void)channel;
    (void)block;
    (void)count;
    return 0;
}

static errcode_t port_cache_readahead(io_channel channel, unsigned long long block,
                                      unsigned long long count) {
    (void)channel;
    (void)block;
    (void)count;
    return 0;
}

static errcode_t port_zeroout(io_channel channel, unsigned long long block,
                              unsigned long long count) {
    if (!channel || channel->magic != EXT2_ET_MAGIC_IO_CHANNEL)
        return EXT2_ET_MAGIC_IO_CHANNEL;
    auto *priv = static_cast<Ext4ChannelPriv *>(channel->private_data);
    if (!priv || !priv->port)
        return EBADF;
    if (priv->readonly)
        return EROFS;
    uint8_t zero[4096] = {};
    uint64_t total = count * static_cast<uint64_t>(channel->block_size);
    uint64_t off = block * static_cast<uint64_t>(channel->block_size);
    while (total > 0) {
        size_t chunk = total > sizeof(zero) ? sizeof(zero) : static_cast<size_t>(total);
        if (!priv->port->pwrite(zero, chunk, off))
            return EIO;
        off += chunk;
        total -= chunk;
    }
    return 0;
}

} // namespace

extern "C" {

static struct struct_io_manager struct_port_io_manager = {
    EXT2_ET_MAGIC_IO_MANAGER,
    "FastFS BlockImagePort I/O Manager",
    port_open,
    port_close,
    port_set_blksize,
    port_read_blk,
    port_write_blk,
    port_flush,
    port_write_byte,
    port_set_option,
    port_get_stats,
    port_read_blk64,
    port_write_blk64,
    port_discard,
    port_cache_readahead,
    port_zeroout,
    {0}
};

io_manager unix_io_manager = &struct_port_io_manager;

int ext2fs_open_file(const char *pathname, int flags, mode_t mode) {
    if (!pathname) {
        errno = EINVAL;
        return -1;
    }
    return _open(pathname, flags | _O_BINARY, static_cast<int>(mode));
}

int ext2fs_fstat(int fd, ext2fs_struct_stat *buf) {
    if (!buf) {
        errno = EINVAL;
        return -1;
    }
    struct _stat64 st{};
    if (_fstat64(fd, &st) != 0)
        return -1;
    std::memset(buf, 0, sizeof(*buf));
    buf->st_dev = st.st_dev;
    buf->st_ino = st.st_ino;
    buf->st_mode = st.st_mode;
    buf->st_nlink = st.st_nlink;
    buf->st_uid = st.st_uid;
    buf->st_gid = st.st_gid;
    buf->st_rdev = st.st_rdev;
    buf->st_size = st.st_size;
    buf->st_atime = st.st_atime;
    buf->st_mtime = st.st_mtime;
    buf->st_ctime = st.st_ctime;
    return 0;
}

void uuid_generate(unsigned char out[16]) {
    GUID guid{};
    if (SUCCEEDED(CoCreateGuid(&guid))) {
        std::memcpy(out, &guid, 16);
    } else {
        std::memset(out, 0, 16);
    }
    out[6] = (out[6] & 0x0F) | 0x40;
    out[8] = (out[8] & 0x3F) | 0x80;
}

errcode_t ext2fs_check_ext3_journal(ext2_filsys fs) {
    if (!fs || !fs->super)
        return EXT2_ET_INVALID_ARGUMENT;
    return 0;
}

errcode_t ext2fs_run_ext3_journal(ext2_filsys *fs) {
    if (!fs || !*fs || !(*fs)->super)
        return EXT2_ET_INVALID_ARGUMENT;
    return EXT2_ET_UNSUPP_FEATURE;
}

} // extern "C"

namespace fuse2fs_backend {

std::string register_block_port(std::shared_ptr<unionfs_backends::BlockImagePort> port) {
    auto &reg = registry();
    uint64_t id = reg.next_id.fetch_add(1, std::memory_order_relaxed);
    std::string token = "ext4port://" + std::to_string(id);
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.ports[token] = std::move(port);
    return token;
}

void unregister_block_port(const std::string &token) {
    auto &reg = registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.ports.erase(token);
}

bool query_block_port_size(const char *token, uint64_t *size_out) {
    if (!token || !size_out)
        return false;
    auto &reg = registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.ports.find(token);
    if (it == reg.ports.end() || !it->second)
        return false;
    *size_out = it->second->size();
    return true;
}

} // namespace fuse2fs_backend
