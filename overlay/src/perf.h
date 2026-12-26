#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cwchar>

namespace cg::perf {

// Counters for the once-a-minute "perf:" log lines. Relaxed atomics only; nothing here logs per frame.

inline int64_t Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

inline int64_t Freq()
{
    static const int64_t f = [] {
        LARGE_INTEGER x;
        QueryPerformanceFrequency(&x);
        return x.QuadPart > 0 ? x.QuadPart : 1;
    }();
    return f;
}

inline uint64_t Us(int64_t from, int64_t to) { return to > from ? uint64_t((to - from) * 1000000 / Freq()) : 0; }
inline uint64_t Since(int64_t from) { return Us(from, Now()); }

inline void Max(std::atomic<uint64_t>& m, uint64_t v)
{
    uint64_t p = m.load(std::memory_order_relaxed);
    while (v > p && !m.compare_exchange_weak(p, v, std::memory_order_relaxed)) {
    }
}

struct Timer {
    std::atomic<uint64_t> n{0}, sum{0}, max{0};
    void Add(uint64_t us)
    {
        n.fetch_add(1, std::memory_order_relaxed);
        sum.fetch_add(us, std::memory_order_relaxed);
        Max(max, us);
    }
};

struct Snap {
    uint64_t n, sum, max;
    unsigned long long Avg() const { return n ? (unsigned long long)(sum / n) : 0; }
};

inline Snap Take(Timer& t)
{
    return {t.n.exchange(0, std::memory_order_relaxed), t.sum.exchange(0, std::memory_order_relaxed),
            t.max.exchange(0, std::memory_order_relaxed)};
}

inline uint64_t Take(std::atomic<uint64_t>& c) { return c.exchange(0, std::memory_order_relaxed); }

// Overlay frame on the present thread: whole RenderFrame, ImGui build without the parts below, plugin draw,
// outside windows, and the overlay's own record and submit.
inline Timer frame, build, managed, platform, submit;
// ImGui texture pass (textures.cpp). The backend calls vkQueueWaitIdle only in its own texture upload.
inline Timer texPasses;
inline std::atomic<uint64_t> texUploads{0}, texFallback{0}, queueWaits{0};
inline std::atomic<uint64_t> texOutside{0};
// Whole-session totals for the device-close summary.
inline std::atomic<uint64_t> texCreatedTotal{0}, texUpdatedTotal{0}, texFreedTotal{0}, texFallbackTotal{0}, queueWaitsTotal{0};
// Game submits seen by the texture hooks.
inline std::atomic<uint64_t> gameSubmits{0};

inline Timer maintain, scans;
inline std::atomic<uint64_t> emptyRescans{0}, reads{0}, attachArmed{0};

// Upload hashing: staging copy and FNV pass, and uploads turned away by the learned prefix filter.
inline Timer hashCopy, hashFnv;
inline std::atomic<uint64_t> prefixRejects{0};

// Post filter (post_vk.cpp): GPU times in ns from timestamps, read back a few frames later.
inline Timer postCopyNs, postFilterNs, postTotalNs, glowNs;
// Inside submit: the wait for the overlay's own frame slot, the preset's whole record and librashader's frame call.
inline Timer submitWait, presetRecord, chainFrame;
// GetTickCount64 of the first present, set once by MinuteTick.
inline std::atomic<uint64_t> firstPresentMs{0};

struct Scoped {
    Timer& t;
    const int64_t t0 = Now();
    ~Scoped() { t.Add(Since(t0)); }
};

inline uint64_t IntervalMs()
{
#ifdef CG_TEST
    static const uint64_t ms = [] {
        wchar_t v[16] = L"";
        GetEnvironmentVariableW(L"CHAOSGATE_PERF_MS", v, 16);
        const unsigned long n = wcstoul(v, nullptr, 10);
        return n ? (uint64_t)n : 60000ull;
    }();
    return ms;
#else
    return 60000;
#endif
}

// Writes the minute's lines when a minute has passed; called once per present.
void MinuteTick();

} // namespace cg::perf
