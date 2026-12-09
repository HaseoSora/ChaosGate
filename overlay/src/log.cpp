#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <vector>

#include "log.h"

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

std::string ToUtf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

void Log(const char* fmt, ...)
{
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

void AssertFailed(const char* expr, const char* file, int line)
{
    static std::atomic<int> count{0};
    if (count.fetch_add(1) < 50)
        Log("ImGui assert failed: %s (%s:%d)", expr, file, line);
}

} // namespace cg
