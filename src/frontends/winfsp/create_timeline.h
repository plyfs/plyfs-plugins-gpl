#pragma once

// Included only by the single-mount diagnostic build. Buffer timings until
// unmount: no file I/O on the callback path and no names or request pointers.
#include <algorithm>
#include <string>

namespace create_profile {
struct Event {
    unsigned id = 0, kind = 0, pid = 0, user = 0, target = 0, options = 0, access = 0;
    int depth = -1, directory = -1;
    const char *name = nullptr;
    long long start = 0, end = 0;
};

inline thread_local Event *current = nullptr;
inline std::vector<Event> events;
inline std::atomic<unsigned> used{0};
inline std::atomic<unsigned> sequence{0};
inline wchar_t timeline_path[1024]{};

inline long long ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

inline void record(const char *name, long long start) {
    if (!current) return;
    const auto end = ticks();
    const auto index = used.fetch_add(1, std::memory_order_relaxed);
    if (index >= events.size()) return;
    Event &e = events[index];
    e = *current;
    e.name = name;
    e.start = start;
    e.end = end;
}

inline void opened(const std::wstring &path, bool directory) {
    if (!current) return;
    current->depth = path.empty() ? 0 : 1 + static_cast<int>(std::count(path.begin(), path.end(), L'\\'));
    current->directory = directory;
}

inline NTSTATUS dispatch(FSP_FILE_SYSTEM *fs, FSP_FSCTL_TRANSACT_REQ *req,
                         FSP_FSCTL_TRANSACT_RSP *rsp) {
    Event e;
    e.id = ++sequence;
    e.kind = req->Kind;
    if (e.kind == FspFsctlTransactCreateKind) {
        const auto &c = req->Req.Create;
        e.pid = FspFileSystemOperationProcessId();
        e.user = c.UserMode;
        e.target = c.OpenTargetDirectory;
        e.options = c.CreateOptions;
        e.access = c.DesiredAccess;
    }
    auto *ctx = static_cast<OverlayFsContext *>(fs->UserContext);
    auto *previous = current;
    current = &e;
    const auto begin = ticks();
    const NTSTATUS status = ctx->original_operations[e.kind](fs, req, rsp);
    record("dispatch", begin);
    current = previous;
    return status;
}

inline void install(FSP_FILE_SYSTEM *fs, OverlayFsContext *ctx) {
    DWORD n = GetEnvironmentVariableW(L"PLYFS_CREATE_TIMELINE", timeline_path, ARRAYSIZE(timeline_path));
    if (!n || n >= ARRAYSIZE(timeline_path)) return;
    events.resize(65536);
    for (unsigned i = 0; i < FspFsctlTransactKindCount; ++i) {
        if (!fs->Operations[i]) continue;
        ctx->original_operations[i] = fs->Operations[i];
        FspFileSystemSetOperation(fs, i, dispatch);
    }
}

inline void dump_timeline() {
    if (events.empty()) return;
    HANDLE file = CreateFileW(timeline_path, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written;
    std::string csv = "id,kind,pid,user,target,options,access,depth,directory,name,start,end\n";
    if (used.load() > events.size()) csv += "overflow\n";
    for (size_t i = 0; i < used.load() && i < events.size(); ++i) {
        const auto &e = events[i];
        char line[256];
        std::snprintf(line, sizeof(line), "%u,%u,%u,%u,%u,%u,%u,%d,%d,%s,%lld,%lld\n",
                      e.id, e.kind, e.pid, e.user, e.target, e.options, e.access,
                      e.depth, e.directory, e.name, e.start, e.end);
        csv += line;
    }
    WriteFile(file, csv.data(), static_cast<DWORD>(csv.size()), &written, nullptr);
    CloseHandle(file);
}
} // namespace create_profile
