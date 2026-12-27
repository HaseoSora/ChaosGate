#include "codewrite.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "log.h"
#include "memory.h"
#include "safemem.h"

namespace cg::codewrite {
namespace {

std::mutex g_codeWrite;
#ifdef CG_TEST
std::atomic<bool> g_failCaveRestore{false};
std::mutex g_trapOnly;
std::atomic<bool> g_split{false};
#endif

struct Range {
    uint64_t at;
    uint32_t len;
};
constexpr uint32_t kMaxPatches = 256;
Range g_patches[kMaxPatches];
uint32_t g_patchCount = 0;

// Atomic so the split-lock control does not race on the list itself.
// Every root trap and entry hook site has room.
constexpr uint32_t kMaxTraps = 640;
std::atomic<uint64_t> g_traps[kMaxTraps];

std::atomic<uint32_t> g_refusalLogs{0};
constexpr uint32_t kMaxRefusalLogs = 32;

enum class Kind { Other, Code, ReadOnlyData };

Kind SectionOf(uint64_t address, uint32_t len)
{
    uint64_t base = 0, size = 0;
    if (!memory::ClientImage(&base, &size) || address < base || address - base + len > size)
        return Kind::Other;
    auto* dos = (const IMAGE_DOS_HEADER*)base;
    auto* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    const uint64_t rva = address - base;
    static constexpr int kDirs[] = {IMAGE_DIRECTORY_ENTRY_IMPORT, IMAGE_DIRECTORY_ENTRY_EXCEPTION, IMAGE_DIRECTORY_ENTRY_DEBUG,
                                    IMAGE_DIRECTORY_ENTRY_TLS, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG, IMAGE_DIRECTORY_ENTRY_IAT};
    for (int d : kDirs) {
        if ((uint32_t)d >= nt->OptionalHeader.NumberOfRvaAndSizes)
            continue;
        const uint64_t dva = nt->OptionalHeader.DataDirectory[d].VirtualAddress, dsize = nt->OptionalHeader.DataDirectory[d].Size;
        if (dsize && rva < dva + dsize && dva < rva + len)
            return Kind::Other;
    }
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        const uint64_t va = sec[i].VirtualAddress;
        const uint64_t vsize = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
        if (rva < va || rva + len > va + vsize)
            continue;
        const DWORD ch = sec[i].Characteristics;
        if (ch & IMAGE_SCN_MEM_EXECUTE)
            return Kind::Code;
        const bool rdata = memcmp(sec[i].Name, ".rdata\0\0", 8) == 0;
        return rdata && (ch & IMAGE_SCN_CNT_INITIALIZED_DATA) && !(ch & IMAGE_SCN_MEM_WRITE) ? Kind::ReadOnlyData : Kind::Other;
    }
    return Kind::Other;
}

bool OverlapsPatch(uint64_t at, uint32_t len)
{
    for (uint32_t i = 0; i < g_patchCount; i++)
        if (at < g_patches[i].at + g_patches[i].len && g_patches[i].at < at + len)
            return true;
    return false;
}

// A trap entry is the address in the low 56 bits and the displaced length in the top byte.
constexpr uint64_t kTrapAddress = (1ull << 56) - 1;

bool OverlapsTrap(uint64_t at, uint32_t len)
{
    for (std::atomic<uint64_t>& t : g_traps) {
        const uint64_t v = t.load(std::memory_order_relaxed);
        const uint64_t a = v & kTrapAddress, span = v >> 56;
        if (v && a < at + len && at < a + span)
            return true;
    }
    return false;
}

void LogRefusal(uint64_t address, const char* why)
{
    if (g_refusalLogs.fetch_add(1, std::memory_order_relaxed) < kMaxRefusalLogs)
        Log("code write at 0x%llX refused: %s", (unsigned long long)address, why);
}

// Caller holds the write lock. Bytes outside [shift, shift+len) keep their current value; when only those change between
// the read and the exchange, the exchange is tried once more.
uint8_t SwapQword(uint64_t block, uint32_t shift, uint32_t len, const uint8_t* from, const uint8_t* to)
{
    uint64_t current = 0;
    if (!safemem::Copy(&current, (const void*)block, 8))
        return kProtectFailed;
    for (int attempt = 0; attempt < 2; attempt++) {
        uint64_t expect = current, next = current;
        memcpy((uint8_t*)&expect + shift, from, len);
        memcpy((uint8_t*)&next + shift, to, len);
        if (current != expect)
            return kMismatch;
        uint64_t seen = 0;
        if (!safemem::CompareExchange64((uint64_t*)block, next, expect, &seen))
            return kProtectFailed;
        if (seen == expect)
            return kDone;
        current = seen;
    }
    return kMismatch;
}

struct Cave {
    char key[kCaveKeyMax + 1];
    uint32_t offset, capacity;
    bool current, writable;
};
constexpr uint32_t kMaxCaves = 256;
Cave g_caves[kMaxCaves];
uint32_t g_caveCount = 0;
uint8_t* g_arena = nullptr;
uint32_t g_arenaUsed = 0;
bool g_arenaFailed = false;
// Below 2 GB with room for the instruction holding the rel32.
constexpr uint64_t kReach = 0x7FFF0000ull;

uint64_t AlignDown(uint64_t v, uint64_t a) { return v & ~(a - 1); }
uint64_t AlignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

uint8_t* TryArena(uint64_t at, uint64_t imageBase, uint64_t imageEnd, uint32_t bytes)
{
    if (at + bytes > imageBase + kReach || imageEnd > at + kReach)
        return nullptr;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((void*)at, &mbi, sizeof(mbi)) || mbi.State != MEM_FREE || (uint64_t)mbi.BaseAddress + mbi.RegionSize < at + bytes)
        return nullptr;
    return (uint8_t*)VirtualAlloc((void*)at, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

// Free memory within reach of every byte of the image: below it first, then above.
uint8_t* AllocNear(uint64_t base, uint64_t size, uint32_t bytes)
{
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uint64_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    const uint64_t minApp = AlignUp((uint64_t)si.lpMinimumApplicationAddress, gran), maxApp = (uint64_t)si.lpMaximumApplicationAddress;
    const uint64_t end = base + size;
    const uint64_t lo = std::max(minApp, end > kReach ? AlignUp(end - kReach, gran) : 0);
    for (uint64_t a = base >= bytes ? AlignDown(base - bytes, gran) : 0; a >= lo && a + bytes <= base;) {
        if (uint8_t* p = TryArena(a, base, end, bytes))
            return p;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi)))
            break;
        const uint64_t start = mbi.State == MEM_FREE ? a : (uint64_t)mbi.AllocationBase;
        uint64_t next = start >= bytes + lo ? AlignDown(start - bytes, gran) : 0;
        if (next >= a)
            next = a >= gran ? a - gran : 0;
        if (next < lo)
            break;
        a = next;
    }
    for (uint64_t a = AlignUp(end, gran); a + bytes - base <= kReach && a + bytes <= maxApp;) {
        if (uint8_t* p = TryArena(a, base, end, bytes))
            return p;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi)))
            break;
        uint64_t next = AlignUp((uint64_t)mbi.BaseAddress + mbi.RegionSize, gran);
        if (next <= a)
            next = a + gran;
        a = next;
    }
    return nullptr;
}

