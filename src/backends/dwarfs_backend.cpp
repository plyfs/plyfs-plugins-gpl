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
static bool to_dwarfs_path(const std::wstring &path, std::string *out) {
    if (!out) return false;
    std::wstring norm = path;
    for (auto &ch : norm) {
        if (ch == L'/') ch = L'\\';
    }
    while (!norm.empty() && norm.front() == L'\\') {
        norm.erase(norm.begin());
    }
    while (!norm.empty() && norm.back() == L'\\') {
        norm.pop_back();
    }
    if (norm.empty()) {
        *out = "/";
        return true;
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, norm.data(), static_cast<int>(norm.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    std::string utf8(static_cast<size_t>(needed) + 1, '\0');
    utf8[0] = '/';
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, norm.data(), static_cast<int>(norm.size()),
        utf8.data() + 1, needed, nullptr, nullptr);
    if (written != needed) return false;
    for (size_t i = 1; i < utf8.size(); ++i) {
        if (utf8[i] == '\\') utf8[i] = '/';
    }
    *out = std::move(utf8);
    return true;
}

static bool utf8_to_wstring_checked(const char *src, std::wstring *out) {
    if (!src || !out) return false;
    const size_t slen = std::strlen(src);
    if (slen == 0) {
        out->clear();
        return true;
    }
    const int wlen = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(slen), nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring ws(static_cast<size_t>(wlen), L'\0');
    const int converted = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(slen), ws.data(), wlen);
    if (converted != wlen) return false;
    *out = std::move(ws);
    return true;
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
    std::string utf8;
    if (!to_dwarfs_path(parent, &utf8)) return L"";
    auto *dir = fp_opendir(fs_, utf8.c_str());
    if (!dir) return L"";

    std::unordered_map<std::wstring, std::wstring> entries;
    dwarfs_dirent_t entry;
    int rrc = 0;
    while ((rrc = fp_readdir(dir, &entry)) > 0) {
        std::wstring wname;
        if (!utf8_to_wstring_checked(entry.name, &wname)) continue;
        entries.emplace(to_lower(wname), std::move(wname));
    }
    fp_closedir(dir);
    if (rrc < 0) return L"";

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

    std::wstring norm = path;
    for (auto &ch : norm) {
        if (ch == L'/') ch = L'\\';
    }
    while (!norm.empty() && norm.front() == L'\\') norm.erase(norm.begin());
    while (!norm.empty() && norm.back() == L'\\') norm.pop_back();
    if (norm.empty()) return L"";

    const std::wstring norm_low = to_lower(norm);
    // negative 缓存快查（确认不存在的路径）
    {
        std::shared_lock lk(cache_mutex_);
        if (neg_cache_.count(norm_low)) return L"";
    }

    // 逐组件解析，每级用父目录的条目映射做大小写不敏感匹配
    std::wstring resolved;
    size_t start = 0;
    while (start < norm.size()) {
        size_t slash = norm.find(L'\\', start);
        std::wstring comp = norm.substr(
            start, (slash == std::wstring::npos) ? std::wstring::npos : slash - start);
        if (comp.empty()) {
            if (slash == std::wstring::npos) break;
            start = slash + 1;
            continue;
        }
        std::wstring actual = find_child_case(resolved, comp);
        if (actual.empty()) {
            std::unique_lock lk(cache_mutex_);
            neg_cache_.insert(norm_low);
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

static HMODULE load_dwarfs_dll_safe() {
    auto try_in_dir_of = [](HMODULE mod) -> HMODULE {
        wchar_t mod_path[MAX_PATH * 4]{};
        const DWORD n = GetModuleFileNameW(mod, mod_path,
                                           static_cast<DWORD>(std::size(mod_path)));
        if (n == 0 || n >= std::size(mod_path)) return nullptr;
        std::wstring dir(mod_path, n);
        const size_t sep = dir.find_last_of(L"\\/");
        if (sep == std::wstring::npos) return nullptr;
        dir.resize(sep);
        const std::wstring candidate = dir + L"\\dwarfs.dll";
        HMODULE h = LoadLibraryExW(
            candidate.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (h) return h;
        // 若插件位于 bin\plugins\，再尝试上一级 bin\dwarfs.dll
        const size_t psep = dir.find_last_of(L"\\/");
        if (psep != std::wstring::npos) {
            const std::wstring parent_cand = dir.substr(0, psep) + L"\\dwarfs.dll";
            h = LoadLibraryExW(
                parent_cand.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (h) return h;
        }
        return nullptr;
    };

    HMODULE self_mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&load_dwarfs_dll_safe), &self_mod)) {
        if (HMODULE h = try_in_dir_of(self_mod)) return h;
    }
    if (HMODULE h = try_in_dir_of(nullptr)) return h;
    // 最后回退系统安全搜索顺序（避免 CWD 劫持）
    return LoadLibraryExW(L"dwarfs.dll", nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}

bool DwarfsBackend::load_dll() {
    dll_ = load_dwarfs_dll_safe();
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

// 线程安全懒初始化三层缓存（首次 stat/open/read 时注入 dwarfs.dll 函数指针）
void DwarfsBackend::ensure_cache() {
    std::call_once(cache_once_, [this] {
        DwarfsApi api;
        api.open       = reinterpret_cast<void *>(fp_open);
        api.close      = reinterpret_cast<void *>(fp_close);
        api.stat       = reinterpret_cast<void *>(fp_stat);
        api.open_file  = reinterpret_cast<void *>(fp_open_file);
        api.read       = reinterpret_cast<void *>(fp_read);
        api.close_file = reinterpret_cast<void *>(fp_close_file);
        cache_.init(api, fs_);
    });
}

/* ----------------------------------------------------------------- */
/*  Backend interface                                                 */
/* ----------------------------------------------------------------- */

int DwarfsBackend::stat(const std::wstring &path, FileStat *out) {
    if (!fs_ || !fp_stat || !out) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    std::string utf8;
    if (!to_dwarfs_path(resolved, &utf8)) return EINVAL;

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
    if (out->is_directory) {
        out->attributes |= FILE_ATTRIBUTE_DIRECTORY;
    } else if (st.type == DwarfsBackend::DWARFS_SYMLINK) {
        out->attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    }
    // dwarfs 只提供 mtime（Unix 秒数），转换为 Windows FILETIME
    out->last_write_time  = mtime_to_filetime(st.mtime);
    out->last_access_time = out->last_write_time;
    out->creation_time    = out->last_write_time;
    return 0;
}

int DwarfsBackend::open(const std::wstring &path, FileHandle *out, bool writeable) {
    if (writeable) return EROFS;
    if (!fs_ || !fp_open_file || !out) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    std::string utf8;
    if (!to_dwarfs_path(resolved, &utf8)) return EINVAL;

    // 目录：dwarfs 没有可用的目录文件句柄（readdir 走路径），
    // 返回 is_dir 标记句柄。只读后端的目录句柄不需要数据访问。
    dwarfs_stat_t st;
    if (fp_stat(fs_, utf8.c_str(), &st) == 0 && st.type == DwarfsBackend::DWARFS_DIR) {
        auto *h = new FileHandleInternal{std::move(utf8), true};
        *out = h;
        return 0;
    }

    // 文件：惰性句柄（仅记录路径，实际读取由 DwarfsCache 管理）
    ensure_cache();
    *out = new FileHandleInternal{std::move(utf8), false};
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
    if (!fs_ || !fp_opendir || !out) return EIO;
    std::wstring resolved = resolve_case(path);
    if (resolved.empty() && !path.empty()) return ENOENT;
    std::string utf8;
    if (!to_dwarfs_path(resolved, &utf8)) return EINVAL;

    auto *dir = fp_opendir(fs_, utf8.c_str());
    if (!dir) return ENOTDIR;

    dwarfs_dirent_t entry;
    int rrc = 0;
    while ((rrc = fp_readdir(dir, &entry)) > 0) {
        DirEntry de;
        if (!utf8_to_wstring_checked(entry.name, &de.name)) continue;
        de.file_size = entry.stat.size;
        // 与 stat 一致：不呈现只读属性（见 stat 注释）
        de.attributes = FILE_ATTRIBUTE_NORMAL;
        if (entry.stat.type == DwarfsBackend::DWARFS_DIR) {
            de.attributes |= FILE_ATTRIBUTE_DIRECTORY;
        } else if (entry.stat.type == DwarfsBackend::DWARFS_SYMLINK) {
            de.attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
        }
        de.last_write_time  = mtime_to_filetime(entry.stat.mtime);
        de.last_access_time = de.last_write_time;
        de.creation_time    = de.last_write_time;
        out->push_back(std::move(de));
    }
    fp_closedir(dir);
    return (rrc < 0) ? EIO : 0;
}

int DwarfsBackend::create(const std::wstring&, uint32_t, FileHandle*) { return EROFS; }
int DwarfsBackend::mkdir(const std::wstring&) { return EROFS; }
int DwarfsBackend::unlink(const std::wstring&) { return EROFS; }
int DwarfsBackend::rmdir(const std::wstring&) { return EROFS; }
int DwarfsBackend::rename(const std::wstring&, const std::wstring&) { return EROFS; }
