#include "post_preset.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale.h>
#include <mutex>

#include "log.h"
#include "perf.h"

namespace cg::post::preset {
namespace {

Request g_req;
std::string g_paramText;
std::mutex g_lock;
uint8_t g_state = kIdle;
uint32_t g_stateGen = 0;
std::string g_text;

std::mutex g_libLock;
Lib g_lib{};
bool g_libLoaded = false;

std::wstring Widen(const std::string& s)
{
    if (s.empty())
        return {};
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), L'\0');
    if (!w.empty())
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}

std::wstring Trimmed(std::wstring s)
{
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/' || s.back() == L' '))
        s.pop_back();
    return s;
}

bool Exists(const std::wstring& path)
{
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::string FirstLine(const char* s)
{
    std::string out;
    for (; s && *s && *s != '\n' && *s != '\r' && out.size() < 200; s++)
        out += *s;
    return out;
}

template <class T> bool Get(HMODULE m, const char* name, T* out)
{
    *out = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
    return *out != nullptr;
}

// Imports resolve from the game folder and System32 only, never from the runtime folder; the stub and dxcompiler.dll
// are loaded by full path first and then match by name.
constexpr DWORD kSearch = LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;

HMODULE LoadQuiet(const std::wstring& path, DWORD flags)
{
    DWORD old = 0;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &old);
    HMODULE m = LoadLibraryExW(path.c_str(), nullptr, flags);
    SetThreadErrorMode(old, nullptr);
    return m;
}

bool SystemHas(const wchar_t* dll)
{
    if (GetModuleHandleW(dll))
        return true;
    HMODULE m = LoadQuiet(dll, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m != nullptr; // kept: librashader imports it next
}

// Values always use '.', whatever locale the process set.
_locale_t CLocale()
{
    static const _locale_t c = _create_locale(LC_NUMERIC, "C");
    return c;
}

std::vector<Param> ParseParams(const std::string& text)
{
    std::vector<Param> out;
    size_t at = 0;
    while (at < text.size() && out.size() < 256) {
        size_t end = text.find_first_of(";\n", at);
        if (end == std::string::npos)
            end = text.size();
        const std::string item = text.substr(at, end - at);
        at = end + 1;
        const size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq > 63)
            continue;
        char* stop = nullptr;
        const float v = _strtof_l(item.c_str() + eq + 1, &stop, CLocale());
        if (stop != item.c_str() + eq + 1 && std::isfinite(v))
            out.emplace_back(item.substr(0, eq), v);
    }
    return out;
}

// The DirectX Shader Compiler beside librashader.dll, loaded before the first DX12 chain so the by-name delay load
// normally binds to it; not guaranteed if the game has loaded another dxcompiler.dll. Vulkan never calls it.
void LoadDxc()
{
    static bool tried = false;
    if (tried)
        return;
    tried = true;
    const std::wstring dxc = g_lib.folder + L"\\dxcompiler.dll";
    g_lib.dxil = Exists(dxc) && LoadQuiet(dxc, kSearch) != nullptr;
    Log("post filter: DX12 shader compiler %s", g_lib.dxil ? "loaded" : "missing, no dxcompiler.dll");
}

} // namespace

void SetRequest(const char* path, const char* library, const char* params, bool turnedOn)
{
    const std::string p = path ? std::string(path, strnlen(path, 2048)) : std::string();
    const std::string l = library ? std::string(library, strnlen(library, 2048)) : std::string();
    const std::string t = params ? std::string(params, strnlen(params, 16384)) : std::string();
    if (t != g_paramText) {
        g_paramText = t;
        g_req.params = ParseParams(t);
        g_req.paramGen++;
    }
    if (!turnedOn && p == g_req.path && l == g_req.library)
        return;
    g_req.path = p;
    g_req.library = l;
    std::lock_guard<std::mutex> lk(g_lock);
    g_req.gen++;
    g_state = kIdle;
    g_stateGen = g_req.gen;
    g_text.clear();
}

const Request& Current() { return g_req; }

void Report(uint32_t gen, uint8_t state, const char* text)
{
    std::lock_guard<std::mutex> lk(g_lock);
    if (gen != g_stateGen)
        return;
    if (state == kFailed && g_state != kFailed)
        Log("post filter: preset failed: %s", text ? text : "");
    else if (state == kReady && g_state != kReady)
        Log("post filter: preset ready");
    g_state = state;
    g_text = text ? text : "";
}

uint8_t State()
{
    std::lock_guard<std::mutex> lk(g_lock);
    return g_state;
}

