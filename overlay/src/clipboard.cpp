#include "clipboard.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "imgui.h"
#include "log.h"

namespace cg::clipboard {
namespace {

using Text = std::shared_ptr<const std::string>;

constexpr size_t kMaxBytes = 1u << 20;
constexpr auto kPoll = std::chrono::milliseconds(100);
constexpr ULONGLONG kTypingGraceMs = 300;
constexpr ULONGLONG kIdleExitMs = 2000;
constexpr ULONGLONG kRetryMs = 500;
// Without a sequence number (no clipboard access on this window station) the text is read again at most this often.
constexpr ULONGLONG kBlindRereadMs = 1000;

struct State {
    std::mutex lock;
    std::condition_variable wake;
    bool running = false;
    bool refresh = false;
    ULONGLONG typingAt = 0;
    Text write;
    Text text;
    bool known = false;
    DWORD seq = 0;
};

// Never freed: a detached worker can outlive static destruction at process exit.
State& S()
{
    static State* s = new State;
    return *s;
}

// Render thread; ImGui keeps the returned pointer until its next clipboard call.
Text g_held;
bool g_typing = false;
std::atomic<int> g_note{0}, g_notes{0};

enum Note { kNone, kHung, kHungCopy, kBusy, kCopyFailed, kLong, kTooLong, kNoThread };

// A line when the problem changes, so a stuck clipboard logs once and not on every retry.
void Report(Note n, const char* text)
{
    if (g_note.exchange(n, std::memory_order_relaxed) != n && g_notes.fetch_add(1, std::memory_order_relaxed) < 50)
        Log("clipboard: %s", text);
}

void Recovered()
{
    const int was = g_note.exchange(kNone, std::memory_order_relaxed);
    if ((was == kHung || was == kHungCopy || was == kBusy || was == kCopyFailed) && g_notes.fetch_add(1, std::memory_order_relaxed) < 50)
        Log("clipboard: working again");
}

bool Open()
{
    for (int i = 0; i < 5; i++) {
        if (OpenClipboard(nullptr))
            return true;
        Sleep(10);
    }
    return false;
}

std::string Utf8(const wchar_t* w, size_t n)
{
    // One UTF-16 unit never takes more than three UTF-8 bytes.
    if (n > kMaxBytes / 3 && WideCharToMultiByte(CP_UTF8, 0, w, (int)std::min(n, kMaxBytes + 1), nullptr, 0, nullptr, nullptr) > (int)kMaxBytes) {
        n = kMaxBytes / 3;
        if (IS_HIGH_SURROGATE(w[n - 1]))
            n--;
        Report(kLong, "text over 1 MB, only the first part is kept");
    }
    std::string out;
    const int len = n ? WideCharToMultiByte(CP_UTF8, 0, w, (int)n, nullptr, 0, nullptr, nullptr) : 0;
    if (len > 0) {
        out.resize((size_t)len);
        WideCharToMultiByte(CP_UTF8, 0, w, (int)n, out.data(), len, nullptr, nullptr);
    }
    return out;
}

// Worker only. False leaves the cache as it was.
bool Read(Text& out)
{
    // Delayed rendering sends the owner WM_RENDERFORMAT and waits for it; skip owners that stopped answering.
    const HWND owner = GetClipboardOwner();
    if (owner && IsHungAppWindow(owner)) {
        Report(kHung, "the program that owns the clipboard is not responding; paste waits for it");
        return false;
    }
    if (!Open()) {
        Report(kBusy, "another program holds the clipboard open; reading again later");
        return false;
    }
    out.reset();
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        const size_t cap = GlobalSize(h) / sizeof(wchar_t);
        if (auto w = (const wchar_t*)GlobalLock(h)) {
            size_t n = 0;
            while (n < cap && w[n])
                n++;
            try {
                out = std::make_shared<const std::string>(Utf8(w, n));
            } catch (...) {
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return true;
}

bool Write(const std::string& s)
{
    // EmptyClipboard sends the owner WM_DESTROYCLIPBOARD, which can block on a hung owner.
    const HWND owner = GetClipboardOwner();
    if (owner && IsHungAppWindow(owner)) {
        Report(kHungCopy, "the program that owns the clipboard is not responding; copy failed");
        return false;
    }
    const int n = s.empty() ? 0 : MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, ((size_t)n + 1) * sizeof(wchar_t));
    auto w = h ? (wchar_t*)GlobalLock(h) : nullptr;
    if (!w) {
        if (h)
            GlobalFree(h);
        Report(kCopyFailed, "copy failed, out of memory");
        return false;
    }
    if (n)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w, n);
    w[n] = 0;
    GlobalUnlock(h);
    if (!Open()) {
        GlobalFree(h);
        Report(kCopyFailed, "copy failed, the clipboard is busy");
        return false;
    }
    const bool ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, h);
    if (!ok) {
        GlobalFree(h);
        Report(kCopyFailed, "copy failed, the clipboard is busy");
    }
    CloseClipboard();
    return ok;
}

void Worker()
{
    State& s = S();
    std::unique_lock<std::mutex> lk(s.lock);
    ULONGLONG lastRead = 0, retryAt = 0;
    for (;;) {
        if (!s.write && !s.refresh)
            s.wake.wait_for(lk, kPoll);
        const ULONGLONG now = GetTickCount64();
        if (Text text = std::move(s.write)) {
            lk.unlock();
            const bool ok = Write(*text);
            const DWORD seq = GetClipboardSequenceNumber();
            if (ok)
                Recovered();
            lk.lock();
            if (ok && !s.write) {
                s.text = std::move(text);
                s.seq = seq;
                s.known = true;
            }
            continue;
        }
        if (now - s.typingAt >= kTypingGraceMs && !s.refresh) {
            if (now - s.typingAt < kIdleExitMs)
                continue;
            s.running = false;
            return;
        }
        if (now < retryAt && !s.refresh)
            continue;
        lk.unlock();
        const DWORD seq = GetClipboardSequenceNumber();
        lk.lock();
        if (!s.refresh && s.known && (seq ? seq == s.seq : now - lastRead < kBlindRereadMs))
            continue;
        s.refresh = false;
        lk.unlock();
        Text text;
        const bool ok = Read(text);
        lastRead = GetTickCount64();
        if (ok)
            Recovered();
        lk.lock();
        retryAt = ok ? 0 : lastRead + kRetryMs;
        if (ok && !s.write) {
            s.text = std::move(text);
            s.seq = seq;
            s.known = true;
        }
    }
}

// Called with the state lock held.
void StartLocked(State& s)
{
    if (s.running)
        return;
    s.running = true;
    try {
        std::thread(Worker).detach();
    } catch (...) {
        s.running = false;
        Report(kNoThread, "worker thread could not start");
    }
}

const char* GetText(ImGuiContext*)
{
    State& s = S();
    const DWORD seq = GetClipboardSequenceNumber();
    Text text;
    {
        std::lock_guard<std::mutex> lk(s.lock);
        if (s.write) {
            text = s.write;
        } else if (s.known && (!seq || seq == s.seq)) {
            text = s.text;
        } else {
            // Stale: paste nothing rather than older text; the worker reads the new text now.
            s.refresh = true;
            s.typingAt = GetTickCount64();
            StartLocked(s);
            s.wake.notify_one();
        }
    }
    g_held = std::move(text);
    return g_held ? g_held->c_str() : nullptr;
}

void SetText(ImGuiContext*, const char* text)
{
    if (!text)
        return;
    const size_t n = strlen(text);
    if (n > kMaxBytes) {
        Report(kTooLong, "copy over 1 MB, not copied");
        return;
    }
    Text copy;
    try {
        copy = std::make_shared<const std::string>(text, n);
    } catch (...) {
        return;
    }
    State& s = S();
    std::lock_guard<std::mutex> lk(s.lock);
    s.write = std::move(copy);
    s.typingAt = GetTickCount64();
    StartLocked(s);
    s.wake.notify_one();
}

} // namespace

void Install()
{
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    pio.Platform_GetClipboardTextFn = &GetText;
    pio.Platform_SetClipboardTextFn = &SetText;
}

void Tick(bool typing)
{
    if (!typing) {
        g_typing = false;
        return;
    }
    const bool started = !g_typing;
    g_typing = true;
    State& s = S();
    std::lock_guard<std::mutex> lk(s.lock);
    s.typingAt = GetTickCount64();
    if (started)
        s.refresh = true;
    StartLocked(s);
    if (started)
        s.wake.notify_one();
}

} // namespace cg::clipboard
