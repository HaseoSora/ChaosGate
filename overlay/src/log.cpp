#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <vector>

#include "log.h"
#include "perf.h"

namespace cg {

Stats stats;

namespace {
std::mutex g_logLock;
FILE* g_log = nullptr;
bool g_logTried = false;
long long g_logBytes = 0;
bool g_logFull = false;
constexpr long long kMaxLogBytes = 5LL * 1024 * 1024;
constexpr size_t kKeepLogs = 10;

// Keeps the newest overlay logs, counting the one about to be created. A log another game still has open is skipped.
void PruneLogs(const std::wstring& dir)
{
    struct Entry { FILETIME written; std::wstring name; };
    std::vector<Entry> logs;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\overlay-*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            logs.push_back({fd.ftLastWriteTime, fd.cFileName});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (logs.size() < kKeepLogs)
        return;
    std::sort(logs.begin(), logs.end(), [](const Entry& a, const Entry& b) { return CompareFileTime(&a.written, &b.written) > 0; });
    for (size_t i = kKeepLogs - 1; i < logs.size(); i++)
        DeleteFileW((dir + L"\\" + logs[i].name).c_str());
}

std::wstring ModuleDir()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleDir), &self);
    wchar_t path[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(self, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    std::wstring s(path, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}
} // namespace

std::wstring HomeDir()
{
    static std::wstring home = [] {
        wchar_t buf[MAX_PATH * 2];
        DWORD n = GetEnvironmentVariableW(L"CHAOSGATE_HOME", buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
        std::wstring h = (n > 0 && n < sizeof(buf) / sizeof(buf[0])) ? std::wstring(buf, n) : ModuleDir();
        CreateDirectoryW(h.c_str(), nullptr);
        return h;
    }();
    return home;
}

bool RunningUnderWine()
{
    static const bool wine = [] {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && (GetProcAddress(ntdll, "wine_get_version") || GetProcAddress(ntdll, "wine_get_host_version"));
    }();
    return wine;
}

std::string HostSysname()
{
#ifdef CG_TEST
    wchar_t t[32] = L"";
    if (GetEnvironmentVariableW(L"CHAOSGATE_TEST_SYSNAME", t, 32) > 0)
        return !wcscmp(t, L"darwin") ? "Darwin" : ToUtf8(t);
#endif
    using Fn = void(CDECL*)(const char**, const char**);
    auto fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_host_version");
    const char* sys = nullptr;
    const char* release = nullptr;
    if (fn)
        fn(&sys, &release);
    return sys ? sys : "";
}

std::string ToUtf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

namespace {
thread_local bool t_inLog = false;
struct InLogScope {
    InLogScope() { t_inLog = true; }
    ~InLogScope() { t_inLog = false; }
};
} // namespace

bool InLog() { return t_inLog; }

void Log(const char* fmt, ...)
{
    InLogScope scope;
    std::lock_guard<std::mutex> lk(g_logLock);
    if (!g_log && !g_logTried) {
        g_logTried = true;
        std::wstring dir = HomeDir() + L"\\logs";
        CreateDirectoryW(dir.c_str(), nullptr);
        PruneLogs(dir);
        wchar_t name[64];
        swprintf(name, 64, L"\\overlay-%lu.log", GetCurrentProcessId());
        g_log = _wfopen((dir + name).c_str(), L"w");
    }
    if (!g_log || g_logFull)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    int head = fprintf(g_log, "%02d:%02d:%02d.%03d [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    int body = vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    g_logBytes += (head > 0 ? head : 0) + (body > 0 ? body : 0) + 1;
    if (g_logBytes >= kMaxLogBytes) {
        fputs("log limit (5 MB) reached; nothing more is written for this game session\n", g_log);
        g_logFull = true;
    }
    fflush(g_log);
}

namespace perf {

void MinuteTick()
{
    static std::atomic<uint64_t> next{0};
    static uint64_t lastPresents = 0, lastDrawn = 0;
    const uint64_t now = GetTickCount64();
    uint64_t due = next.load(std::memory_order_relaxed);
    if (now < due || !next.compare_exchange_strong(due, now + IntervalMs()))
        return;
    const uint64_t presents = stats.presents.load(), drawn = stats.overlayFrames.load();
    const uint64_t dp = presents - lastPresents, dd = drawn - lastDrawn;
    lastPresents = presents;
    lastDrawn = drawn;
    const Snap f = Take(frame), b = Take(build), m = Take(managed), p = Take(platform), s = Take(submit);
    const uint64_t submits = Take(gameSubmits);
    const Snap tp = Take(texPasses);
    const uint64_t tu = Take(texUploads), tf = Take(texFallback), qw = Take(queueWaits), outside = Take(texOutside);
    const Snap mt = Take(maintain), sc = Take(scans);
    const uint64_t rescans = Take(emptyRescans), rd = Take(reads), attached = Take(attachArmed);
    const Snap hc = Take(hashCopy), hf = Take(hashFnv);
    const uint64_t rejects = Take(prefixRejects);
    const Snap pc = Take(postCopyNs), pf = Take(postFilterNs), pt = Take(postTotalNs), gl = Take(glowNs);
    const Snap sw = Take(submitWait), pr = Take(presetRecord), cf = Take(chainFrame);
    if (due == 0) {
        firstPresentMs.store(now, std::memory_order_relaxed);
        return;
    }
    if (dp)
        Log("perf: overlay in the last minute: %llu presents, %llu drawn, %.1f game submits per present; avg/max us: frame %llu/%llu, "
            "build %llu/%llu, plugins %llu/%llu, outside windows %llu/%llu, submit %llu/%llu",
            (unsigned long long)dp, (unsigned long long)dd, (double)submits / (double)dp, f.Avg(), (unsigned long long)f.max, b.Avg(),
            (unsigned long long)b.max, m.Avg(), (unsigned long long)m.max, p.Avg(), (unsigned long long)p.max, s.Avg(),
            (unsigned long long)s.max);
    if (tp.n || tu || tf || qw || outside)
        Log("perf: ImGui textures in the last minute: %llu uploaded in %llu passes, pass total %llu us, max %llu us; %llu left to the "
            "backend, %llu queue waits, %llu uploaded inside outside windows",
            (unsigned long long)tu, (unsigned long long)tp.n, (unsigned long long)tp.sum, (unsigned long long)tp.max,
            (unsigned long long)tf, (unsigned long long)qw, (unsigned long long)outside);
    if (rd || mt.n || sc.n || rescans || attached)
        Log("perf: memory in the last minute: %llu reads; maintain %llu calls, avg %llu us, max %llu us; %llu threads armed on attach; "
            "%llu scans, total %llu us, max %llu us; %llu empty rescans",
            (unsigned long long)rd, (unsigned long long)mt.n, mt.Avg(), (unsigned long long)mt.max, (unsigned long long)attached,
            (unsigned long long)sc.n, (unsigned long long)sc.sum, (unsigned long long)sc.max, (unsigned long long)rescans);
    if (hc.n || rejects)
        Log("perf: texswap hashing in the last minute: %llu uploads; copy total %llu us, max %llu us; hash total %llu us, max %llu us; "
            "%llu ruled out by their first rows",
            (unsigned long long)hc.n, (unsigned long long)hc.sum, (unsigned long long)hc.max, (unsigned long long)hf.sum,
            (unsigned long long)hf.max, (unsigned long long)rejects);
    if (pt.n)
        Log("perf: post filter in the last minute: %llu frames, GPU avg/max us from the end of earlier queue work: copy %.1f/%.1f, "
            "filter %.1f/%.1f, total %.1f/%.1f",
            (unsigned long long)pt.n, pc.Avg() / 1000.0, pc.max / 1000.0, pf.Avg() / 1000.0, pf.max / 1000.0, pt.Avg() / 1000.0,
            pt.max / 1000.0);
    if (gl.n)
        Log("perf: soft glow in the last minute: %llu frames, GPU avg/max us %.1f/%.1f", (unsigned long long)gl.n, gl.Avg() / 1000.0,
            gl.max / 1000.0);
    if (pr.n || sw.max >= 1000)
        Log("perf: submit parts in the last minute, avg/max us: slot wait %llu/%llu, preset record %llu/%llu (%llu frames), "
            "librashader frame %llu/%llu",
            sw.Avg(), (unsigned long long)sw.max, pr.Avg(), (unsigned long long)pr.max, (unsigned long long)pr.n, cf.Avg(),
            (unsigned long long)cf.max);
}

} // namespace perf

void AssertFailed(const char* expr, const char* file, int line)
{
    static std::atomic<int> count{0};
    if (count.fetch_add(1) < 50)
        Log("ImGui assert failed: %s (%s:%d)", expr, file, line);
}

} // namespace cg
