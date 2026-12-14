#include "login.h"

#include <wincrypt.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "log.h"

namespace cg::login {
namespace {

constexpr char kEntropy[] = "ChaosGate login v1";
constexpr DWORD kCharGapMs = 25;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_used{false};
// The saved name is checked once per login.dat write time.
std::mutex g_checkLock;
ULONGLONG g_checkedStamp = 0;
bool g_createName = false;

std::wstring FilePath() { return HomeDir() + L"\\login.dat"; }

std::wstring Widen(const char* s, int n)
{
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s, n, nullptr, 0), L'\0');
    if (!w.empty())
        MultiByteToWideChar(CP_UTF8, 0, s, n, w.data(), (int)w.size());
    return w;
}

void Wipe(std::wstring& s)
{
    SecureZeroMemory(s.data(), s.size() * sizeof(wchar_t));
    s.clear();
}

// Plaintext layout: UTF-8 username, NUL, UTF-8 password.
bool Load(std::wstring& user, std::wstring& pass)
{
    HANDLE f = CreateFileW(FilePath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    std::vector<BYTE> blob;
    LARGE_INTEGER size{};
    DWORD read = 0;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < 65536) {
        blob.resize((size_t)size.QuadPart);
        if (!ReadFile(f, blob.data(), (DWORD)blob.size(), &read, nullptr) || read != blob.size())
            blob.clear();
    }
    CloseHandle(f);
    if (blob.empty())
        return false;

    DATA_BLOB in{(DWORD)blob.size(), blob.data()};
    DATA_BLOB entropy{sizeof(kEntropy) - 1, (BYTE*)kEntropy};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return false;
    const char* p = (const char*)out.pbData;
    const int n = (int)out.cbData;
    int z = 0;
    while (z < n && p[z] != '\0')
        ++z;
    const bool ok = z > 0 && z < n - 1;
    if (ok) {
        user = Widen(p, z);
        pass = Widen(p + z + 1, n - z - 1);
    }
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok;
}

bool KeysReleased(UINT hotkey)
{
    for (int vk : {VK_CONTROL, VK_SHIFT, VK_MENU, VK_LWIN, VK_RWIN, VK_LBUTTON, (int)hotkey})
        if (GetAsyncKeyState(vk) & 0x8000)
            return false;
    return true;
}

bool LogShowsLogin(const std::wstring& log);

// The client logs its first town or field load, which only happens after login.
bool PastLogin()
{
    wchar_t exe[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
    std::wstring root(exe, n);
    for (int up = 0; up < 2; ++up) {
        size_t cut = root.find_last_of(L'\\');
        if (cut == std::wstring::npos)
            return false;
        root.resize(cut);
    }
    return LogShowsLogin(root + L"\\Logs\\Public\\client-" + std::to_wstring(GetCurrentProcessId()) + L".log");
}

bool LogShowsLogin(const std::wstring& log)
{
    HANDLE f = CreateFileW(log.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    std::string text;
    char buf[65536];
    DWORD read = 0;
    bool found = false;
    while (!found && text.size() < (16u << 20) && ReadFile(f, buf, sizeof(buf), &read, nullptr) && read > 0) {
        size_t from = text.size() > 64 ? text.size() - 64 : 0;
        text.append(buf, read);
        found = text.find("::fragment_town", from) != std::string::npos || text.find("::fragment_field", from) != std::string::npos;
    }
    CloseHandle(f);
    return found;
}

bool SendPair(INPUT down)
{
    INPUT in[2] = {down, down};
    in[1].ki.dwFlags |= KEYEVENTF_KEYUP;
    const bool ok = SendInput(2, in, sizeof(INPUT)) == 2;
    SecureZeroMemory(in, sizeof(in));
    return ok;
}

// One character per gap so a game that reads one text event per frame misses nothing.
bool Type(HWND hwnd, const std::wstring& text)
{
    for (wchar_t c : text) {
        if (GetForegroundWindow() != hwnd)
            return false;
        INPUT k{};
        k.type = INPUT_KEYBOARD;
        k.ki.wScan = c;
        k.ki.dwFlags = KEYEVENTF_UNICODE;
        if (!SendPair(k))
            return false;
        Sleep(kCharGapMs);
    }
    if (GetForegroundWindow() != hwnd)
        return false;
    Sleep(100);
    INPUT enter{};
    enter.type = INPUT_KEYBOARD;
    enter.ki.wVk = VK_RETURN;
    enter.ki.wScan = (WORD)MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC);
    return SendPair(enter);
}

// Same set as .NET char.IsWhiteSpace, so this matches the launcher's TrimEnd().
bool IsSpace(wchar_t c)
{
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

// The server creates (or recreates) account "name" when "name_C" is typed; case unknown, so both.
bool CreateName(const std::wstring& user)
{
    size_t n = user.size();
    while (n > 0 && IsSpace(user[n - 1]))
        n--;
    return n >= 2 && user[n - 2] == L'_' && (user[n - 1] == L'C' || user[n - 1] == L'c');
}

void Run(HWND hwnd, unsigned delayMs, UINT hotkey)
{
    std::wstring user, pass;
    if (!Load(user, pass)) {
        Log("login: no saved login, or it could not be decrypted for this Windows user");
    } else if (CreateName(user)) {
        Log("login: not typed, the saved name ends in _C, which makes the server create the account again");
    } else {
        int waited = 0;
        while (!KeysReleased(hotkey) && waited < 3000) {
            Sleep(10);
            waited += 10;
        }
        if (!KeysReleased(hotkey)) {
            Log("login: stopped, keys were still held");
        } else {
            Sleep(150);
            bool ok = Type(hwnd, user);
            if (ok) {
                Sleep(delayMs);
                ok = Type(hwnd, pass);
            }
            Log(ok ? "login: typed" : "login: stopped, the game window was not in front");
            if (ok)
                g_used = true;
        }
    }
    Wipe(user);
    Wipe(pass);
    g_busy = false;
}

} // namespace

bool Available()
{
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (g_used || !GetFileAttributesExW(FilePath().c_str(), GetFileExInfoStandard, &a))
        return false;
    const ULONGLONG stamp = ((ULONGLONG)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
    std::lock_guard<std::mutex> lock(g_checkLock);
    if (stamp != g_checkedStamp) {
        g_checkedStamp = stamp;
        std::wstring user, pass;
        g_createName = Load(user, pass) && CreateName(user);
        Wipe(user);
        Wipe(pass);
        if (g_createName)
            Log("login: not typed, the saved name ends in _C, which makes the server create the account again");
    }
    return !g_createName;
}

bool Start(HWND hwnd, unsigned delayMs, UINT hotkey)
{
    if (!hwnd || !Available())
        return false;
    if (g_busy.exchange(true))
        return false;
    if (PastLogin()) {
        g_used = true;
        g_busy = false;
        Log("login: refused, the client log shows this session is already logged in");
        return false;
    }
    Log("login: typing the saved login");
    std::thread(Run, hwnd, delayMs, hotkey).detach();
    return true;
}

} // namespace cg::login
