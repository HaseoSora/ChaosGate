#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

#include "log.h"

namespace cg {

Stats stats;

namespace {
std::mutex g_logLock;
FILE* g_log = nullptr;
bool g_logTried = false;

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
        wchar_t name[64];
        swprintf(name, 64, L"\\overlay-%lu.log", GetCurrentProcessId());
        g_log = _wfopen((dir + name).c_str(), L"w");
    }
    if (!g_log)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

void AssertFailed(const char* expr, const char* file, int line)
{
    static std::atomic<int> count{0};
    if (count.fetch_add(1) < 50)
        Log("ImGui assert failed: %s (%s:%d)", expr, file, line);
}

} // namespace cg
