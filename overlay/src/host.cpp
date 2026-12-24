#include "host.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "memory.h"
#include "vkcommon.h"

namespace cg::host {
namespace {

// hostfxr.h / coreclr_delegates.h, reduced to what is used.
using hostfxr_handle = void*;
struct hostfxr_initialize_parameters {
    size_t size;
    const wchar_t* host_path;
    const wchar_t* dotnet_root;
};
using hostfxr_initialize_for_runtime_config_fn = int32_t(__cdecl*)(const wchar_t*, const hostfxr_initialize_parameters*, hostfxr_handle*);
using hostfxr_get_runtime_delegate_fn = int32_t(__cdecl*)(hostfxr_handle, int32_t, void**);
using hostfxr_set_runtime_property_value_fn = int32_t(__cdecl*)(hostfxr_handle, const wchar_t*, const wchar_t*);
using hostfxr_close_fn = int32_t(__cdecl*)(hostfxr_handle);
using load_assembly_and_get_function_pointer_fn = int(__stdcall*)(const wchar_t*, const wchar_t*, const wchar_t*, const wchar_t*, void*, void**);
constexpr int32_t hdt_load_assembly_and_get_function_pointer = 5;
const wchar_t* const UNMANAGEDCALLERSONLY_METHOD = (const wchar_t*)-1;

using InitializeFn = int32_t(__stdcall*)(const api::NativeApi*, api::ManagedApi*);

std::atomic<bool> g_started{false};
std::atomic<const api::ManagedApi*> g_managed{nullptr};
api::ManagedApi g_table{};
char g_status[256] = "not started";

void SetStatus(const char* s)
{
    snprintf(g_status, sizeof(g_status), "%s", s);
    Log("framework: %s", s);
}

std::wstring Env(const wchar_t* name)
{
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(name, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return n && n < sizeof(buf) / sizeof(buf[0]) ? std::wstring(buf, n) : std::wstring();
}

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::vector<int> ParseVersion(const std::wstring& s)
{
    std::vector<int> v;
    int cur = 0;
    bool any = false;
    for (wchar_t c : s) {
        if (c >= L'0' && c <= L'9') {
            cur = cur * 10 + (c - L'0');
            any = true;
        } else if (c == L'.') {
            v.push_back(cur);
            cur = 0;
        } else {
            break;
        }
    }
    if (any)
        v.push_back(cur);
    return v;
}

// Highest host\fxr version under the .NET root; hostfxr resolves the runtime from the runtimeconfig.
std::wstring FindHostfxr(std::wstring& root)
{
    root = Env(L"DOTNET_ROOT");
    if (root.empty() || !Exists(root + L"\\host\\fxr")) {
        std::wstring pf = Env(L"ProgramFiles");
        root = (pf.empty() ? L"C:\\Program Files" : pf) + L"\\dotnet";
    }
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((root + L"\\host\\fxr\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE)
        return {};
    std::wstring best;
    std::vector<int> bestV;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.')
            continue;
        std::vector<int> v = ParseVersion(fd.cFileName);
        if (!v.empty() && v > bestV && Exists(root + L"\\host\\fxr\\" + fd.cFileName + L"\\hostfxr.dll")) {
            bestV = v;
            best = fd.cFileName;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return best.empty() ? std::wstring() : root + L"\\host\\fxr\\" + best + L"\\hostfxr.dll";
}

// .NET ends the process when icu.dll loads but lacks a function or its data. Proton's icu.dll only forwards to
// icuuc68.dll and icuin68.dll, which some Wine builds do not ship. The data check is the call .NET makes itself.
bool IcuUnusable()
{
    if (!RunningUnderWine())
        return false;
    HMODULE icu = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!icu)
        return false;
    for (const char* name : {"u_strlen", "u_charsToUChars", "ucol_open", "udat_open"})
        if (!GetProcAddress(icu, name))
            return true;
    auto dataVersion = (void(__cdecl*)(uint8_t*, int*))GetProcAddress(icu, "ulocdata_getCLDRVersion");
    uint8_t version[4]{};
    int error = 0;
    if (dataVersion)
        dataVersion(version, &error);
    return !dataVersion || error > 0;
}

std::wstring FrameworkDir()
{
    std::wstring dir = Env(L"CHAOSGATE_FRAMEWORK");
    if (!dir.empty())
        return dir;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&FrameworkDir, &self);
    wchar_t path[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(self, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    std::wstring p(path, n);
    p.resize(p.find_last_of(L'\\'));
    p.resize(p.find_last_of(L'\\'));
    return p + L"\\framework";
}

void Run()
{
    const std::wstring dir = FrameworkDir();
    const std::wstring assembly = dir + L"\\ChaosGate.Framework.dll";
    const std::wstring config = dir + L"\\ChaosGate.Framework.runtimeconfig.json";
    if (!Exists(assembly) || !Exists(config)) {
        SetStatus(("framework files missing in " + ToUtf8(dir)).c_str());
        return;
    }
    std::wstring root;
    const std::wstring fxrPath = FindHostfxr(root);
    if (fxrPath.empty()) {
        SetStatus("no .NET installation found (install the .NET 8 Desktop or .NET Runtime)");
        return;
    }
    HMODULE fxr = LoadLibraryExW(fxrPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!fxr) {
        SetStatus("could not load hostfxr.dll");
        return;
    }
    auto init = (hostfxr_initialize_for_runtime_config_fn)GetProcAddress(fxr, "hostfxr_initialize_for_runtime_config");
    auto getDelegate = (hostfxr_get_runtime_delegate_fn)GetProcAddress(fxr, "hostfxr_get_runtime_delegate");
    auto close = (hostfxr_close_fn)GetProcAddress(fxr, "hostfxr_close");
    if (!init || !getDelegate || !close) {
        SetStatus("hostfxr.dll is missing exports");
        return;
    }
    hostfxr_initialize_parameters params{sizeof(params), nullptr, root.c_str()};
    hostfxr_handle h = nullptr;
    int32_t rc = init(config.c_str(), &params, &h);
    if (rc < 0 || !h) {
        char msg[96];
        snprintf(msg, sizeof(msg), "hostfxr_initialize_for_runtime_config failed (0x%08X)", (unsigned)rc);
        SetStatus(msg);
        if (h)
            close(h);
        return;
    }
    if (IcuUnusable()) {
        auto setProperty = (hostfxr_set_runtime_property_value_fn)GetProcAddress(fxr, "hostfxr_set_runtime_property_value");
        rc = setProperty ? setProperty(h, L"System.Globalization.UseNls", L"true") : -1;
        Log("framework: icu.dll does not work here; .NET uses Wine's language functions (0x%08X)", (unsigned)rc);
    }
    void* loadFn = nullptr;
    rc = getDelegate(h, hdt_load_assembly_and_get_function_pointer, &loadFn);
    close(h);
    if (rc < 0 || !loadFn) {
        SetStatus("could not get the .NET load delegate");
        return;
    }
    void* entry = nullptr;
    rc = ((load_assembly_and_get_function_pointer_fn)loadFn)(assembly.c_str(), L"ChaosGate.Entry, ChaosGate.Framework", L"Initialize",
                                                            UNMANAGEDCALLERSONLY_METHOD, nullptr, &entry);
    if (rc < 0 || !entry) {
        char msg[96];
        snprintf(msg, sizeof(msg), "ChaosGate.Entry.Initialize not found (0x%08X)", (unsigned)rc);
        SetStatus(msg);
        return;
    }
    g_table.size = sizeof(g_table);
    rc = ((InitializeFn)entry)(api::Table(), &g_table);
    if (rc != 0 || !g_table.draw || !g_table.windowMessage) {
        char msg[96];
        if (rc == 2)
            snprintf(msg, sizeof(msg), "overlay and framework versions differ; publish both together");
        else
            snprintf(msg, sizeof(msg), "framework refused to start (%d)", rc);
        SetStatus(msg);
        return;
    }
    g_managed = &g_table;
    SetStatus("running");
}

} // namespace

void Start()
{
    if (g_started.exchange(true))
        return;
    snprintf(g_status, sizeof(g_status), "starting");
    memory::StartRootMode();
    std::thread(Run).detach();
}

const api::ManagedApi* Managed() { return g_managed.load(); }
const char* Status() { return g_status; }

} // namespace cg::host
