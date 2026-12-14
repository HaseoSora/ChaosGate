#include "codewrite.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "log.h"
#include "memory.h"
#include "safemem.h"

namespace cg::codewrite {
namespace {

std::mutex g_codeWrite;
#ifdef CG_TEST
std::mutex g_trapOnly;
std::atomic<bool> g_split{false};
#endif

struct Range {
    uint64_t at;
    uint32_t len;
};
constexpr uint32_t kMaxPatches = 128;
Range g_patches[kMaxPatches];
uint32_t g_patchCount = 0;

// Atomic so the split-lock control does not race on the list itself.
constexpr uint32_t kMaxTraps = 16;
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

#ifdef CG_TEST
void TestSplitLock(bool on) { g_split.store(on, std::memory_order_relaxed); }
#endif

} // namespace cg::codewrite
