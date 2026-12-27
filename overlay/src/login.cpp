#include "login.h"

#include <windows.h>
#include <wincrypt.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "codewrite.h"
#include "log.h"
#include "memory.h"

namespace cg::login {
namespace {

constexpr char kEntropy[] = "ChaosGate login v1";

enum { kPage, kPress, kText, kGate, kFields, kSites };
struct Site
{
    const char* id;
    const char* pattern;
    uint32_t at;
};
constexpr Site kSite[kSites] = {
    // One step of the login page: (out, front screen, buttons).
    {"cg.login.page", "55 41 57 41 56 41 54 56 57 53 48 81 EC ?? ?? 00 00 48 8D AC 24 80 00 00 00 48 C7 85 ?? ?? 00 00 FE FF FF FF 44 89 C3 "
                      "48 89 D6 48 89 CF 81 BA ?? ?? ?? ?? 00 65 00 00", 0x488D30},
    // In it: up and down move the focus, confirm sends the login.
    {"cg.login.press", "0F B6 8E ?? ?? ?? ?? 48 8D 50 FB 48 83 FA 03 0F 92 C2 F7 C3 00 50 00 00 41 0F 94 C0 41 08 C8 41 08 D0 75 07 "
                       "80 B6 ?? ?? ?? ?? 01 8B 96 ?? ?? ?? ?? 41 89 D0 41 81 C8 00 08 00 00 41 85 D8 0F 85", 0x4890AD},
    // Text input: (front screen, utf8, size).
    {"cg.login.text", "55 41 57 41 56 41 55 41 54 56 57 53 48 83 EC ?? 48 8D 6C 24 ?? 48 C7 45 00 FE FF FF FF 48 89 D7 48 89 CE "
                      "83 B9 ?? ?? ?? ?? 02 0F 85 ?? ?? ?? ?? 83 BE ?? ?? ?? ?? 02 0F 85 ?? ?? ?? ?? 48 B8 08 00 00 00 00 00 00 80 "
                      "48 39 86 ?? ?? ?? ?? 0F 84 ?? ?? ?? ?? 0F B6 9E", 0x4AE5D0},
    // In it: whether text is taken now.
    {"cg.login.gate", "48 89 F1 4D 89 C5 E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 4D 89 E8 83 FB 08 74 ?? 83 FB 0B 75", 0x4AE881},
    // In it: the password's part, then the name's.
    {"cg.login.fields", "80 BE ?? ?? ?? ?? 01 75 65 4D 85 C0 0F 84 ?? ?? ?? ?? 48 8D 9E ?? ?? ?? ?? 45 31 F6 EB 21 48 8B 86 ?? ?? ?? ?? "
                        "46 88 3C 20 49 FF C4 4C 89 A6 ?? ?? ?? ?? 49 FF C6 4D 39 F0 0F 84 ?? ?? ?? ?? 46 0F B6 3C 37 41 8D 47 E0 3C 5E 77 E7 "
                        "4C 8B A6 ?? ?? ?? ?? 49 81 FC FF 00 00 00 77 D7 4C 3B 23 75 BD 48 89 D9 E8 ?? ?? ?? ?? 4D 89 E8 EB B0 "
                        "48 8D 9E ?? ?? ?? ?? 4C 8B B6", 0x4AE8FF},
};
constexpr uint32_t kMoved = 5;  // the page's first three pushes
constexpr uint32_t kWithin = 0x1000;
constexpr uint32_t kStart = 0x80;

// Offsets are in the front screen.
struct Client
{
    uint32_t overlaid[2], page, state, busy, focus, name, pass;
    void (*text)(uint8_t* front, const char* utf8, size_t size);
    void (*send)(uint8_t* front);
    bool (*takesText)(uint8_t* front);
} g_client;
constexpr uint32_t kNothingOver = 2;
constexpr uint8_t kLoginPage = 1, kName = 0, kPassword = 1;
constexpr uint64_t kPlainLogin = 0x8000000000000000;  // no question, no new password

uint64_t g_page = 0;
std::atomic<bool> g_armed{false};
// Longer than any start: a player who comes back to the login box later may want another account.
constexpr ULONGLONG kAway = 30000;
ULONGLONG g_lastStep = 0;

// A Rust string or byte vector.
struct Field
{
    uint64_t capacity;
    char* text;
    uint64_t size;
};

struct Secret : std::string
{
    ~Secret() { SecureZeroMemory(data(), size()); }
};

std::wstring FilePath() { return HomeDir() + L"\\login.dat"; }

template <class T>
T Get(const uint8_t* at)
{
    T v;
    std::memcpy(&v, at, sizeof v);
    return v;
}

// What the login box takes from the keyboard: ASCII from first on.
void Typed(Secret& to, const char* from, const char* end, char first)
{
    to.reserve(size_t(end - from));
    std::copy_if(from, end, std::back_inserter(to), [first](char c) { return c >= first && c <= '~'; });
}

// Plaintext layout: UTF-8 username, NUL, UTF-8 password.
bool Load(Secret& name, Secret& pass)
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
    const char* end = p + out.cbData;
    const char* zero = std::find(p, end, '\0');
    if (zero != end) {
        Typed(name, p, zero, '!');
        Typed(pass, zero + 1, end, ' ');
    }
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return !name.empty() && !pass.empty();
}

// The server creates (or recreates) account "name" when "name_C" is typed; case unknown, so both.
bool CreateName(const std::string& name)
{
    const size_t n = name.size();
    return n >= 2 && name[n - 2] == '_' && (name[n - 1] == 'C' || name[n - 1] == 'c');
}

// A window over the page would take the text for itself.
bool Waiting(uint8_t* front)
{
    return front[g_client.page] == kLoginPage && Get<uint64_t>(front + g_client.state) == kPlainLogin &&
           Get<uint32_t>(front + g_client.overlaid[0]) == kNothingOver && Get<uint32_t>(front + g_client.overlaid[1]) == kNothingOver &&
           g_client.takesText(front);
}

Field& Box(uint8_t* front, uint8_t focus) { return *reinterpret_cast<Field*>(front + (focus == kName ? g_client.name : g_client.pass)); }

void Empty(Field& field)
{
    SecureZeroMemory(field.text, field.size);
    field.size = 0;
}

bool Put(uint8_t* front, uint8_t focus, const std::string& text)
{
    Field& field = Box(front, focus);
    front[g_client.focus] = focus;
    Empty(field);
    g_client.text(front, text.data(), text.size());
    // The game cuts what is too long, as it does with typing.
    return field.size && field.size <= text.size() && std::memcmp(field.text, text.data(), field.size) == 0;
}

// Null when the login is on its way.
const char* Fill(uint8_t* front)
{
    Secret name, pass;
    if (!Load(name, pass))
        return "the saved login could not be read for this Windows user";
    if (CreateName(name))
        return "the saved name ends in _C, which makes the server create the account again";
    if (!Put(front, kName, name) || !Put(front, kPassword, pass)) {
        Empty(Box(front, kName));
        Empty(Box(front, kPassword));
        front[g_client.focus] = kName;
        return "the login box did not take the saved login";
    }
    g_client.send(front);
    return front[g_client.busy] ? nullptr : "the game did not send it";
}

void* OnPage(void* out, uint8_t* front, uint32_t buttons)
{
    if (g_armed.load(std::memory_order_relaxed)) {
        const ULONGLONG now = GetTickCount64();
        const bool away = now - g_lastStep > kAway;
        g_lastStep = now;
        if (away || Waiting(front)) {
            g_armed.store(false, std::memory_order_relaxed);
            if (const char* why = away ? "the login box was not there for 30 s" : Fill(front))
                Log("auto login: stopped, %s", why);
            else
                Log("auto login: sent");
        }
    }
    return reinterpret_cast<void* (*)(void*, uint8_t*, uint32_t)>(g_page)(out, front, buttons);
}

// Reads the functions and offsets out of the code itself. The address of the page's step, 0 when a part is missing or two disagree.
uint64_t Find()
{
    const uint8_t* at[kSites];
    for (int i = 0; i < kSites; i++) {
        at[i] = reinterpret_cast<const uint8_t*>(memory::ResolveNear(kSite[i].id, kSite[i].pattern, kSite[i].at));
        if (!at[i])
            return 0;
    }
    const auto within = [](const uint8_t* p, const uint8_t* start) { return p > start && p < start + kWithin; };
    const auto target = [](const uint8_t* rel) { return rel + 4 + Get<int32_t>(rel); };
    const auto reads = [](const uint8_t* function, std::string code, uint32_t offset) {
        code.append(reinterpret_cast<const char*>(&offset), sizeof offset);
        return std::string_view(reinterpret_cast<const char*>(function), kStart).find(code) != std::string_view::npos;
    };
    const uint8_t *press = at[kPress], *text = at[kText], *gate = at[kGate], *fields = at[kFields];
    const uint8_t* confirm = target(press + 64);
    constexpr uint8_t kSendCall[] = {0x48, 0x89, 0xF1, 0xE8};
    if (!within(press, at[kPage]) || !within(gate, text) || !within(fields, text) || !within(confirm, at[kPage]) ||
        std::memcmp(confirm, kSendCall, sizeof kSendCall) != 0)
        return 0;

    Client& c = g_client;
    c.busy = Get<uint32_t>(press + 3);
    c.focus = Get<uint32_t>(press + 38);
    c.overlaid[0] = Get<uint32_t>(text + 37);
    c.overlaid[1] = Get<uint32_t>(text + 50);
    c.state = Get<uint32_t>(text + 74);
    c.page = Get<uint32_t>(text + 87);
    c.pass = Get<uint32_t>(fields + 21);
    c.name = Get<uint32_t>(fields + 113);
    c.text = reinterpret_cast<decltype(c.text)>(uint64_t(text));
    const uint8_t *send = target(confirm + sizeof kSendCall), *takesText = target(gate + 7);
    c.send = reinterpret_cast<decltype(c.send)>(uint64_t(send));
    c.takesText = reinterpret_cast<decltype(c.takesText)>(uint64_t(takesText));
    const bool agree = c.focus == Get<uint32_t>(fields + 2) && Get<uint32_t>(fields + 33) == c.pass + offsetof(Field, text) &&
                       Get<uint32_t>(fields + 47) == c.pass + offsetof(Field, size) &&
                       Get<uint32_t>(fields + 120) == c.name + offsetof(Field, size) &&
                       reads(send, "\x48\x8B\x81", c.state) && reads(takesText, "\x80\xB9", c.busy);
    return agree ? uint64_t(at[kPage]) : 0;
}

} // namespace

void Arm()
{
    if (GetFileAttributesW(FilePath().c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log("auto login: off, no login is saved");
        return;
    }
    const uint64_t page = Find();
    if (!page) {
        Log("auto login: off, the login box of this game version is not one it knows");
        return;
    }
    g_lastStep = GetTickCount64();
    g_armed = true;
    const bool done = codewrite::Detour("login.page", page, kMoved, uint64_t(&OnPage), &g_page);
    Log(done ? "auto login: ready" : "auto login: off, the login box code could not be changed");
}

} // namespace cg::login
