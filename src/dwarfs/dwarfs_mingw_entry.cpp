/**
 * @file dwarfs_mingw_entry.cpp
 * MinGW entry point for dwarfs FUSE mounter.
 *
 * MinGW's wmain is broken — arguments are not properly parsed.
 * This wrapper uses main() + GetCommandLineW() to get correct wide args.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#include <dwarfs/tool/main_adapter.h>
#include <dwarfs_tool_main.h>

using namespace dwarfs::tool;

int main() {
    int argc;
    wchar_t* cmdline = GetCommandLineW();
    int wargc;
    wchar_t** wargv = CommandLineToArgvW(cmdline, &wargc);
    if (!wargv) return 1;
    int ret = main_adapter(dwarfs_main).safe(wargc, wargv);
    LocalFree(wargv);
    return ret;
}