// Caller holds the write lock; base and size are read before it. Writes a log line into note on the first call.
bool EnsureArena(uint64_t base, uint64_t size, char* note, size_t noteSize)
{
    if (g_arena || g_arenaFailed)
        return g_arena != nullptr;
    uint8_t* p = size ? AllocNear(base, size, kCaveArena) : nullptr;
    if (p) {
        memset(p, 0xCC, kCaveArena);
        DWORD old = 0;
        if (!VirtualProtect(p, kCaveArena, PAGE_EXECUTE_READ, &old)) {
            VirtualFree(p, 0, MEM_RELEASE);
            p = nullptr;
        }
    }
    if (!p) {
        g_arenaFailed = true;
        snprintf(note, noteSize, "code caves: no free memory within 2 GB of the client image");
        return false;
    }
    g_arena = p;
    snprintf(note, noteSize, "code caves: arena at 0x%llX, %u bytes", (unsigned long long)(uint64_t)p, kCaveArena);
    return true;
}

bool CaveKeyOk(const char* key) { return key && key[0] && strnlen(key, kCaveKeyMax + 1) <= kCaveKeyMax; }

uint32_t CaveCapacity(uint32_t capacity) { return capacity < 1 || capacity > kCaveMax ? 0 : (uint32_t)AlignUp(capacity, 16); }

