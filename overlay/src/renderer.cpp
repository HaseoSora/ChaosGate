#include "renderer.h"

#include <windows.h>

#include <atomic>
#include <cwchar>
#include <mutex>

namespace cg::renderer {
namespace {
std::atomic<int> g_kind{None};
std::mutex g_lock;
} // namespace

bool Claim(Kind k)
{
    const int cur = g_kind.load();
    if (cur != None)
        return cur == k;
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_kind.load() != None)
        return g_kind.load() == k;
    wchar_t name[64];
    swprintf(name, 64, L"Local\\ChaosGateOverlayActive.%lu", GetCurrentProcessId());
    // Kept open for the process lifetime. Only an existing object refuses; any other failure claims in this copy.
    SetLastError(0);
    HANDLE h = CreateMutexW(nullptr, FALSE, name);
    if (h && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        return false;
    }
    g_kind = k;
    return true;
}

Kind Active() { return (Kind)g_kind.load(); }

} // namespace cg::renderer
