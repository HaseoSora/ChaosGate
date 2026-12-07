#include "graphics.h"

#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "log.h"
#include "memory.h"
#include "overlay.h"

namespace cg::graphics {
namespace {

constexpr UINT kRunMsg = WM_APP + 0x0C47;
constexpr size_t kMaxQueued = 32;
constexpr uint32_t kAppProbe = 0x2400;
constexpr uint32_t kDispatcherScan = 0x4000;
constexpr ULONGLONG kCaptureTimeoutMs = 10000;
constexpr int kCaptureAttempts = 3;
// App+0x2260/+0x2268: renderer object and its vtable; null until the renderer exists.
constexpr uint64_t kRendererSlot = 0x2260;

// Window-event handler: void(App* rcx, ..., r9 = event). Calls the console executor.
constexpr const char* kDispatcherSig =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC ?? ?? ?? ?? 48 8D AC 24 ?? ?? ?? ?? 44 0F 29 8D ?? ?? ?? ?? "
    "44 0F 29 85 ?? ?? ?? ?? 0F 29 BD ?? ?? ?? ?? 66 0F 7F B5 ?? ?? ?? ?? 48 C7 85 ?? ?? ?? ?? FE FF FF FF "
    "4C 89 8D ?? ?? ?? ?? 48 89 D7 48 89 CE 80 B9 ?? ?? ?? ?? 00 75";
// void(String* out, App* app, const u8* cmd, usize len); no enable check inside.
constexpr const char* kExecutorSig =
    "55 41 57 41 56 56 57 53 48 81 EC ?? ?? ?? ?? 48 8D AC 24 ?? ?? ?? ?? 44 0F 29 A5 ?? ?? ?? ?? "
    "44 0F 29 9D ?? ?? ?? ?? 44 0F 29 95 ?? ?? ?? ?? 44 0F 29 8D ?? ?? ?? ?? 44 0F 29 85 ?? ?? ?? ??";

enum class Arg { OnOff, Number, Filter };
struct Allowed {
    const char* name;
    Arg arg;
    double min, max;
};
// Display-only commands the client's Options menu does not offer.
constexpr Allowed kAllowed[] = {
    {"hdr", Arg::OnOff, 0, 0},
    {"exposure", Arg::Number, 0.5, 2.0},
    {"ssao", Arg::Number, 0.0, 1.0},
    {"shadow_distance", Arg::Number, 0.0, 24000.0},
    {"distant_lod", Arg::OnOff, 0, 0},
    {"presentation_filter", Arg::Filter, 0, 0},
    {"deflicker", Arg::OnOff, 0, 0},
};

enum : uint8_t { kIdle = 0, kLocating = 1, kReady = 2, kUnavailable = 3 };

std::atomic<uint8_t> g_state{kIdle};
std::atomic<bool> g_posted{false};
std::atomic<ULONGLONG> g_postedAt{0};
// A run request lost to a window rebind is sent again after this long.
constexpr ULONGLONG kRepostMs = 500;
std::mutex g_lock;
std::deque<std::string> g_queue;
uint64_t g_dispatcher = 0, g_executor = 0, g_app = 0;
int g_slot = -1;
int g_attempts = 0;
ULONGLONG g_armedAt = 0;

// Rust String: capacity, pointer, length.
struct RustString {
    uint64_t cap;
    const char* ptr;
    uint64_t len;
};

bool Canonical(const char* in, std::string& out)
{
    if (!in)
        return false;
    char name[32] = {}, value[32] = {}, extra[2] = {};
    if (sscanf(in, " %31s %31s %1s", name, value, extra) != 2)
        return false;
    for (const Allowed& a : kAllowed) {
        if (strcmp(name, a.name) != 0)
            continue;
        switch (a.arg) {
            case Arg::OnOff:
                if (strcmp(value, "on") != 0 && strcmp(value, "off") != 0)
                    return false;
                out = std::string(a.name) + " " + value;
                return true;
            case Arg::Filter:
                if (strcmp(value, "linear") != 0 && strcmp(value, "nearest") != 0)
                    return false;
                out = std::string(a.name) + " " + value;
                return true;
            case Arg::Number: {
                double v = 0;
                const char* end = value + strlen(value);
                auto [p, ec] = std::from_chars(value, end, v);
                if (ec != std::errc() || p != end || !std::isfinite(v) || v < a.min || v > a.max)
                    return false;
                v += 0.0;
                char buf[32];
                auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, 3);
                if (r.ec != std::errc())
                    return false;
                out = std::string(a.name) + " " + std::string(buf, r.ptr);
                return true;
            }
        }
    }
    return false;
}

bool InClient(uint64_t addr)
{
    uint64_t base = 0, size = 0;
    return memory::ClientImage(&base, &size) && addr >= base && addr - base < size;
}

// The handler must pass its App to the executor: mov rdx, rsi; call executor.
bool PassesApp(uint64_t function, uint64_t target)
{
    static uint8_t code[kDispatcherScan];
    const uint32_t n = memory::Read(function, code, sizeof(code));
    for (uint32_t i = 3; i + 5 <= n; i++) {
        if (code[i] != 0xE8 || code[i - 3] != 0x48 || code[i - 2] != 0x89 || code[i - 1] != 0xF2)
            continue;
        int32_t rel;
        memcpy(&rel, code + i + 1, 4);
        if (function + i + 5 + (int64_t)rel == target)
            return true;
    }
    return false;
}

bool Locate()
{
    g_dispatcher = memory::Resolve("cg.graphics.dispatcher", kDispatcherSig);
    g_executor = memory::Resolve("cg.graphics.executor", kExecutorSig);
    return g_dispatcher && g_executor && PassesApp(g_dispatcher, g_executor);
}

bool ArmCapture()
{
    for (int slot = 3; slot >= 0; slot--) {
        if (memory::Arm(slot, g_dispatcher)) {
            g_slot = slot;
            g_armedAt = GetTickCount64();
            return true;
        }
    }
    return false;
}

void GiveUp(const char* why)
{
    Log("graphics: %s; live display settings are off for this session", why);
    g_state.store(kUnavailable);
    std::lock_guard<std::mutex> l(g_lock);
    g_queue.clear();
}

bool Pending()
{
    std::lock_guard<std::mutex> l(g_lock);
    return !g_queue.empty();
}

void PostRun()
{
    if (g_posted.load() && GetTickCount64() - g_postedAt.load() < kRepostMs)
        return;
    g_posted.store(true);
    g_postedAt.store(GetTickCount64());
    HWND h = overlay::Hwnd();
    if (!h || !PostMessageW(h, kRunMsg, 0, 0))
        g_posted.store(false);
}

int AccessViolationOnly(DWORD code)
{
    return code == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

// No C++ objects here: __try needs a frame without unwinding. Only access violations are caught;
// a client panic stays fatal.
bool Execute(uint64_t executor, RustString* out, uint64_t app, const char* cmd, size_t len)
{
    using Fn = void (*)(RustString*, uint64_t, const char*, size_t);
    __try
    {
        reinterpret_cast<Fn>(executor)(out, app, cmd, len);
        return true;
    }
    __except (AccessViolationOnly(GetExceptionCode()))
    {
        return false;
    }
}

} // namespace

uint8_t Command(const char* cmd)
{
    std::string c;
    if (!Canonical(cmd, c) || g_state.load() == kUnavailable)
        return 0;
    const std::string name = c.substr(0, c.find(' '));
    {
        std::lock_guard<std::mutex> l(g_lock);
        for (auto it = g_queue.begin(); it != g_queue.end();) {
            if (it->compare(0, it->find(' '), name) == 0)
                it = g_queue.erase(it);
            else
                ++it;
        }
        if (g_queue.size() >= kMaxQueued)
            return 0;
        g_queue.push_back(c);
    }
    return 1;
}

uint8_t State() { return g_state.load(); }

void Tick()
{
    const uint8_t state = g_state.load();
    if (state == kUnavailable)
        return;
    if (state == kReady) {
        if (Pending())
            PostRun();
        return;
    }
    if (state == kIdle) {
        if (!Pending())
            return;
        // Commands run on the window thread between frames; that needs the client to render there.
        if (GetCurrentThreadId() != overlay::WindowThread()) {
            GiveUp("the client renders on another thread");
            return;
        }
        if (!g_executor && !Locate()) {
            GiveUp("client functions not found on this client build");
            return;
        }
        if (g_attempts >= kCaptureAttempts) {
            GiveUp("the client's settings were not found");
            return;
        }
        if (ArmCapture()) {
            g_attempts++;
            g_state.store(kLocating);
        }
        return;
    }
    uint64_t args[5] = {};
    uint64_t hits = 0;
    memory::Latest(g_slot, args, &hits);
    if (hits == 0) {
        if (GetTickCount64() - g_armedAt > kCaptureTimeoutMs) {
            memory::Disarm(g_slot);
            g_slot = -1;
            g_state.store(kIdle);
        }
        return;
    }
    memory::Disarm(g_slot);
    g_slot = -1;
    if (!memory::Probe(args[0], kAppProbe)) {
        g_state.store(kIdle);
        return;
    }
    g_app = args[0];
    g_state.store(kReady);
    Log("graphics: ready");
}

bool OnMessage(UINT msg, bool inFrame)
{
    if (msg != kRunMsg)
        return false;
    g_posted.store(false);
    if (g_state.load() != kReady || inFrame)
        return true;
    uint64_t renderer[2] = {};
    if (memory::Read(g_app + kRendererSlot, renderer, sizeof(renderer)) != sizeof(renderer) || !renderer[0] || !renderer[1])
        return true;
    if (!InClient(renderer[1])) {
        GiveUp("the client's settings object looks wrong");
        return true;
    }
    for (;;) {
        std::string cmd;
        {
            std::lock_guard<std::mutex> l(g_lock);
            if (g_queue.empty())
                break;
            cmd = std::move(g_queue.front());
            g_queue.pop_front();
        }
        // The reply buffer belongs to the client's allocator and is left to it.
        RustString out{0, reinterpret_cast<const char*>(1), 0};
        if (!Execute(g_executor, &out, g_app, cmd.data(), cmd.size())) {
            Log("graphics: '%s' faulted", cmd.c_str());
            GiveUp("a command faulted");
            break;
        }
        std::string reply;
        if (out.len > 0 && out.len < 512 && memory::Probe((uint64_t)out.ptr, (uint32_t)out.len))
            reply.assign(out.ptr, out.len);
        for (char& ch : reply)
            if (ch == '\r' || ch == '\n')
                ch = ' ';
        Log("graphics: %s -> %s", cmd.c_str(), reply.c_str());
    }
    return true;
}

} // namespace cg::graphics