Cave* CurrentCave(const char* key)
{
    for (uint32_t i = 0; i < g_caveCount; i++)
        if (g_caves[i].current && strcmp(g_caves[i].key, key) == 0)
            return &g_caves[i];
    return nullptr;
}

std::mutex& TrapLock()
{
#ifdef CG_TEST
    if (g_split.load(std::memory_order_relaxed))
        return g_trapOnly;
#endif
    return g_codeWrite;
}

} // namespace

uint8_t Swap(uint64_t address, uint32_t len, const uint8_t* from, const uint8_t* to, uint8_t restore)
{
    if (!address || !from || !to || len < 1 || len > 8)
        return kRefused;
    const uint64_t block = address & ~7ull;
    const uint32_t shift = (uint32_t)(address - block);
    const Kind kind = SectionOf(address, len);
    const char* refused = nullptr;
    if (shift + len > 8)
        refused = "crosses an aligned 8-byte block";
    else if (kind == Kind::Other)
        refused = "outside client code and .rdata";
    else if (kind == Kind::ReadOnlyData && len > 4)
        refused = "more than 4 bytes of .rdata";
    if (refused) {
        LogRefusal(address, refused);
        return kRefused;
    }
    const bool code = kind == Kind::Code;
    uint8_t result = kRefused;
    DWORD protectError = 0, restoreError = 0;
    {
        std::lock_guard<std::mutex> l(g_codeWrite);
        int live = -1;
        for (uint32_t i = 0; i < g_patchCount; i++)
            if (g_patches[i].at == address && g_patches[i].len == len)
                live = (int)i;
        if (restore && live < 0)
            refused = "not a live patch";
        else if (!restore && OverlapsPatch(address, len))
            refused = "overlaps another patch";
        else if (!restore && OverlapsTrap(address, len))
            refused = "overlaps a root trap";
        else if (!restore && g_patchCount == kMaxPatches)
            refused = "too many live patches";
        if (!refused) {
            DWORD old = 0;
            if (!VirtualProtect((void*)block, 8, code ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old)) {
                protectError = GetLastError();
                result = kProtectFailed;
            } else {
                result = SwapQword(block, shift, len, from, to);
                DWORD tmp = 0;
                if (!VirtualProtect((void*)block, 8, old, &tmp))
                    restoreError = GetLastError();
                if (result == kDone && code)
                    FlushInstructionCache(GetCurrentProcess(), (void*)block, 8);
            }
            if (!restore && result == kDone)
                g_patches[g_patchCount++] = Range{address, len};
            if (restore && (result == kDone || result == kMismatch))
                g_patches[live] = g_patches[--g_patchCount];
        }
    }
    if (refused)
        LogRefusal(address, refused);
    if (protectError)
        Log("code write at 0x%llX: VirtualProtect failed (%lu)", (unsigned long long)address, protectError);
    if (restoreError)
        Log("code write at 0x%llX: protection not restored (%lu)", (unsigned long long)address, restoreError);
    return result;
}

uint8_t TrapByte(uint64_t at, uint8_t span, uint8_t from, uint8_t to, bool arm)
{
    uint8_t result;
    DWORD restoreError = 0;
    {
        std::lock_guard<std::mutex> l(TrapLock());
        if (arm && OverlapsPatch(at, span))
            return kRefused;
        DWORD old = 0;
        if (!VirtualProtect((void*)at, 1, PAGE_EXECUTE_READWRITE, &old))
            return kProtectFailed;
        uint8_t seen = 0;
        result = !safemem::CompareExchange8((uint8_t*)at, to, from, &seen) ? kProtectFailed : seen == from ? kDone : kMismatch;
        DWORD tmp = 0;
        if (!VirtualProtect((void*)at, 1, old, &tmp))
            restoreError = GetLastError();
        if (result == kDone)
            FlushInstructionCache(GetCurrentProcess(), (void*)at, 1);
        if (arm && result == kDone) {
            for (std::atomic<uint64_t>& t : g_traps) {
                uint64_t empty = 0;
                if (t.compare_exchange_strong(empty, at | (uint64_t)span << 56, std::memory_order_relaxed))
                    break;
            }
        } else if (!arm && result != kProtectFailed) {
            for (std::atomic<uint64_t>& t : g_traps)
                if ((t.load(std::memory_order_relaxed) & kTrapAddress) == at)
                    t.store(0, std::memory_order_relaxed);
        }
    }
    if (restoreError)
        Log("code write at 0x%llX: protection not restored (%lu)", (unsigned long long)at, restoreError);
    return result;
}