bool MayCompile(uint32_t gen)
{
    constexpr uint64_t kCompileDelayMs = 5000;
    static std::atomic<bool> open{false};
    static std::atomic<uint64_t> waitedFrom{0};
    static std::atomic<uint32_t> shownGen{0};
    if (open.load(std::memory_order_relaxed))
        return true;
    const uint64_t now = GetTickCount64();
    const uint64_t first = perf::firstPresentMs.load(std::memory_order_relaxed);
    if (first != 0 && now - first >= kCompileDelayMs) {
        open.store(true, std::memory_order_relaxed);
        if (const uint64_t from = waitedFrom.load(std::memory_order_relaxed))
            Log("post filter: preset compile delayed %llu ms", (unsigned long long)(now - from));
        return true;
    }
    uint64_t none = 0;
    waitedFrom.compare_exchange_strong(none, now, std::memory_order_relaxed);
    if (shownGen.exchange(gen, std::memory_order_relaxed) != gen)
        Report(gen, kLoading, "Loading the preset.");
    return false;
}

namespace {
std::mutex g_threadsLock;
bool g_threadsDone = false;

bool EnvSet(const wchar_t* name) { return GetEnvironmentVariableW(name, nullptr, 0) > 0; }
} // namespace

FirstCompileThreads::FirstCompileThreads()
{
    g_threadsLock.lock();
    if (g_threadsDone) {
        g_threadsLock.unlock();
        return;
    }
    held_ = true;
    const DWORD cores = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (EnvSet(L"RAYON_NUM_THREADS") || EnvSet(L"RAYON_RS_NUM_CPUS")) {
        Log("post filter: librashader threads left to the %s already set",
            EnvSet(L"RAYON_NUM_THREADS") ? "RAYON_NUM_THREADS" : "RAYON_RS_NUM_CPUS");
        return;
    }
    const DWORD n = cores / 2 > 0 ? cores / 2 : 1;
    wchar_t text[16];
    swprintf(text, 16, L"%lu", (unsigned long)n);
    set_ = SetEnvironmentVariableW(L"RAYON_NUM_THREADS", text) != 0;
    if (set_)
        Log("post filter: librashader uses %lu of %lu threads for its first compile", (unsigned long)n, (unsigned long)cores);
}

FirstCompileThreads::~FirstCompileThreads()
{
    if (!held_)
        return;
    if (set_)
        SetEnvironmentVariableW(L"RAYON_NUM_THREADS", nullptr);
    g_threadsDone = true;
    g_threadsLock.unlock();
}

uint8_t Message(char* out, uint32_t size)
{
    std::lock_guard<std::mutex> lk(g_lock);
    if (out && size)
        snprintf(out, size, "%s", g_text.c_str());
    return g_state;
}

const Lib* Load(const std::string& library, bool dx12, std::string* why)
{
    std::lock_guard<std::mutex> lk(g_libLock);
    const std::wstring folder = Trimmed(Widen(library));
    if (g_libLoaded) {
        if (_wcsicmp(folder.c_str(), g_lib.folder.c_str()) != 0)
            Log("post filter: librashader stays loaded from %s until the game restarts", ToUtf8(g_lib.folder).c_str());
        if (dx12)
            LoadDxc();
        return &g_lib;
    }
    if (folder.empty()) {
        *why = "No librashader folder was given.";
        return nullptr;
    }
    const std::wstring path = folder + L"\\librashader.dll";
    if (!Exists(path)) {
        *why = "librashader.dll is not in " + ToUtf8(folder) + ".";
        return nullptr;
    }
    // Its D3D9 runtime imports one D3DX9 function the overlay never reaches; without the DirectX 9 runtime a stub stands in.
    if (!SystemHas(L"d3dx9_43.dll")) {
        const std::wstring stub = folder + L"\\compat\\d3dx9_43.dll";
        if (Exists(stub) && LoadQuiet(stub, kSearch))
            Log("post filter: no DirectX 9 runtime, librashader uses its stub");
    }
    HMODULE m = LoadQuiet(path, kSearch);
    const DWORD err = m ? 0 : GetLastError();
    if (!m) {
        if (err == ERROR_MOD_NOT_FOUND && (!SystemHas(L"vcruntime140_1.dll") || !SystemHas(L"msvcp140.dll")))
            *why = "librashader needs the Microsoft Visual C++ 2015-2022 runtime (x64).";
        else
            *why = "librashader.dll could not be loaded (error " + std::to_string(err) + ").";
        Log("post filter: %s", why->c_str());
        return nullptr;
    }
    PFN_libra_instance_abi_version abi = nullptr;
    PFN_libra_instance_api_version api = nullptr;
    Lib l{};
    const bool all = Get(m, "libra_instance_abi_version", &abi) && Get(m, "libra_instance_api_version", &api) &&
                     Get(m, "libra_preset_create_with_options", &l.presetCreate) && Get(m, "libra_preset_free", &l.presetFree) &&
                     Get(m, "libra_error_write", &l.errorWrite) && Get(m, "libra_error_free_string", &l.errorFreeString) &&
                     Get(m, "libra_error_free", &l.errorFree) && Get(m, "libra_vk_filter_chain_create_deferred", &l.vkCreate) &&
                     Get(m, "libra_vk_filter_chain_frame", &l.vkFrame) && Get(m, "libra_vk_filter_chain_set_param", &l.vkSetParam) &&
                     Get(m, "libra_vk_filter_chain_free", &l.vkFree) &&
                     Get(m, "libra_d3d12_filter_chain_create_deferred", &l.dxCreate) &&
                     Get(m, "libra_d3d12_filter_chain_frame", &l.dxFrame) && Get(m, "libra_d3d12_filter_chain_set_param", &l.dxSetParam) &&
                     Get(m, "libra_d3d12_filter_chain_free", &l.dxFree);
    // ABI 2 is librashader 0.5 on; API 2 (0.6) has the original-aspect uniforms used here.
    const size_t abiV = all ? abi() : 0, apiV = all ? api() : 0;
    if (!all || abiV != LIBRASHADER_CURRENT_ABI || apiV < 2) {
        *why = "this librashader.dll does not fit (ABI " + std::to_string(abiV) + ", API " + std::to_string(apiV) + "; 0.6 or later is needed).";
        Log("post filter: %s", why->c_str());
        return nullptr;
    }
    l.api = std::min<size_t>(apiV, LIBRASHADER_CURRENT_VERSION);
    l.folder = folder;
    l.dxil = false;
    g_lib = l;
    g_libLoaded = true;
    Log("post filter: librashader loaded from %s (API %zu)", ToUtf8(folder).c_str(), apiV);
    if (dx12)
        LoadDxc();
    return &g_lib;
}

