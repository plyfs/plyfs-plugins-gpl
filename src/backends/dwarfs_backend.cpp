#include "dwarfs_backend.h"
#include <cerrno>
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
static void to_dwarfs_path(const std::wstring &path, char *out, size_t out_size) {
    std::wstring norm = path;
    if (!norm.empty() && norm[0] == L'\\')
        norm = norm.substr(1);

    WideCharToMultiByte(CP_UTF8, 0, norm.c_str(), -1, out, (int)out_size, 0, 0);
    for (char *p = out; *p; ++p) {
        if (*p == '\\') *p = '/';
    }
    if (out[0] != '/') {
        size_t len = strlen(out);
        if (len + 1 < out_size) {
            memmove(out + 1, out, len + 1);
            out[0] = '/';
        }
    }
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

/// 枚举 parent 目录（空串 = 根），填充 dir_cache_；
/// 返回 name（大小写不敏感）在目录中的实际大小写，不存在返回空串。
std::wstring DwarfsBackend::find_child_case(const std::wstring &parent,
                                            const std::wstring &name) {
    std::wstring pkey = to_lower(parent);
    {
        std::shared_lock lk(cache_mutex_);
        auto it = dir_cache_.find(pkey);
        if (it != dir_cache_.end()) {
            auto jt = it->second.find(to_lower(name));
            return (jt != it->second.end()) ? jt->second : L"";
        }
    }

    // 缓存未命中：枚举整个目录（一次性填充，供后续兄弟路径复用）
    char utf8[1024];
    to_dwarfs_path(parent, utf8, sizeof(utf8));
    auto *dir = fp_opendir(fs_, utf8);

    std::unordered_map<std::wstring, std::wstring> entries;
    if (dir) {
        dwarfs_dirent_t entry;
        while (fp_readdir(dir, &entry) > 0) {
            wchar_t wname[512];
            MultiByteToWideChar(CP_UTF8, 0, entry.name, -1, wname, 512);
            entries.emplace(to_lower(wname), wname);
        }
        fp_closedir(dir);
    }

    std::wstring match;
    {
        std::unique_lock lk(cache_mutex_);
        dir_cache_[pkey] = entries;
        auto jt = entries.find(to_lower(name));
        if (jt != entries.end()) match = jt->second;
    }
    return match;
}

/// 将 Overlay 相对路径解析为镜像中的实际大小写路径（\ 分隔，相对根）。
/// 不存在返回空串；空路径（根）返回空串但视为存在。
std::wstring DwarfsBackend::resolve_case(const std::wstring &path) {
    if (path.empty()) return L"";

    // negative 缓存快查（确认不存在的路径）
    {
        std::shared_lock lk(cache_mutex_);
        if (neg_cache_.count(to_lower(path))) return L"";
    }

    // 逐组件解析，每级用父目录的条目映射做大小写不敏感匹配
    std::wstring resolved;
    size_t start = 0;
    for (;;) {
        size_t slash = path.find(L'\\', start);
        std::wstring comp = path.substr(
            start, (slash == std::wstring::npos) ? std::wstring::npos : slash - start);
        std::wstring actual = find_child_case(resolved, comp);
        if (actual.empty()) {
            std::unique_lock lk(cache_mutex_);
            neg_cache_.insert(to_lower(path));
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

bool DwarfsBackend::load_dll() {
    dll_ = LoadLibraryW(L"dwarfs.dll");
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
}

DwarfsBackend::DwarfsBackend(const std::wstring &image_path)
    : image_path_(image_path) {
    if (!load_dll()) return;
    fs_ = fp_open(image_path.c_str());
}

DwarfsBackend::DwarfsBackend(HANDLE verified_readonly_section, uint64_t size)
    : image_path_(L"<verified-section>") {
    if (!verified_readonly_section || verified_readonly_section == INVALID_HANDLE_VALUE ||
        !size || !load_dll()) return;
    // 同一 Base 可以同时存在于多个用户进程；整文件 data cache 默认 512 MiB/
    // Backend 且只在进程私有 heap 中，不能因共享压缩 section 就声称解码内容
    // 也已共享。共享模式暂不保留这些额外的私有整文件副本，等持久解码 CAS
    // 验收后再按对象域接入真正的共享 cache；路径式旧模式不改变。
    cache_.data_max_bytes = 0;
    // 不允许静默退回路径读取：共享域的源路径/权限可能与目标用户不同。
    if (!fp_open_section) { unload_dll(); return; }
    fs_ = fp_open_section(verified_readonly_section, size);
}

DwarfsBackend::~DwarfsBackend() {
    cache_.clear();   // 关闭所有缓存的 dwarfs 句柄
    unload_dll();
}

// 懒初始化三层缓存（首次 stat/open/read 时注入 dwarfs.dll 函数指针）
void DwarfsBackend::ensure_cache() {
    if (cache_ready_) return;
    DwarfsApi api;
    api.open       = reinterpret_cast<void *>(fp_open);
    api.close      = reinterpret_cast<void *>(fp_close);
    api.stat       = reinterpret_cast<void *>(fp_stat);
    api.open_file  = reinterpret_cast<void *>(fp_open_file);
    api.read       = reinterpret_cast<void *>(fp_read);
    api.close_file = reinterpret_cast<void *>(fp_close_file);
    cache_.init(api, fs_);
    cache_ready_ = true;
}

/* ----------------------------------------------------------------- */
/*  Backend interface                                                 */
/* ----------------------------------------------------------------- */

int DwarfsBackend::stat(const std::wstring &path, FileStat *out) {
    if (!fs_ || !fp_stat) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    char utf8[1024];
    to_dwarfs_path(resolved, utf8, sizeof(utf8));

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
    if (out->is_directory) out->attributes |= FILE_ATTRIBUTE_DIRECTORY;
    // dwarfs 只提供 mtime（Unix 秒数），转换为 Windows FILETIME
    out->last_write_time  = mtime_to_filetime(st.mtime);
    out->last_access_time = out->last_write_time;
    out->creation_time    = out->last_write_time;
    return 0;
}

int DwarfsBackend::open(const std::wstring &path, FileHandle *out, bool) {
    if (!fs_ || !fp_open_file) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    char utf8[1024];
    to_dwarfs_path(resolved, utf8, sizeof(utf8));

    // 目录：dwarfs 没有可用的目录文件句柄（readdir 走路径），
    // 返回 is_dir 标记句柄。只读后端的目录句柄不需要数据访问。
    dwarfs_stat_t st;
    if (fp_stat(fs_, utf8, &st) == 0 && st.type == DwarfsBackend::DWARFS_DIR) {
        auto *h = new FileHandleInternal{utf8, true};
        *out = h;
        return 0;
    }

    // 文件：惰性句柄（仅记录路径，实际读取由 DwarfsCache 管理）
    ensure_cache();
    *out = new FileHandleInternal{utf8, false};
    return 0;
}

int DwarfsBackend::read(FileHandle fh, void *buf, size_t size, uint64_t offset,
                        size_t *bytes_read) {
    auto *h = static_cast<FileHandleInternal*>(fh);
    if (!h || h->is_dir) return EIO;
    ensure_cache();
    int64_t n = cache_.read(h->path, static_cast<char*>(buf), size, offset);
    if (n < 0) return EIO;
    *bytes_read = static_cast<size_t>(n);
    return 0;
}

int DwarfsBackend::write(FileHandle, const void*, size_t, uint64_t, size_t*) { return EROFS; }

int DwarfsBackend::close(FileHandle fh) {
    // 惰性句柄：无 dwarfs_file* 可关（缓存负责关闭）；仅释放包装
    delete static_cast<FileHandleInternal*>(fh);
    return 0;
}

int DwarfsBackend::readdir(const std::wstring &path, std::vector<DirEntry> *out) {
    if (!fs_ || !fp_opendir) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return 0;
    char utf8[1024];
    to_dwarfs_path(resolved, utf8, sizeof(utf8));

    auto *dir = fp_opendir(fs_, utf8);
    if (!dir) return 0;

    dwarfs_dirent_t entry;
    while (fp_readdir(dir, &entry) > 0) {
        DirEntry de;
        wchar_t wname[512];
        MultiByteToWideChar(CP_UTF8, 0, entry.name, -1, wname, 512);
        de.name = wname;
        de.file_size = entry.stat.size;
        // 与 stat 一致：不呈现只读属性（见 stat 注释）
        de.attributes = FILE_ATTRIBUTE_NORMAL;
        if (entry.stat.type == DwarfsBackend::DWARFS_DIR)
            de.attributes |= FILE_ATTRIBUTE_DIRECTORY;
        de.last_write_time  = mtime_to_filetime(entry.stat.mtime);
        de.last_access_time = de.last_write_time;
        de.creation_time    = de.last_write_time;
        out->push_back(std::move(de));
    }
    fp_closedir(dir);
    return 0;
}

int DwarfsBackend::create(const std::wstring&, uint32_t, FileHandle*) { return EROFS; }
int DwarfsBackend::mkdir(const std::wstring&) { return EROFS; }
int DwarfsBackend::unlink(const std::wstring&) { return EROFS; }
int DwarfsBackend::rmdir(const std::wstring&) { return EROFS; }
int DwarfsBackend::rename(const std::wstring&, const std::wstring&) { return EROFS; }