uint8_t EntryBytes(uint64_t at, uint32_t len, const uint8_t* from, const uint8_t* to, bool keep)
{
    const uint64_t block = at & ~7ull;
    const uint32_t shift = (uint32_t)(at - block);
    if (!at || len < 1 || shift + len > 8)
        return kRefused;
    uint8_t result;
    DWORD restoreError = 0;
    {
        std::lock_guard<std::mutex> l(TrapLock());
        DWORD old = 0;
        if (!VirtualProtect((void*)block, 8, PAGE_EXECUTE_READWRITE, &old))
            return kProtectFailed;
        result = SwapQword(block, shift, len, from, to);
        DWORD tmp = 0;
        if (!VirtualProtect((void*)block, 8, old, &tmp))
            restoreError = GetLastError();
        if (result == kDone)
            FlushInstructionCache(GetCurrentProcess(), (void*)block, 8);
        if (!keep && result != kProtectFailed)
            for (std::atomic<uint64_t>& t : g_traps)
                if ((t.load(std::memory_order_relaxed) & kTrapAddress) == at)
                    t.store(0, std::memory_order_relaxed);
    }
    if (restoreError)
        Log("code write at 0x%llX: protection not restored (%lu)", (unsigned long long)at, restoreError);
    return result;
}

uint8_t* AllocNearImage(uint64_t base, uint64_t size, uint32_t bytes)
{
    std::lock_guard<std::mutex> l(g_codeWrite);
    return AllocNear(base, size, bytes);
}

bool Patched(uint64_t at)
{
    std::lock_guard<std::mutex> l(g_codeWrite);
    return OverlapsPatch(at, 1);
}

uint8_t ReadUnpatched(uint64_t at, uint32_t len, uint8_t* out)
{
    if (!at || !out || len < 1 || len > 8)
        return kRefused;
    std::lock_guard<std::mutex> l(g_codeWrite);
    if (OverlapsPatch(at, len))
        return kRefused;
    return safemem::Copy(out, (const void*)at, len) ? kDone : kProtectFailed;
}