bool Ok(const Lib& lib, libra_error_t e, std::string* why)
{
    if (!e)
        return true;
    char* text = nullptr;
    if (lib.errorWrite(e, &text) == 0 && text) {
        *why = FirstLine(text);
        lib.errorFreeString(&text);
    }
    if (why->empty())
        *why = "librashader error";
    lib.errorFree(&e);
    return false;
}

bool Parse(const Lib& lib, const std::string& path, libra_shader_preset_t* out, std::string* why)
{
    *out = nullptr;
    const std::wstring w = Widen(path);
    const size_t dot = w.find_last_of(L'.');
    if (w.empty() || dot == std::wstring::npos || _wcsicmp(w.c_str() + dot, L".slangp") != 0) {
        *why = "Choose a .slangp preset file.";
        return false;
    }
    if (!Exists(w)) {
        *why = "The preset file was not found.";
        return false;
    }
    libra_preset_opt_t o{};
    o.version = lib.api;
    o.original_aspect_uniforms = true;
    return Ok(lib, lib.presetCreate(path.c_str(), nullptr, &o, out), why);
}

frame_vk_opt_t VkFrameOptions(const Lib& lib, float aspect)
{
    frame_vk_opt_t o{};
    o.version = lib.api;
    o.frame_direction = 1;
    o.total_subframes = 1;
    o.current_subframe = 1;
    o.aspect_ratio = aspect;
    o.frames_per_second = 60.0f;
    o.brightness_nits = 200.0f;
    return o;
}

frame_d3d12_opt_t DxFrameOptions(const Lib& lib, float aspect)
{
    frame_d3d12_opt_t o{};
    o.version = lib.api;
    o.frame_direction = 1;
    o.total_subframes = 1;
    o.current_subframe = 1;
    o.aspect_ratio = aspect;
    o.frames_per_second = 60.0f;
    o.brightness_nits = 200.0f;
    return o;
}

#ifdef CG_TEST
const TestInput& TestPicture()
{
    static TestInput t;
    static bool tried = false;
    if (tried)
        return t;
    tried = true;
    char path[MAX_PATH] = "";
    if (!GetEnvironmentVariableA("CHAOSGATE_TEST_PRESET_INPUT", path, sizeof(path)))
        return t;
    FILE* f = fopen(path, "rb");
    uint32_t wh[2] = {};
    if (f && fread(wh, 4, 2, f) == 2 && wh[0] && wh[1] && wh[0] <= 4096 && wh[1] <= 4096) {
        std::vector<uint8_t> px((size_t)wh[0] * wh[1] * 4);
        if (fread(px.data(), 1, px.size(), f) == px.size()) {
            t.w = wh[0];
            t.h = wh[1];
            t.rgba = std::move(px);
        }
    }
    if (f)
        fclose(f);
    Log("post: test: preset input %s %ux%u", path, t.w, t.h);
    return t;
}
#endif

} // namespace cg::post::preset
