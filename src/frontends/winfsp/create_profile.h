#pragma once

// Diagnostic build only: one CowGit worker per process. Timings are inclusive;
// for example, the lookup timer includes any fallback directory enumeration.
#ifdef FASTFS_WINFSP_CREATE_DIAGNOSTICS
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <vector>
#include "create_timeline.h"

namespace create_profile {
struct Metric {
    const char *name;
    std::atomic<unsigned long long> calls{0}, ns{0}, entries{0};
    explicit Metric(const char *label) : name(label) {
        std::lock_guard<std::mutex> lock(mu);
        metrics.push_back(this);
    }
    static inline std::mutex mu;
    static inline std::vector<Metric *> metrics;
};

struct Scope {
    using Clock = std::chrono::steady_clock;
    Metric &metric;
    Clock::time_point start = Clock::now();
    long long begin = current ? ticks() : 0;
    ~Scope() {
        auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
        if (begin) record(metric.name, begin);
        metric.ns.fetch_add(elapsed.count(), std::memory_order_relaxed);
        metric.calls.fetch_add(1, std::memory_order_relaxed);
    }
};

inline void dump() {
    wchar_t path[1024];
    DWORD n = GetEnvironmentVariableW(L"PLYFS_CREATE_PROFILE", path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path)) return;
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    std::lock_guard<std::mutex> lock(Metric::mu);
    DWORD written;
    for (const auto *m : Metric::metrics) {
        char line[160];
        int len = std::snprintf(line, sizeof(line), "%s,%llu,%llu,%llu\n", m->name,
                                m->calls.load(), m->ns.load(), m->entries.load());
        if (len > 0 && static_cast<size_t>(len) < sizeof(line))
            WriteFile(file, line, static_cast<DWORD>(len), &written, nullptr);
    }
    CloseHandle(file);
}
} // namespace create_profile

#define PROFILE_CREATE(label) \
    static create_profile::Metric metric_##label{#label}; \
    create_profile::Scope scope_##label{metric_##label}
#define PROFILE_ENTRIES(label, count) metric_##label.entries.fetch_add(count, std::memory_order_relaxed)
#else
#define PROFILE_CREATE(label) ((void)0)
#define PROFILE_ENTRIES(label, count) ((void)0)
#endif