bool WritePointer(void** slot, void* value)
{
    std::lock_guard<std::mutex> l(g_codeWrite);
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

uint64_t CaveAt(const char* key, uint32_t capacity, uint8_t fresh, uint32_t* reason)
{
    uint32_t why = kCaveBadArgs;
    if (reason)
        *reason = why;
    const uint32_t cap = CaveCapacity(capacity);
    if (!CaveKeyOk(key) || !cap)
        return 0;
    uint64_t base = 0, size = 0;
    if (!memory::ClientImage(&base, &size))
        size = 0;
    char note[96] = {};
    uint64_t at = 0;
    {
        std::lock_guard<std::mutex> l(g_codeWrite);
        if (!EnsureArena(base, size, note, sizeof(note)))
            why = kCaveNoMemory;
        else if (const Cave* c = CurrentCave(key); c && !fresh && c->capacity == cap)
            at = (uint64_t)(g_arena + c->offset);
        else if (g_caveCount == kMaxCaves)
            why = kCaveLimit;
        else if (g_arenaUsed + cap > kCaveArena)
            why = kCaveArenaFull;
        else
            at = (uint64_t)(g_arena + g_arenaUsed);
    }
    if (note[0])
        Log("%s", note);
    if (reason)
        *reason = at ? kCaveOk : why;
    return at;
}

uint8_t CaveWrite(const char* key, uint64_t address, uint32_t capacity, const uint8_t* bytes, uint32_t len)
{
    const uint32_t cap = CaveCapacity(capacity);
    if (!CaveKeyOk(key) || !cap || !bytes || len < 1 || len > cap)
        return kRefused;
    DWORD protectError = 0, restoreError = 0;
    {
        std::lock_guard<std::mutex> l(g_codeWrite);
        if (!g_arena)
            return kRefused;
        Cave* c = CurrentCave(key);
        if (c && address == (uint64_t)(g_arena + c->offset)) {
            if (c->capacity != cap)
                return kRefused;
            const uint8_t* at = g_arena + c->offset;
            if (memcmp(at, bytes, len) != 0)
                return kMismatch;
            for (uint32_t i = len; i < cap; i++)
                if (at[i] != 0xCC)
                    return kMismatch;
            return c->writable ? kNotRestored : kDone;
        }
        if (address != (uint64_t)(g_arena + g_arenaUsed) || g_caveCount == kMaxCaves || g_arenaUsed + cap > kCaveArena)
            return kRefused;
        uint8_t* at = g_arena + g_arenaUsed;
        DWORD old = 0;
        // Execute stays on: other blocks on the page may be running.
        if (!VirtualProtect(at, cap, PAGE_EXECUTE_READWRITE, &old)) {
            protectError = GetLastError();
        } else {
            memcpy(at, bytes, len);
            DWORD tmp = 0;
            if (!VirtualProtect(at, cap, PAGE_EXECUTE_READ, &tmp))
                restoreError = GetLastError();
#ifdef CG_TEST
            if (g_failCaveRestore.load(std::memory_order_relaxed))
                restoreError = ERROR_ACCESS_DENIED;
#endif
            FlushInstructionCache(GetCurrentProcess(), at, cap);
            if (c)
                c->current = false;
            Cave& n = g_caves[g_caveCount++];
            memcpy(n.key, key, strlen(key) + 1);
            n.offset = g_arenaUsed;
            n.capacity = cap;
            n.current = true;
            n.writable = restoreError != 0;
            g_arenaUsed += cap;
        }
    }
    if (protectError) {
        Log("code cave %s: VirtualProtect failed (%lu)", key, protectError);
        return kProtectFailed;
    }
    if (restoreError) {
        Log("code cave %s at 0x%llX: protection not restored (%lu), not used", key, (unsigned long long)address, restoreError);
        return kNotRestored;
    }
    Log("code cave %s at 0x%llX, %u of %u bytes", key, (unsigned long long)address, len, cap);
    return kDone;
}

bool Detour(const char* key, uint64_t at, uint32_t size, uint64_t target, uint64_t* original)
{
    constexpr uint32_t kBlock = 32, kStart = 16;
    if (size < 5 || size > 8)
        return false;
    const auto jump = [](uint8_t* code, uint64_t from, uint64_t to) {
        const int32_t rel = int32_t(int64_t(to - (from + 5)));
        code[0] = 0xE9;
        memcpy(code + 1, &rel, 4);
    };
    // jmp [rip] to target, then the moved start and the way back.
    uint8_t block[kBlock] = {0xFF, 0x25}, stock[8], edit[8];
    const uint64_t cave = ReadUnpatched(at, size, stock) == kDone ? CaveAt(key, kBlock, 0) : 0;
    if (!cave)
        return false;
    memcpy(block + 6, &target, 8);
    memset(block + 14, 0xCC, kStart - 14);
    memcpy(block + kStart, stock, size);
    jump(block + kStart + size, cave + kStart + size, at + size);
    if (CaveWrite(key, cave, kBlock, block, kStart + size + 5) != kDone)
        return false;
    *original = cave + kStart;
    memset(edit, 0x90, sizeof edit);
    jump(edit, at, cave);
    return Swap(at, size, stock, edit, 0) == kDone;
}

#ifdef CG_TEST
void TestSplitLock(bool on) { g_split.store(on, std::memory_order_relaxed); }
void TestFailCaveRestore(bool on) { g_failCaveRestore.store(on, std::memory_order_relaxed); }
uint64_t TestCaveArena()
{
    std::lock_guard<std::mutex> l(g_codeWrite);
    return (uint64_t)g_arena;
}
#endif

} // namespace cg::codewrite
