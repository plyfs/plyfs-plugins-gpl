// 读取固定镜像，动态加载指定或同目录的 dwarfs.dll，验证发布 reader 的 section 与统计 C ABI。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "wrap_dwarfs.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

using OpenSectionFn = dwarfs_fs_t* (*)(void*, uint64_t);
using OpenFileFn = dwarfs_file_t* (*)(dwarfs_fs_t*, const char*);
using ReadFn = int64_t (*)(dwarfs_file_t*, void*, size_t, uint64_t);
using CloseFileFn = void (*)(dwarfs_file_t*);
using GetStatsFn = int (*)(dwarfs_fs_t*, dwarfs_stats_t*);
using CloseFn = void (*)(dwarfs_fs_t*);

std::wstring default_sibling_dll_path() {
    wchar_t exe_path[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return L"dwarfs.dll";
    }
    std::wstring path(exe_path, n);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return L"dwarfs.dll";
    }
    return path.substr(0, slash + 1) + L"dwarfs.dll";
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring dll_path;
    const wchar_t* fixture_path = nullptr;
    if (argc == 2) {
        dll_path = default_sibling_dll_path();
        fixture_path = argv[1];
    } else if (argc == 3) {
        dll_path = argv[1];
        fixture_path = argv[2];
    } else {
        std::fputs("usage: dwarfs-reader-smoke [<dwarfs.dll>] <nested.dwarfs>\n", stderr);
        return 2;
    }

    HMODULE mod = LoadLibraryExW(
        dll_path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!mod) {
        std::fprintf(stderr, "cannot load dwarfs.dll (%ls): %lu\n", dll_path.c_str(), GetLastError());
        return 1;
    }

    auto open_section = reinterpret_cast<OpenSectionFn>(GetProcAddress(mod, "dwarfs_open_section"));
    auto open_file = reinterpret_cast<OpenFileFn>(GetProcAddress(mod, "dwarfs_open_file"));
    auto read_file = reinterpret_cast<ReadFn>(GetProcAddress(mod, "dwarfs_read"));
    auto close_file = reinterpret_cast<CloseFileFn>(GetProcAddress(mod, "dwarfs_close_file"));
    auto get_stats = reinterpret_cast<GetStatsFn>(GetProcAddress(mod, "dwarfs_get_stats"));
    auto close_fs = reinterpret_cast<CloseFn>(GetProcAddress(mod, "dwarfs_close"));
    if (!open_section || !open_file || !read_file || !close_file || !get_stats || !close_fs) {
        std::fputs("missing required dwarfs_* C ABI exports\n", stderr);
        FreeLibrary(mod);
        return 1;
    }

    HANDLE fixture = CreateFileW(fixture_path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fixture == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "cannot open fixture: %lu\n", GetLastError());
        FreeLibrary(mod);
        return 1;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(fixture, &size) || size.QuadPart <= 0) {
        CloseHandle(fixture);
        FreeLibrary(mod);
        std::fputs("cannot determine fixture size\n", stderr);
        return 1;
    }
    HANDLE section = CreateFileMappingW(fixture, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!section) {
        std::fprintf(stderr, "cannot map fixture: %lu\n", GetLastError());
        CloseHandle(fixture);
        FreeLibrary(mod);
        return 1;
    }
    CloseHandle(fixture);
    auto* fs = open_section(section, static_cast<uint64_t>(size.QuadPart));
    CloseHandle(section);
    if (!fs) {
        std::fputs("reader refused fixture section\n", stderr);
        FreeLibrary(mod);
        return 1;
    }

    constexpr char expected[] = "root file b\r\n";
    char data[sizeof(expected)]{};
    auto* file = open_file(fs, "/b.txt");
    const auto count = file ? read_file(file, data, sizeof(data), 0) : -1;
    if (file) close_file(file);
    dwarfs_stats_t stats{};
    const bool valid = count == static_cast<int64_t>(sizeof(expected) - 1) &&
                       std::memcmp(data, expected, sizeof(expected) - 1) == 0 &&
                       get_stats(fs, &stats) == 0 && stats.read_calls == 1 &&
                       stats.read_bytes == sizeof(expected) - 1;
    close_fs(fs);
    FreeLibrary(mod);
    if (!valid) {
        std::fputs("unexpected reader bytes or statistics\n", stderr);
        return 1;
    }
    std::puts("PASS: dwarfs.dll section read and statistics");
    return 0;
}
