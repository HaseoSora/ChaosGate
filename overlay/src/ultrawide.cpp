#include "ultrawide.h"
#include "wide_ink.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>

#include "log.h"
#include "renderer.h"

#include "ultrawide_dx12_world.inc"

namespace cg::ultrawide {
namespace {

#include "ultrawide_chat_spirv.inc"

constexpr const char* kName[2] = {"Vulkan", "DX12"};

// Derived from the swapchain the shaders were built for; written once before build is published.
struct Geometry {
    uint32_t width = 0;
    uint32_t height = 0;
    // World X scale: (16/9) / (width/height).
    float k = 1;
    // Half the unused HUD width in 4096-wide HUD units: 4096 * (1 - k) / 2.
    double hudOffset = 0;
    // Half the unused width in swapchain pixels: (width - height * 16/9) / 2.
    float pixelOffset = 0;
    int32_t mouseOffset = 0;
};

struct Side {
    std::mutex lock;
    std::atomic<uint64_t> swap{0};
    std::atomic<uint64_t> window{0};
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<uint64_t> build{0};
    Geometry geo;
    bool world = false;
    bool present = false;
    bool narrowLogged = false;
    // Set when the first shader was left stock, so the others stay stock too.
    bool declined = false;
    bool unknownLogged = false;
    bool idleLogged = false;
    std::atomic<bool> armed{false};
    std::atomic<bool> resized{false};
    // Update's log lines already written, one bit per kind, so flapping states stay quiet.
    uint32_t updateLogged = 0;
    std::atomic<uint32_t> idlePresents{0};
    std::atomic<uint32_t> pendingChat{0};
    std::atomic<uint32_t> visibleChat{0};
};

Side g_side[2];

// From the client each frame; kAspectUnknown until read.
std::atomic<uint8_t> g_aspect{kAspectUnknown};
// Set once when the start mode was read as other than widescreen and nothing was patched.
std::atomic<bool> g_startAspectWrong{false};

bool AspectWrong(uint8_t aspect) { return aspect != kAspectUnknown && aspect != 1; }

constexpr uint64_t Pack(uint32_t w, uint32_t h) { return (uint64_t(w) << 32) | h; }
constexpr uint32_t Width(uint64_t size) { return uint32_t(size >> 32); }
constexpr uint32_t Height(uint64_t size) { return uint32_t(size); }

uint32_t Bits(float f)
{
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

// Caller holds s.lock.
void Update(Backend b)
{
    Side& s = g_side[b];
    const uint64_t build = s.build.load(std::memory_order_relaxed);
    const uint64_t swap = s.swap.load(std::memory_order_relaxed);
    const bool aspectWrong = AspectWrong(g_aspect.load(std::memory_order_relaxed));
    const bool on = s.world && s.present && build && swap == build && !aspectWrong;
    s.resized.store(s.world && s.present && build && swap && swap != build, std::memory_order_relaxed);
    if (on == s.armed.load(std::memory_order_relaxed))
        return;
    s.armed.store(on, std::memory_order_release);
    const uint32_t kind = on ? 1u : aspectWrong ? 2u : 4u;
    if (s.updateLogged & kind)
        return;
    s.updateLogged |= kind;
    if (on)
        Log("ultrawide: %s on at %ux%u, world scale %.4f", kName[b], Width(swap), Height(swap), s.geo.k);
    else if (aspectWrong)
        Log("ultrawide: %s HUD left in place: Aspect ratio is not Widescreen (16:9); set it and restart the game", kName[b]);
    else
        Log("ultrawide: %s HUD left in place: swapchain is %ux%u, shaders were made for %ux%u; restart the game at this size",
            kName[b], Width(swap), Height(swap), Width(build), Height(build));
}

struct Found {
    uint64_t size = 0;
    HWND window = nullptr;
};

// Largest visible top-level client area of this process; DX12 can make shaders before its swapchain.
BOOL CALLBACK LargestWindow(HWND window, LPARAM param)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    RECT client{};
    if (pid == GetCurrentProcessId() && IsWindowVisible(window) && GetClientRect(window, &client)) {
        auto& best = *reinterpret_cast<Found*>(param);
        if (uint64_t(client.right) * uint64_t(client.bottom) > uint64_t(Width(best.size)) * Height(best.size)) {
            best.size = Pack(uint32_t(client.right), uint32_t(client.bottom));
            best.window = window;
        }
    }
    return TRUE;
}

constexpr uint32_t kMinWidth = 320, kMinHeight = 200;

// Text of the first <name>...</name> in settings.xml, lower case; empty when absent.
std::string Tag(const std::string& text, std::string_view name)
{
    const std::string open = "<" + std::string(name) + ">", close = "</" + std::string(name) + ">";
    const size_t at = text.find(open);
    if (at == std::string::npos)
        return {};
    const size_t from = at + open.size();
    const size_t to = text.find(close, from);
    if (to == std::string::npos || to - from > 32)
        return {};
    std::string v = text.substr(from, to - from);
    for (char& c : v)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return v;
}

uint8_t AspectValue(std::string v)
{
    for (char& c : v)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    const size_t first = v.find_first_not_of(" \t\r\n\"'");
    const size_t last = v.find_last_not_of(" \t\r\n\"'");
    v = first == std::string::npos ? std::string() : v.substr(first, last - first + 1);
    if (v == "original")
        return 0;
    if (v == "widescreen" || v == "wide" || v == "auto" || v == "16:9")
        return 1;
    if (v == "stretch")
        return 2;
    return kAspectUnknown;
}

std::string ReadSmallFile(const std::wstring& path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return {};
    std::string text(1 << 20, '\0');
    DWORD got = 0;
    const bool ok = ReadFile(h, text.data(), DWORD(text.size()), &got, nullptr);
    CloseHandle(h);
    text.resize(ok ? got : 0);
    return text;
}

// The client keeps Settings\Public\settings.xml one folder above Data\Epitaph.exe.
const std::string& Settings()
{
    static const std::string text = [] {
        wchar_t exe[MAX_PATH * 2];
        const DWORD n = GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
        if (!n || n >= std::size(exe))
            return std::string();
        std::wstring dir(exe, n);
        for (int up = 0; up < 2; ++up) {
            const size_t slash = dir.find_last_of(L"\\/");
            if (slash == std::wstring::npos)
                break;
            dir.resize(slash);
            std::string t = ReadSmallFile(dir + L"\\Settings\\Public\\settings.xml");
            if (!t.empty())
                return t;
        }
        return std::string();
    }();
    return text;
}

// --aspect-mode on the command line wins over settings.xml.
uint8_t StartAspect()
{
    const uint8_t cli = AspectFromCommandLine(GetCommandLineW());
    if (cli != kAspectUnknown)
        return cli;
    const std::string& text = Settings();
    return AspectFromSettings(text.data(), text.size());
}

// Windowed uses <resolution>; borderless and the client's fullscreen fill the monitor.
uint64_t ExpectedSize(HWND window)
{
    const std::string& text = Settings();
    const std::string mode = Tag(text, "display_mode");
    const std::string res = Tag(text, "resolution");
    Log("ultrawide: settings.xml %s, display_mode '%s', resolution '%s'", text.empty() ? "not found" : "read",
        mode.c_str(), res.c_str());
    if (mode == "windowed") {
        unsigned w = 0, h = 0;
        if (std::sscanf(res.c_str(), " %u x %u", &w, &h) == 2 && w >= kMinWidth && h >= kMinHeight)
            return Pack(w, h);
        return 0;
    }
    MONITORINFO info{sizeof(info)};
    HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
    if (!monitor || !GetMonitorInfoW(monitor, &info))
        return 0;
    return Pack(uint32_t(info.rcMonitor.right - info.rcMonitor.left), uint32_t(info.rcMonitor.bottom - info.rcMonitor.top));
}

bool StartAspectWidescreen()
{
    static const bool wide = [] {
        const uint8_t mode = StartAspect();
        if (!AspectWrong(mode))
            return true;
        Log("ultrawide: set Aspect ratio to Widescreen (16:9); left unchanged");
        g_startAspectWrong.store(true, std::memory_order_relaxed);
        return false;
    }();
    return wide;
}

// Shader constants come from the size known when the first patched shader is made.
const Geometry* Build(Backend b)
{
    if (!StartAspectWidescreen())
        return nullptr;
    Side& s = g_side[b];
    std::lock_guard lock(s.lock);
    if (s.build.load(std::memory_order_relaxed))
        return &s.geo;
    if (s.declined)
        return nullptr;
    uint64_t size = s.swap.load(std::memory_order_relaxed);
    HWND window = s.hwnd.load(std::memory_order_relaxed);
    if (!size)
        size = s.window.load(std::memory_order_relaxed);
    if (!size) {
        Found found;
        EnumWindows(&LargestWindow, reinterpret_cast<LPARAM>(&found));
        size = found.size;
        window = found.window;
    }
    // The DX12 client makes its shaders while its window is still a small placeholder (64x64).
    if (Width(size) < kMinWidth || Height(size) < kMinHeight) {
        const uint64_t expected = ExpectedSize(window);
        if (expected)
            Log("ultrawide: %s window is %ux%u while the game makes its shaders; using %ux%u from its display settings",
                kName[b], Width(size), Height(size), Width(expected), Height(expected));
        size = expected;
    }
    const uint64_t w = Width(size), h = Height(size);
    if (!w || !h) {
        if (!s.unknownLogged)
            Log("ultrawide: %s window size unknown when the game made its shaders; left unchanged", kName[b]);
        s.unknownLogged = true;
        s.declined = true;
        return nullptr;
    }
    // 1% margin: some 16:9 panel sizes measure slightly wider than 16:9.
    if (w * 9 * 100 <= h * 16 * 101) {
        if (!s.narrowLogged)
            Log("ultrawide: %s window %llux%llu is not wider than 16:9; left unchanged", kName[b],
                (unsigned long long)w, (unsigned long long)h);
        s.narrowLogged = true;
        s.declined = true;
        return nullptr;
    }
    Geometry& g = s.geo;
    g.width = uint32_t(w);
    g.height = uint32_t(h);
    g.k = float(16.0 * double(h) / (9.0 * double(w)));
    g.hudOffset = 2048.0 * (1.0 - double(g.k));
    g.pixelOffset = float((9.0 * double(w) - 16.0 * double(h)) / 18.0);
    g.mouseOffset = int32_t((9 * w - 16 * h) / 18);
    s.build.store(size, std::memory_order_release);
    return &g;
}

void Accepted(Backend b, bool world, bool ok)
{
    if (!ok)
        return;
    Side& s = g_side[b];
    std::lock_guard lock(s.lock);
    (world ? s.world : s.present) = true;
    Update(b);
}

template<size_t N>
void Put(std::vector<uint32_t>& out, const uint32_t (&words)[N])
{
    out.insert(out.end(), std::begin(words), std::end(words));
}

void Put(std::vector<uint32_t>& out, const std::vector<uint32_t>& in, size_t from, size_t to)
{
    out.insert(out.end(), in.begin() + ptrdiff_t(from), in.begin() + ptrdiff_t(to));
}

// SPIR-V header word 3 is the id bound.
constexpr size_t kBound = 3;

struct FillBounds {float right,bottom,top;};
FillBounds ChatBounds(const std::string& xml)
{
    // Settings may change after pipeline compilation. Cover the full chat
    // surface, including the input row, independent of the startup XML.
    return {.65f,-.9999f,2.1f};
}

// World vertex shader: Position.x * k, and stock chat fill quads moved left by (1 - k) in clip space.
bool PatchWorld(std::vector<uint32_t>& code, FillBounds box)
{
    constexpr size_t words = 694, functionStart = 437, positionStore = 625;
    const Geometry* g = Build(Vk);
    if (!g || code.size() != words)
        return false;
    const uint32_t constants[] = {
        0x4002b, 3, 97, Bits(g->k),
        0x4002b, 3, 98, 0x3f800000,
        0x7002c, 4, 99, 97, 98, 98, 98,
    };
    static_assert(chatBackdropDeclarations[16] == 0x69 && chatBackdropDeclarations[17] == 0xbe800000);
    uint32_t declarations[std::size(chatBackdropDeclarations)];
    std::copy(std::begin(chatBackdropDeclarations), std::end(chatBackdropDeclarations), declarations);
    declarations[17] = Bits(g->k - 1.0f);

    declarations[25]=Bits(box.right);
    declarations[29]=Bits(box.bottom);
    declarations[33]=Bits(box.top);
    constexpr uint32_t scale[] = {0x50085, 4, 100, 88, 99};
    std::vector<uint32_t> out;
    out.reserve(words + 256);
    Put(out, code, 0, functionStart);
    Put(out, constants);
    Put(out, declarations);
    // The character preview shares the chat fill UV. Exclude its four
    // corners locally so tall tabs can cross the portrait top row.
    constexpr uint32_t first = chatBackdropBound;
    const uint32_t guards[] = {
        0x4002b, 3, first, Bits(-.650f),
        0x4002b, 3, first+1, Bits(-.4739f),
        0x4002b, 3, first+2, Bits(-.663f),
        0x4002b, 3, first+9, Bits(-.464f),
        0x4002b, 3, first+10, Bits(-.0635f),
        0x4002b, 3, first+11, Bits(-.0535f),
        0x4002b, 3, first+18, Bits(.533f),
        0x4002b, 3, first+19, Bits(.547f),
        0x4002b, 3, first+31, Bits(-.52f),
        0x4002b, 3, first+32, Bits(.35f),
        0x4002b, 3, first+41, Bits(0.f),
    };
    Put(out, guards);
    Put(out, code, functionStart, positionStore);
    Put(out, scale);
    // Insert before the final OpSelect, preserving the existing UV/layer checks.
    constexpr size_t at=std::size(chatBackdropPosition)-15;
    static_assert(chatBackdropPosition[at]==0x600a9 && chatBackdropPosition[at+3]==0x81);
    out.insert(out.end(),chatBackdropPosition,chatBackdropPosition+at);
    const uint32_t predicate[] = {
        0x500ba, 0x65, first+3, 0x6f, first,
        0x500b8, 0x65, first+4, 0x6e, first+1,
        0x500b8, 0x65, first+5, 0x6f, first+2,
        0x500a6, 0x65, first+6, first+4, first+5,
        0x500b8, 0x65, first+20, 0x6f, first+18,
        0x500ba, 0x65, first+21, 0x6f, first+19,
        0x500a6, 0x65, first+22, first+20, first+21,
        0x500a7, 0x65, first+23, first+3, first+22,
        0x500a6, 0x65, first+7, first+23, first+6,
        0x500ba, 0x65, first+12, 0x6e, first+9,
        0x500b8, 0x65, first+13, 0x6e, first+10,
        0x500ba, 0x65, first+14, 0x6e, first+11,
        0x500a7, 0x65, first+15, first+12, first+13,
        0x500a6, 0x65, first+16, first+15, first+14,
        0x500a6, 0x65, first+17, first+16, first+7,
        0x500a7, 0x65, first+8, 0x81, first+17,
        // Location 2 (id 19) carries vertex colour. Keep neutral and blue
        // chat fills, excluding red and green light sprites with the same UV.
        0x50051, 3, first+24, 19, 0,
        0x50051, 3, first+25, 19, 1,
        0x50051, 3, first+26, 19, 2,
        0x500be, 0x65, first+27, first+26, first+24,
        0x500be, 0x65, first+28, first+26, first+25,
        0x500a7, 0x65, first+29, first+27, first+28,
        // The input caret inherits the channel colour. World can have
        // R > G == B. Keep the input bounds and exclude pure red.
        0x500b8, 0x65, first+33, 0x6f, first+31,
        0x500b8, 0x65, first+34, 0x6e, first+32,
        0x500a7, 0x65, first+35, first+33, first+34,
        0x500ba, 0x65, first+36, first+24, first+25,
        0x500be, 0x65, first+37, first+25, first+26,
        0x500ba, 0x65, first+42, first+25, first+41,
        0x500a7, 0x65, first+43, first+37, first+42,
        0x500a7, 0x65, first+38, first+36, first+43,
        0x500a7, 0x65, first+39, first+35, first+38,
        0x500a6, 0x65, first+40, first+29, first+39,
        0x500a7, 0x65, first+30, first+8, first+40,
    };
    Put(out,predicate);
    const auto tail=out.size();
    out.insert(out.end(),chatBackdropPosition+at,std::end(chatBackdropPosition));
    out[tail+3]=first+30;
    Put(out, code, positionStore + 3, words);
    out[kBound] = first+44;
    code.swap(out);
    return true;
}

bool VkWorld(std::vector<uint32_t>& code) { return PatchWorld(code,ChatBounds(Settings())); }

// Presentation shader: swapchain x * k + pixel offset.
bool VkPresent(std::vector<uint32_t>& code)
{
    constexpr size_t words = 3095;
    const Geometry* g = Build(Vk);
    if (!g || code.size() != words)
        return false;
    const uint32_t constants[] = {
        0x4002b, 3, 592, Bits(g->k), 0x4002b, 3, 593, 0x3f800000,
        0x4002b, 3, 594, Bits(g->pixelOffset), 0x4002b, 3, 595, 0,
        0x5002c, 9, 596, 592, 593, 0x5002c, 9, 597, 594, 595,
    };
    constexpr uint32_t position[] = {0x50085, 9, 598, 587, 596, 0x50081, 9, 599, 598, 597};
    std::vector<uint32_t> out;
    out.reserve(words + std::size(constants) + std::size(position));
    Put(out, code, 0, 761);
    Put(out, constants);
    Put(out, code, 761, 3070);
    Put(out, position);
    Put(out, code, 3070, words);
    out[kBound] = 600;
    out[3074 + std::size(constants) + std::size(position)] = 599;
    code.swap(out);
    return true;
}

// Scene copy: UVs of integer-scaled 512x448 inputs become u * k + (1 - k) / 2. The two client builds differ in layout and ids.
bool SceneCopy(std::vector<uint32_t>& code, size_t words, size_t declarationsEnd, size_t inputConstruct, uint32_t a,
               uint32_t bound)
{
    const Geometry* g = Build(Vk);
    if (!g || code.size() != words)
        return false;
    const uint32_t constants[] = {
        0x4002b, 0x3, a, Bits(g->k), 0x4002b, 0x3, a + 1, Bits((1.0f - g->k) / 2),
        0x4002b, 0x8, a + 2, 0x1000, 0x4002b, 0x8, a + 3, 0xe00,
    };
    const uint32_t remapped[] = {
        0x4003d, 0x4, a + 4, 0xd, 0x50067, 0x41, a + 5, a + 4,
        0x33, 0x50051, 0x8, a + 6, a + 5, 0x0, 0x50051, 0x8,
        a + 7, a + 5, 0x1, 0x500aa, 0xc, a + 8, a + 6, a + 2,
        0x500aa, 0xc, a + 9, a + 7, a + 3, 0x500a7, 0xc, a + 10,
        a + 8, a + 9, 0x50051, 0x3, a + 11, 0x18, 0x0, 0x50085,
        0x3, a + 12, a + 11, a, 0x50081, 0x3, a + 13, a + 12,
        a + 1, 0x60052, 0x7, a + 14, a + 13, 0x18, 0x0, 0x600a9,
        0x7, a + 15, a + 10, a + 14, 0x18, 0x50051, 0x3, a + 16,
        0x29, 0x0, 0x50085, 0x3, a + 17, a + 16, a, 0x50081,
        0x3, a + 18, a + 17, a + 1, 0x60052, 0x7, a + 19, a + 18,
        0x29, 0x0, 0x600a9, 0x7, a + 20, a + 10, a + 19, 0x29,
        0xc0050, 0xa, 0x12, 0x15, a + 15, 0x1a, 0x1d, 0x1f,
        0x22, 0x24, 0x27, a + 20,
    };
    std::vector<uint32_t> out;
    out.reserve(words + std::size(constants) + std::size(remapped));
    Put(out, code, 0, declarationsEnd);
    Put(out, constants);
    // Keep the original 8x test. Extend it only to exact game surface sizes.
    uint32_t next = bound;
    for (uint32_t n = 1; n <= 16; ++n) {
        if (n == 8) continue;
        out.insert(out.end(), {0x4002b, 8, next++, 512*n, 0x4002b, 8, next++, 448*n});
    }
    Put(out, code, declarationsEnd, inputConstruct);
    // First 34 words query dimensions and calculate the original boolean.
    constexpr size_t split = 4 + 5 + 5 + 5 + 5 + 5 + 5;
    if (remapped[split] != 0x50051) return false;
    out.insert(out.end(), remapped, remapped + split);
    uint32_t match = a + 10;
    for (uint32_t c = bound; c < bound + 30; c += 2) {
        const uint32_t id = next;
        out.insert(out.end(), {
            0x500aa, 12, id, a+6, c, 0x500aa, 12, id+1, a+7, c+1,
            0x500a7, 12, id+2, id, id+1, 0x500a6, 12, id+3, match, id+2});
        match = id+3;
        next += 4;
    }
    for (size_t i = split; i < std::size(remapped); ++i)
        out.push_back(remapped[i] == a+10 ? match : remapped[i]);
    Put(out, code, inputConstruct + 12, words);
    out[kBound] = next;
    code.swap(out);
    return true;
}

bool VkSceneCopy(std::vector<uint32_t>& code) { return SceneCopy(code, 2600, 603, 696, 0x1c8, 477); }
bool VkSceneCopyCurrent(std::vector<uint32_t>& code) { return SceneCopy(code, 3051, 654, 752, 0x21f, 564); }

void VkWorldResult(bool ok) { Accepted(Vk, true, ok); }
void VkPresentResult(bool ok) { Accepted(Vk, false, ok); }

bool DxWorld(std::vector<unsigned char>& dxbc)
{
    const Geometry* g = Build(Dx);
    if (!g || dxbc.size() != worldStockSize || !(g->k > 0 && g->k <= 1))
        return false;
    std::vector<unsigned char> out(worldWideSize);
    if (!PatchWorldShader(dxbc.data(), out.data(), g->k))
        return false;
    dxbc.swap(out);
    return true;
}

constexpr size_t presentStockSize = 12020;
constexpr uint64_t presentStockHash = 0x6d0cfe2bbdaa44caULL;

// Presentation pixel shader: inserts r13.xy = v1.xy * (k, 1) + (pixel offset, 0) and samples with r13.
bool DxPresent(std::vector<unsigned char>& dxbc)
{
    const Geometry* g = Build(Dx);
    if (!g || dxbc.size() != presentStockSize)
        return false;
    constexpr size_t insertOffset = 1084 + 67 * 4;
    const uint32_t remap[] = {
        0x0f000032, 0x100032, 13, 0x101046, 1, 0x4002, Bits(g->k),
        0x3f800000, 0x3f800000, 0x3f800000, 0x4002, Bits(g->pixelOffset), 0, 0, 0,
    };
    std::vector<unsigned char> out(presentStockSize + sizeof(remap));
    std::memcpy(out.data(), dxbc.data(), insertOffset);
    std::memcpy(out.data() + insertOffset, remap, sizeof(remap));
    std::memcpy(out.data() + insertOffset + sizeof(remap), dxbc.data() + insertOffset, presentStockSize - insertOffset);
    // Container size, chunk sizes, temp count and the sample operand.
    static constexpr struct {
        size_t at;
        unsigned char bytes[8];
        size_t n;
    } fixes[] = {
        {24, {0x30, 0x2f, 0x00, 0x00}, 4},
        {48, {0x94, 0x2e, 0x00, 0x00}, 4},
        {1080, {0x58, 0x2a, 0x00, 0x00}, 4},
        {1088, {0x96, 0x0a, 0x00, 0x00}, 4},
        {1292, {0x0e, 0x00, 0x00, 0x00}, 4},
        {1424, {0x06, 0x01, 0x10, 0x00, 0x0d, 0x00, 0x00, 0x00}, 8},
    };
    for (const auto& f : fixes)
        std::memcpy(out.data() + f.at, f.bytes, f.n);
    dxbc.swap(out);
    return true;
}

void DxWorldResult(bool ok) { Accepted(Dx, true, ok); }
void DxPresentResult(bool ok) { Accepted(Dx, false, ok); }

struct Track {
    const void* list;
    int sign;
    bool sawGameplay, afterShortcuts;
    int scale;
};
// A command buffer or list records on one thread at a time.
thread_local Track t_track[4];
thread_local unsigned t_next;

Track* FindTrack(const void* list)
{
    for (Track& t : t_track)
        if (t.list == list)
            return &t;
    return nullptr;
}

struct ChatClip {
    bool matched;
    uint32_t controls;
};

constexpr uint32_t kControlBits = 0x3fff;
constexpr uint32_t kBodyLow = 1u << 14, kBodyHigh = 1u << 15;

// Bits 0-9 tabs (two rows of five), 10 channel, 11-13 choices, 14-15 the two body layouts.
constexpr ChatClip ClassifyChatClip(int x, int y, int width, int height)
{
    const bool bodyLow = x == 8 && width == 1024 && y == 2280 && height == 536;
    const bool bodyHigh = x == 8 && width == 1024 && y == 2376 && height == 528;
    const bool tab = ((y == 2200 && height == 80) || (y == 2280 && height == 88)) &&
        x >= 8 && x < 1032 && width > 0 && width <= 1032 - x;
    const bool channel = y == 2824 && height == 80 &&
        x >= 8 && x < 152 && width > 0 && width <= 1032 - x;
    const bool choice = x == 0 && width == 152 &&
        ((y == 2560 && height == 96) || ((y == 2640 || y == 2728) && height == 104));
    if (tab) {
        const auto slot = uint32_t(x + 90) / 180;
        return {true, slot < 5 ? 1u << (slot + (y == 2280 ? 5 : 0)) : 0u};
    }
    if (channel)
        return {true, 1u << 10};
    if (choice)
        return {true, 1u << (11 + (y == 2560 ? 0 : (y == 2640 ? 1 : 2)))};
    if (bodyLow || bodyHigh)
        return {true, bodyLow ? kBodyLow : kBodyHigh};
    return {false, 0};
}

// Capture the actual moving controls in HUD units, so hit testing follows the clips.
struct ChatRegions {
    std::atomic<uint64_t> pending[32]{}, visible[32]{};
    void record(int l,int t,int r,int b,bool body) {
        if(l<0 || t<0 || r>4096 || b>3584 || r<=l || b<=t) return;
        uint64_t box=uint64_t(l)|(uint64_t(t)<<13)|(uint64_t(r)<<26)|(uint64_t(b)<<39)|(uint64_t(body)<<52);
        for(auto& entry: pending) {
            uint64_t empty=0;
            if(entry.load()==box || entry.compare_exchange_strong(empty,box)) break;
        }
    }
    void publish(bool armed) {
        for(int i=0;i<32;i++) {
            auto box=pending[i].exchange(0);
            visible[i].store(armed?box:0);
        }
    }
    bool hit(int x,int y,bool wheel) const {
        for(auto& entry:visible) {
            auto v=entry.load();
            if(!v || (!wheel && (v>>52))) continue;
            if(x>=int(v&8191) && y>=int((v>>13)&8191) && x<int((v>>26)&8191) && y<int((v>>39)&8191)) return true;
        }
        return false;
    }
};
ChatRegions regions;
bool CornerGroup(int w,int h) {
    // 212x247 and 231x269 have the same proportions. Allow rounding and edge truncation.
    return w>=240 && h>=280 && w<=3700 && h<=3584 &&
           (std::abs(w-h*.858)<=24+w*.055 || (h==3584 && w>=3050));
}
ChatClip AdaptiveChat(int l,int y,int r,int end) {
    auto known=ClassifyChatClip(l,y,r-l,end-y);
    if(known.matched) return known;
    const int w=r-l, h=end-y;
    if(l<0 || r>4096 || y<0 || end>3584 || w<=0 || h<=0) return {};
    if(l<=32 && w>=240 && h>=64 && end>=1976 && end<3520 && w<=3376)
        return {true,kBodyLow};
    // The editable text has a separate wide clip immediately
    // after the channel button. Its inset and width scale with row height.
    if(y>=1976 && h>=24 && h<=320 && l>32 && l<=640 &&
       l>=h && l<=4*h && w>=5*h && w<=22*h && w<=3376)
        return {true,1u<<10};
    // Short tab, channel and dropdown clips on the left.
    if((y>=832 || (l<=2200 && w>=h*1.35 && w<=h*2.95)) && h>=16 && h<=320 && w>=16 && w<=820 &&
       ((l<=32 && w>=h*.9 && w<=h*3.3) || (l>32 && w>=h*1.35 && w<=h*2.95 && l<=2200)))
        return {true,1u};
    return {};
}

// x, y in HUD units.
bool HitChat(int x, int y, uint32_t controls, bool wheel)
{
    constexpr int tabs[] = {8, 192, 360, 552, 720, 912};
    bool hit = false;
    for (uint32_t i = 0; i < 5; ++i) {
        if (x >= tabs[i] && x < tabs[i + 1]) {
            hit = (y >= 2197 && y < 2283 && (controls & (1u << i))) ||
                  (y >= 2283 && y < 2368 && (controls & (1u << (i + 5))));
            break;
        }
    }
    if (x >= 8 && x < 150) {
        hit |= y >= 2821 && y < 2907 && (controls & (1u << 10));
        constexpr int rows[] = {2564, 2650, 2736, 2821};
        for (uint32_t i = 0; i < 3; ++i)
            hit |= y >= rows[i] && y < rows[i + 1] && (controls & (1u << (i + 11)));
    }
    if (wheel && x >= 8 && x < 1032) {
        hit |= (controls & kBodyLow) && y >= 2280 && y < 2816;
        hit |= (controls & kBodyHigh) && y >= 2376 && y < 2904;
    }
    return hit;
}

} // namespace

static bool ApplyInk(std::vector<uint32_t>& code)
{
    WideInk patch;
    if (!patch.Find(code.data(), code.size())) return false;
    const Geometry* g = Build(Vk);
    if (!g) return false;
    static const auto box = ChatBounds(Settings());
    patch.Set(code, g->k, g->pixelOffset, box.right, box.bottom, box.top);
    return true;
}

const shaderpatch::VkPatch* MatchInk(const uint32_t* words, size_t count)
{
    static const bool combined = Enabled() &&
        GetPrivateProfileIntW(L"celshading", L"enabled", 0, (HomeDir() + L"\\overlay.ini").c_str()) == 1;
    if (!combined) return nullptr;
    static const shaderpatch::VkPatch world{"ultrawide + Inkwell world", 0, 0, ApplyInk, VkWorldResult};
    static const shaderpatch::VkPatch scene{"ultrawide + Inkwell scene copy", 0, 0, ApplyInk, nullptr};
    static const shaderpatch::VkPatch present{"ultrawide + Inkwell presentation", 0, 0, ApplyInk, VkPresentResult};
    WideInk patch;
    if (!patch.Find(words, count)) return nullptr;
    return patch.kind == WideInk::World ? &world : patch.kind == WideInk::Scene ? &scene : &present;
}

bool Enabled()
{
    static const bool enabled = [] {
        const std::wstring ini = HomeDir() + L"\\overlay.ini";
        const bool on = GetPrivateProfileIntW(L"ultrawide", L"enabled", 0, ini.c_str()) == 1;
        if (on)
            Log("ultrawide: enabled in overlay.ini");
        return on;
    }();
    return enabled;
}

void NoteSwapchain(Backend b, uint32_t width, uint32_t height)
{
    if (!Enabled())
        return;
    Side& s = g_side[b];
    std::lock_guard lock(s.lock);
    s.swap.store(Pack(width, height), std::memory_order_relaxed);
    Update(b);
}

void NoteWindow(Backend b, HWND window)
{
    if (!Enabled() || !window)
        return;
    RECT client{};
    if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
        return;
    HWND noWindow = nullptr;
    g_side[b].hwnd.compare_exchange_strong(noWindow, window);
    uint64_t none = 0;
    g_side[b].window.compare_exchange_strong(none, Pack(uint32_t(client.right), uint32_t(client.bottom)));
}

bool Armed(Backend b) { return g_side[b].armed.load(std::memory_order_acquire); }

uint8_t AspectFromSettings(const char* text, size_t size)
{
    const std::string_view all(text, size);
    constexpr std::string_view open = "<aspect_mode>", close = "</aspect_mode>";
    const size_t at = all.find(open);
    if (at == std::string_view::npos)
        return kAspectUnknown;
    const size_t from = at + open.size();
    const size_t to = all.find(close, from);
    if (to == std::string_view::npos || to - from > 32)
        return kAspectUnknown;
    return AspectValue(std::string(all.substr(from, to - from)));
}

uint8_t AspectFromCommandLine(const wchar_t* line)
{
    if (!line)
        return kAspectUnknown;
    const std::wstring_view all(line);
    constexpr std::wstring_view flag = L"--aspect-mode";
    auto space = [](wchar_t c) { return c == L' ' || c == L'\t'; };
    // The last valid switch wins.
    uint8_t mode = kAspectUnknown;
    for (size_t at = 0; at + flag.size() <= all.size(); ++at) {
        if (at > 0 && !space(all[at - 1]) && all[at - 1] != L'"')
            continue;
        if (CompareStringOrdinal(all.data() + at, int(flag.size()), flag.data(), int(flag.size()), TRUE) != CSTR_EQUAL)
            continue;
        size_t i = at + flag.size();
        if (i < all.size() && all[i] != L'=' && !space(all[i]))
            continue;
        while (i < all.size() && (all[i] == L'=' || space(all[i]) || all[i] == L'"'))
            ++i;
        std::string value;
        for (; i < all.size() && !space(all[i]) && all[i] != L'"' && value.size() < 32; ++i)
            value += all[i] < 0x80 ? char(all[i]) : '?';
        const uint8_t v = AspectValue(value);
        if (v != kAspectUnknown)
            mode = v;
        at = i - 1;
    }
    return mode;
}

void NoteAspect(uint8_t aspect)
{
    // An unreadable frame keeps the last mode read.
    if (!Enabled() || aspect == kAspectUnknown || g_aspect.exchange(aspect, std::memory_order_relaxed) == aspect)
        return;
    for (int b = 0; b < 2; ++b) {
        std::lock_guard lock(g_side[b].lock);
        Update(Backend(b));
    }
}

uint8_t State()
{
    if (!Enabled())
        return 0;
    if (g_startAspectWrong.load(std::memory_order_relaxed))
        return 3;
    const bool patched = g_side[Vk].build.load(std::memory_order_relaxed) || g_side[Dx].build.load(std::memory_order_relaxed);
    if (patched && AspectWrong(g_aspect.load(std::memory_order_relaxed)))
        return 3;
    for (const Side& s : g_side)
        if (s.resized.load(std::memory_order_relaxed))
            return 2;
    return Armed(Vk) || Armed(Dx) ? 1 : 0;
}

bool VkSceneRemap(float& k)
{
    if (!Enabled())
        return false;
    const Geometry* g = Build(Vk);
    if (!g)
        return false;
    k = g->k;
    return true;
}

void AddVkPatches(std::vector<shaderpatch::VkPatch>& list)
{
    if (!Enabled())
        return;
    list.push_back({"ultrawide world", 694 * 4, 0xb25268a4d3fc774aULL, VkWorld, VkWorldResult});
    list.push_back({"ultrawide presentation", 3095 * 4, 0xca4658f7d2c85c11ULL, VkPresent, VkPresentResult});
    list.push_back({"ultrawide scene copy", 2600 * 4, 0xa13156e4d8aa7202ULL, VkSceneCopy, nullptr});
    list.push_back({"ultrawide scene copy", 3051 * 4, 0xf1bf00fe4bc1d827ULL, VkSceneCopyCurrent, nullptr});
}

void AddDxPatches(std::vector<shaderpatch::DxPatch>& list)
{
    if (!Enabled())
        return;
    list.push_back({"ultrawide world", worldStockSize, worldStockHash, DxWorld, DxWorldResult});
    list.push_back({"ultrawide presentation", presentStockSize, presentStockHash, DxPresent, DxPresentResult});
}

void HudReset(const void* list)
{
    if (Track* t = FindTrack(list))
        t->list = nullptr;
}

void HudViewport(const void* list, bool hud, int scale)
{
    Track* t = FindTrack(list);
    if (!hud) {
        if (t)
            t->list = nullptr;
        return;
    }
    if (!t) {
        t = &t_track[t_next++ & 3];
        t->list = list;
    }
    t->sign = 0;
    t->scale = scale;
    t->sawGameplay = t->afterShortcuts = false;
}

bool Scissor(Backend b, const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom, HudScissor& out)
{
    if (!Armed(b))
        return false;
    Side& s = g_side[b];
    const Geometry& g = s.geo;
    Track* t = FindTrack(list);
    int scale = t ? t->scale : 8;
    // Work in the game's 512 by 448 units, independently of render resolution.
    // Recognize the map by its inset upper-right anchor and shape.
    auto isMap = [&](int n) {
        if (b != Vk)
            return left==434*n && right==507*n && (top==19*n || top==25*n) && bottom==top+113*n;
        const double w = (double(right)-left)/n, h = (double(bottom)-top)/n;
        return w>=12 && w<=250 && h>=16 && right>=480*n && right<=512*n &&
               top>=0 && top<=96*n && bottom<=400*n && std::abs(w-h*73/113)<=2.5+w*.055;
    };
    if (!t && b == Vk && right>0 && right<=8192) {
        for (int n=1;n<=16;++n) if (isMap(n)) { scale=n; break; }
    }
    const bool map = isMap(scale);
    const int rawLeft = left, rawRight = right;
    const double offset = g.hudOffset * scale / 8.0;
    auto norm = [scale](int x) {
        return scale == 8 ? x : int(std::lround(double(x)/scale))*8;
    };
    left = norm(left); right = norm(right); top = norm(top); bottom = norm(bottom);
    const auto chat = b==Vk && t ? AdaptiveChat(left,top,right,bottom) : ClassifyChatClip(left, top, right - left, bottom - top);
    out = {};
    out.scale = scale;
    if (!t) {
        // Vulkan draws these clips outside the HUD viewport too; they keep the fitted 16:9 area.
        if (b != Vk || (!map && !chat.matched))
            return false;
        out.remap = true;
        out.left = int32_t(std::floor(rawLeft * double(g.k) + offset));
        out.right = int32_t(std::floor(rawRight * double(g.k) + offset));
        return true;
    }
    const int tol = b == Vk && scale != 8 ? 8 : 0;
    auto groupFits = [&](int l,int y,int r,int end) {
        return std::abs(left-l)<=tol && std::abs(top-y)<=tol &&
               std::abs(right-r)<=tol && std::abs(bottom-end)<=tol;
    };
    const bool corner = b==Vk && CornerGroup(right-left,bottom-top);
    const bool mapIcons = (corner && right==4096 && top==0) || groupFits(2248,0,4096,2152);
    const bool status = (corner && left==0 && bottom==3584) || groupFits(0,1608,1696,3584);
    const bool prompts = (corner && right==4096 && bottom==3584) || groupFits(2248,1432,4096,3584);
    // Target the upper-left HUD viewport (the fourth corner). Preserve the
    // in-game padding and move the whole group, including its clip, together.
    // Keep the centered 4:3 viewport and the character preview untouched.
    // Only the first full HUD clip following the shortcuts in a gameplay pass.
    // Status and custom HUD passes may intervene before the interaction group.
    // Probe full HUD clips without moving unmatched draws.
    if (b == Vk && left == 0 && top == 0 && right == 4096 && bottom == 3584)
        out.panelX = -float(offset);
    const bool follow = b==Vk && t->afterShortcuts && left==0 && top==0 && right==4096 && bottom==3584;
    if(mapIcons || map || chat.matched) t->sawGameplay=true;
    // Fields may omit the separate map icon pass. Accept the exact shortcut
    // clip even without earlier gameplay evidence.
    const bool exactShortcuts = groupFits(2560,1792,4096,3584);
    t->afterShortcuts = (t->sawGameplay || exactShortcuts) && prompts && !mapIcons;
    const bool interaction = follow || (corner && left==0 && top==0 && !mapIcons &&
                             right>=768 && right<=3104 && bottom>=896);
    const int sign = chat.matched || status || interaction ? -1 : (map || mapIcons || prompts ? 1 : 0);
    if (b==Vk && sign) {
        if(chat.matched) regions.record(left,top,right,bottom,(chat.controls & (kBodyLow|kBodyHigh))!=0);
    }
    if (chat.controls)
        s.pendingChat.fetch_or(chat.controls, std::memory_order_relaxed);
    if (sign != t->sign) {
        out.setViewport = true;
        out.viewportX = float(sign * offset);
        t->sign = sign;
    }
    if (sign && !follow) {
        const double base = offset + sign * offset;
        out.remap = true;
        out.left = int32_t(std::floor(rawLeft * double(g.k) + base));
        out.right = int32_t(std::floor(rawRight * double(g.k) + base));
    }
    return out.setViewport || out.remap;
}

bool HudSide(const void* list, int& sign)
{
    const Track* t = FindTrack(list);
    if (!t)
        return false;
    sign = t->sign;
    return true;
}

bool HudGeometry(Backend b, float& k, double& hudOffset)
{
    if (!Armed(b))
        return false;
    k = g_side[b].geo.k;
    hudOffset = g_side[b].geo.hudOffset;
    return true;
}

void PublishChat(Backend b)
{
    Side& s = g_side[b];
    if (Armed(b)) {
        if(b==Vk) regions.publish(true);
        s.visibleChat.store(s.pendingChat.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
        return;
    }
    if(b==Vk) regions.publish(false);
    s.visibleChat.store(0, std::memory_order_relaxed);
    if (s.idlePresents.load(std::memory_order_relaxed) > 600 ||
        s.idlePresents.fetch_add(1, std::memory_order_relaxed) != 600)
        return;
    std::lock_guard lock(s.lock);
    if (s.idleLogged || s.armed.load(std::memory_order_relaxed))
        return;
    s.idleLogged = true;
    const uint64_t swap = s.swap.load(std::memory_order_relaxed);
    Log("ultrawide: %s off at %ux%u: world shader %s, presentation shader %s", kName[b], Width(swap), Height(swap),
        s.world ? "patched" : "not patched", s.present ? "patched" : "not patched");
}

bool RouteChatMouse(HWND window, UINT message, WPARAM wParam, LPARAM& position, LPARAM& moveTo)
{
    // Window thread only.
    static bool dragging = false;
    const bool wheel = message == WM_MOUSEWHEEL;
    if (!wheel && message != WM_MOUSEMOVE && message != WM_LBUTTONDOWN && message != WM_LBUTTONUP &&
        message != WM_LBUTTONDBLCLK)
        return false;
    if (!Enabled())
        return false;
    const Backend b = renderer::Active() == renderer::Dx12 ? Dx : Vk;
    Side& s = g_side[b];
    const uint32_t controls = s.visibleChat.load(std::memory_order_relaxed);
    const bool held = dragging && ((message == WM_MOUSEMOVE && (wParam & MK_LBUTTON)) || message == WM_LBUTTONUP);
    if (message == WM_LBUTTONUP || (message == WM_MOUSEMOVE && !(wParam & MK_LBUTTON)))
        dragging = false;
    if (!held && !(controls & (wheel ? ~0u : kControlBits)))
        return false;
    if (!Armed(b)) {
        dragging = false;
        return false;
    }
    const Geometry& g = s.geo;
    RECT client{};
    if (!GetClientRect(window, &client) || uint32_t(client.right) != g.width || uint32_t(client.bottom) != g.height) {
        dragging = false;
        return false;
    }
    POINT p{static_cast<short>(LOWORD(position)), static_cast<short>(HIWORD(position))};
    if (wheel && !ScreenToClient(window, &p))
        return false;
    bool hit = held;
    if (!hit && p.x >= 0 && p.y >= 0) {
        // The chat keeps the fitted 16:9 HUD scale: the client height spans 3584 units.
        const int x = int(int64_t(p.x) * 4096 * 9 / (int64_t(g.height) * 16));
        const int y = int(int64_t(p.y) * 3584 / int64_t(g.height));
        hit = b==Vk ? regions.hit(x,y,wheel) : HitChat(x, y, controls, wheel);
    }
    if (!hit)
        return false;
    if (message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK)
        dragging = true;
    POINT moved{p.x + g.mouseOffset, p.y};
    moveTo = MAKELPARAM(moved.x, moved.y);
    if (wheel) {
        if (!ClientToScreen(window, &moved))
            return false;
        position = MAKELPARAM(moved.x, moved.y);
    } else {
        position = moveTo;
    }
    return true;
}

} // namespace cg::ultrawide

extern "C" int CgWideCelVulkan() { return cg::renderer::Active() == cg::renderer::Vulkan; }
