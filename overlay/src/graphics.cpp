#include "graphics.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "crt.h"
#include "log.h"
#include "memory.h"
#include "overlay.h"
#include "ultrawide.h"

namespace cg::graphics {
namespace {

constexpr UINT kRunMsg = WM_APP + 0x0C47;
constexpr size_t kMaxQueued = 32;
constexpr uint32_t kAppProbe = 0x2400;
constexpr uint32_t kDispatcherScan = 0x4000;
constexpr ULONGLONG kCaptureTimeoutMs = 10000;
constexpr ULONGLONG kCaptureRetryMs = 5000;
// Root mode still being decided, which takes a few ms after host start on most systems.
constexpr ULONGLONG kModeRetryMs = 500;
constexpr int kCaptureFailures = 3;
// A watch that saw no window event (a minimised or unfocused game) is armed again later, up to this far apart.
constexpr ULONGLONG kIdleRetryMaxMs = 60000;

// Window-event handler: void(App* rcx, ..., r9 = event). Calls the console executor.
constexpr const char* kDispatcherSig =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC ?? ?? ?? ?? 48 8D AC 24 ?? ?? ?? ?? 44 0F 29 8D ?? ?? ?? ?? "
    "44 0F 29 85 ?? ?? ?? ?? 0F 29 BD ?? ?? ?? ?? 66 0F 7F B5 ?? ?? ?? ?? 48 C7 85 ?? ?? ?? ?? FE FF FF FF "
    "4C 89 8D ?? ?? ?? ?? 48 89 D7 48 89 CE 80 B9 ?? ?? ?? ?? 00 75";
// The handler's first test, cmp byte [rcx+disp32],0, reads the client's "UI hidden" byte (F12).
constexpr uint32_t kDispatcherHideAt = 0x54;
// F12 case: movzx eax, byte [rsi+disp32]; F12 = winit KeyCode 0xAA, PrintScreen 0x75.
constexpr const char* kHideKeySig = "0F B6 86 ?? ?? ?? ?? 81 FA AA 00 00 00 0F 84 ?? ?? ?? ?? 83 FA 75 75";
constexpr uint32_t kHideKeyAt = 3;
// F12 toggle: xor al,1; mov [rsi+disp32],al.
constexpr const char* kHideToggleSig = "40 08 F9 75 ?? 34 01 88 86 ?? ?? ?? ?? C7 86 ?? ?? ?? ?? FF FF FF FF";
constexpr uint32_t kHideToggleAt = 9;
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
// App capture, render thread only. Commands and the hidden-UI read both need App.
uint8_t g_appState = kIdle;
bool g_located = false;
int g_slot = -1;
int g_captureFailures = 0;
ULONGLONG g_idleRetryMs = kCaptureRetryMs;
ULONGLONG g_armedAt = 0, g_retryAt = 0;
uint32_t g_hideOffset = 0;
// Game object fat pointer (data, vtable) in App, read from the handler; null until the game exists.
uint32_t g_coreSlot = 0;
std::atomic<uint8_t> g_hidden{0};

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

// mov rcx,[rsi+d]; mov rax,[rsi+d+8]: every such load in the handler must use the same d.
uint32_t CoreSlot(uint64_t function)
{
    static uint8_t code[kDispatcherScan];
    const uint32_t n = memory::Read(function, code, sizeof(code));
    uint32_t slot = 0;
    for (uint32_t i = 0; i + 14 <= n; i++) {
        if (code[i] != 0x48 || code[i + 1] != 0x8B || code[i + 2] != 0x8E || code[i + 7] != 0x48 || code[i + 8] != 0x8B
            || code[i + 9] != 0x86)
            continue;
        uint32_t a, b;
        memcpy(&a, code + i + 3, 4);
        memcpy(&b, code + i + 10, 4);
        if (b != a + 8)
            continue;
        if (slot && slot != a)
            return 0;
        slot = a;
    }
    return slot && slot + 16 <= kAppProbe ? slot : 0;
}

bool Locate()
{
    g_dispatcher = memory::Resolve("cg.graphics.dispatcher", kDispatcherSig);
    g_executor = memory::Resolve("cg.graphics.executor", kExecutorSig);
    if (!g_dispatcher || !g_executor || !PassesApp(g_dispatcher, g_executor))
        return false;
    g_coreSlot = CoreSlot(g_dispatcher);
    return true;
}

uint32_t DispU32(uint64_t match, uint32_t at)
{
    uint32_t v = 0;
    return match && memory::Read(match + at, &v, sizeof(v)) == sizeof(v) ? v : 0;
}

// All three sites must name the same App field, inside the probed App range.
uint32_t LocateHide()
{
    const uint32_t a = DispU32(g_dispatcher, kDispatcherHideAt);
    const uint32_t b = DispU32(memory::Resolve("cg.graphics.hidekey", kHideKeySig), kHideKeyAt);
    const uint32_t c = DispU32(memory::Resolve("cg.graphics.hidetoggle", kHideToggleSig), kHideToggleAt);
    if (!a || a != b || a != c || a >= kAppProbe) {
        Log("graphics: the client's hidden-UI flag was not found (0x%X 0x%X 0x%X); plugins ignore F12", a, b, c);
        return 0;
    }
    return a;
}

// Last arm refusal; kSlotBusy when every slot was busy.
uint32_t ArmCapture()
{
    uint32_t reason = memory::kSlotBusy;
    for (int slot = 3; slot >= 0; slot--) {
        if (memory::ArmEx(slot, g_dispatcher, &reason)) {
            g_slot = slot;
            g_armedAt = GetTickCount64();
            return memory::kArmed;
        }
        if (reason != memory::kSlotBusy)
            break;
    }
    return reason;
}

bool PermanentRefusal(uint32_t reason)
{
    return reason == memory::kOutsideImage || reason == memory::kNotPatchable || reason == memory::kArmUnavailable ||
           reason == memory::kNoThreadArmed;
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

void CaptureTick()
{
    if (g_appState == kReady || g_appState == kUnavailable)
        return;
    const ULONGLONG now = GetTickCount64();
    if (g_appState == kIdle) {
        if (now < g_retryAt)
            return;
        if (!g_located) {
            g_located = true;
            if (!Locate()) {
                g_appState = kUnavailable;
                Log("graphics: client functions not found on this client build");
                return;
            }
            g_hideOffset = LocateHide();
        }
        const uint32_t reason = ArmCapture();
        if (reason == memory::kArmed) {
            g_appState = kLocating;
        } else if (PermanentRefusal(reason)) {
            g_appState = kUnavailable;
            GiveUp("memory watches are not available on this system");
        } else {
            g_retryAt = now + (reason == memory::kArmPending ? kModeRetryMs : kCaptureRetryMs);
        }
        return;
    }
    uint64_t args[5] = {};
    uint64_t hits = 0;
    memory::Latest(g_slot, args, &hits);
    const bool timedOut = hits == 0 && now - g_armedAt > kCaptureTimeoutMs;
    if (hits == 0 && !timedOut)
        return;
    memory::Disarm(g_slot);
    g_slot = -1;
    if (timedOut) {
        g_appState = kIdle;
        g_retryAt = now + g_idleRetryMs;
        g_idleRetryMs = std::min(g_idleRetryMs * 2, kIdleRetryMaxMs);
        return;
    }
    if (!memory::Probe(args[0], kAppProbe)) {
        g_appState = ++g_captureFailures >= kCaptureFailures ? kUnavailable : kIdle;
        g_retryAt = now + kCaptureRetryMs;
        if (g_appState == kUnavailable)
            Log("graphics: the client's settings were not found");
        return;
    }
    g_app = args[0];
    g_appState = kReady;
    Log("graphics: client found");
}

void ReadHidden()
{
    uint8_t b = 0;
    if (g_appState != kReady || !g_hideOffset || memory::Read(g_app + g_hideOffset, &b, 1) != 1 || b > 1)
        b = 0;
    g_hidden.store(b);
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

uint8_t UiHidden() { return g_hidden.load(); }

void Tick()
{
    CaptureTick();
    ReadHidden();
    if (g_appState == kUnavailable)
        crt::ClientUnavailable("the client was not found");
    else
        crt::Tick(g_appState == kReady ? g_app : 0);
    if (ultrawide::Enabled()) {
        const crt::State c = crt::Get();
        ultrawide::NoteAspect(c.available ? c.aspect : ultrawide::kAspectUnknown);
    }
    const uint8_t state = g_state.load();
    if (state == kUnavailable)
        return;
    if (g_appState == kUnavailable) {
        GiveUp("the client was not found");
        return;
    }
    if (!Pending())
        return;
    if (state == kIdle) {
        // Commands run on the window thread between frames; that needs the client to render there.
        if (GetCurrentThreadId() != overlay::WindowThread()) {
            GiveUp("the client renders on another thread");
            return;
        }
        g_state.store(kLocating);
    }
    if (g_appState != kReady)
        return;
    if (state != kReady) {
        g_state.store(kReady);
        Log("graphics: ready");
    }
    PostRun();
}

bool OnMessage(UINT msg, bool inFrame)
{
    if (msg != kRunMsg)
        return false;
    g_posted.store(false);
    if (g_state.load() != kReady || inFrame)
        return true;
    if (!g_coreSlot) {
        GiveUp("the client's settings object was not found");
        return true;
    }
    uint64_t core[2] = {};
    if (memory::Read(g_app + g_coreSlot, core, sizeof(core)) != sizeof(core) || !core[0] || !core[1])
        return true;
    if (!InClient(core[1])) {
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
