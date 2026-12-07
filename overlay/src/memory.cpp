#include "memory.h"

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "log.h"

#ifndef PAGE_EXECUTE_WRITECOPY
#define PAGE_EXECUTE_WRITECOPY 0x80
#endif
#ifndef CONTEXT_DEBUG_REGISTERS
#define CONTEXT_DEBUG_REGISTERS 0x00100010L
#endif

namespace cg::memory {
namespace {

constexpr uint32_t kSlotCount = 4;

struct SlotState {
    std::atomic<uint64_t> address{0}; // 0 = disarmed
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> rcx{0}, rdx{0}, r8{0}, r9{0}, rsp{0};
};
SlotState g_slots[kSlotCount];
std::atomic<bool> g_vehInstalled{false};
std::atomic<void*> g_vehHandle{nullptr};

std::mutex g_threadMutex;
std::unordered_set<uint32_t> g_armedThreads;

// Module facts, fixed once per process.
std::atomic<uint64_t> g_base{0};
std::atomic<uint64_t> g_imageSize{0};
std::atomic<uint64_t> g_preferredBase{0};
std::atomic<uint8_t> g_moduleReady{0};

std::mutex g_cacheMutex;
std::unordered_map<std::string, uint64_t> g_sigCache;
std::unordered_map<std::string, uint64_t> g_sigFailedAt; // tick when the last scan came up empty

// Reads memory that may be unmapped at any time. Returns bytes copied; faults are contained.
size_t CopyChunk(uint8_t* dst, const uint8_t* src, size_t n)
{
    __try
    {
        memcpy(dst, src, n);
        return n;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

bool ReadableProtect(DWORD protect)
{
    if (protect == PAGE_NOACCESS)
        return false;
    const DWORD guard = protect & PAGE_GUARD;
    if (guard)
        return false;
    switch (protect & 0xFF) {
        case PAGE_READONLY:
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return true;
        default:
            return false;
    }
}

LONG NTAPI RootHandler(PEXCEPTION_POINTERS info)
{
    if (!info || !info->ContextRecord || !info->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;
    if (info->ExceptionRecord->ExceptionCode != 0x80000004 /* STATUS_SINGLE_STEP */)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT& c = *info->ContextRecord;
    const uint64_t dr6 = c.Dr6 & 0xF; // B0..B3, the instruction-breakpoint class only; TF (BS) passes through
    if (!dr6)
        return EXCEPTION_CONTINUE_SEARCH;
    // Only these breakpoints raise instruction-class single-steps here, so every one is consumed,
    // including hits racing a disarm. An escaped step is an unhandled exception in the game.
    bool anyArmed = false;
    for (uint32_t slot = 0; slot < kSlotCount; slot++)
        anyArmed = anyArmed || g_slots[slot].address.load(std::memory_order_relaxed) > 1;
    if (!dr6 && !anyArmed)
        return EXCEPTION_CONTINUE_SEARCH;
    for (uint32_t slot = 0; slot < kSlotCount; slot++) {
        if (!(dr6 & (1ull << slot)))
            continue;
        SlotState& s = g_slots[slot];
        const uint64_t armed = s.address.load(std::memory_order_relaxed);
        if (armed > 1) {
            s.rcx.store(c.Rcx, std::memory_order_relaxed);
            s.rdx.store(c.Rdx, std::memory_order_relaxed);
            s.r8.store(c.R8, std::memory_order_relaxed);
            s.r9.store(c.R9, std::memory_order_relaxed);
            s.rsp.store(c.Rsp, std::memory_order_relaxed);
            s.hits.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (dr6)
        c.Dr6 = 0; // bits are clear-on-write
    c.EFlags |= 0x10000; // resume flag: run the watched instruction without re-faulting
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool EnsureVeh()
{
    if (g_vehInstalled.load(std::memory_order_acquire))
        return true;
    void* h = AddVectoredExceptionHandler(1, &RootHandler);
    if (!h)
        return false;
    void* expected = nullptr;
    if (!g_vehHandle.compare_exchange_strong(expected, h)) {
        // Another thread won; drop ours.
        RemoveVectoredExceptionHandler(h);
        return true;
    }
    g_vehInstalled.store(true, std::memory_order_release);
    return true;
}

bool LoadModuleFacts()
{
    if (g_moduleReady.load(std::memory_order_acquire))
        return g_base.load(std::memory_order_relaxed) != 0;
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe)
        return false;
    const uint64_t base = (uint64_t)exe;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return false;
    g_base.store(base, std::memory_order_relaxed);
    g_imageSize.store(nt->OptionalHeader.SizeOfImage, std::memory_order_relaxed);
    g_preferredBase.store(nt->OptionalHeader.ImageBase, std::memory_order_relaxed);
    g_moduleReady.store(true, std::memory_order_release);
    Log("memory: exe base 0x%llX size 0x%llX preferred 0x%llX", (unsigned long long)base,
        (unsigned long long)nt->OptionalHeader.SizeOfImage, (unsigned long long)nt->OptionalHeader.ImageBase);
    return true;
}

struct Pattern
{
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> mask; // 1 = must match
};

bool ParsePattern(const char* s, Pattern& out)
{
    int hi = -1;
    bool sawAny = false;
    for (const char* p = s; *p; p++) {
        const char c = *p;
        if (c == ' ' || c == ',' || c == '\t') {
            continue;
        }
        if (c == '?') {
            if (hi != -1)
                return false; // "?x" mixed pair is ambiguous
            out.bytes.push_back(0);
            out.mask.push_back(0);
            sawAny = true;
            // consume a second '?' of a "??" pair
            if (p[1] == '?')
                p++;
            continue;
        }
        int v = -1;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'a' && c <= 'f')
            v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        if (v < 0)
            return false;
        if (hi == -1) {
            hi = v;
        } else {
            out.bytes.push_back((uint8_t)((hi << 4) | v));
            out.mask.push_back(1);
            hi = -1;
            sawAny = true;
        }
    }
    return sawAny && hi == -1 && !out.bytes.empty();
}

// Gathers [base, base+SizeOfHeaders) plus every non-writable section.
std::vector<std::pair<uint64_t, uint64_t>> ScanRanges()
{
    std::vector<std::pair<uint64_t, uint64_t>> out;
    const uint64_t base = g_base.load(std::memory_order_relaxed);
    const uint64_t size = g_imageSize.load(std::memory_order_relaxed);
    if (!base || !size)
        return out;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    const uint64_t headers = nt->OptionalHeader.SizeOfHeaders;
    if (headers && headers <= size)
        out.emplace_back(base, base + headers);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        const IMAGE_SECTION_HEADER& s = sec[i];
        if (s.Characteristics & IMAGE_SCN_MEM_WRITE)
            continue;
        if (!(s.Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_INITIALIZED_DATA)))
            continue;
        const uint64_t start = base + s.VirtualAddress;
        uint64_t len = s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData;
        if (start + len > base + size)
            len = base + size - start;
        if (len)
            out.emplace_back(start, start + len);
    }
    return out;
}

const uint8_t* Memchr(const uint8_t* p, uint8_t v, size_t n) { return (const uint8_t*)memchr(p, v, n); }

// Returns the unique match or 0; *matches gets the hit count. Multiple matches fail closed.
uint64_t ScanOnce(const Pattern& pat, int* matches)
{
    size_t firstMasked = 0;
    while (firstMasked < pat.mask.size() && pat.mask[firstMasked] == 0)
        firstMasked++;
    if (firstMasked == pat.mask.size())
        return 0; // all wildcards match everywhere; meaningless
    *matches = 0;
    uint64_t found = 0;
    for (const auto& range : ScanRanges()) {
        const uint8_t* p = (const uint8_t*)range.first;
        size_t n = (size_t)(range.second - range.first);
        if (pat.bytes.size() > n)
            continue;
        const size_t last = n - pat.bytes.size();
        size_t i = 0;
        while (i <= last) {
            const uint8_t* hit = Memchr(p + i + firstMasked, pat.bytes[firstMasked], n - (i + firstMasked));
            if (!hit)
                break;
            const size_t pos = (size_t)(hit - p) - firstMasked;
            if (pos > last)
                break;
            i = pos + 1;
            bool ok = true;
            for (size_t j = 0; j < pat.bytes.size(); j++) {
                if (pat.mask[j] && p[pos + j] != pat.bytes[j]) {
                    ok = false;
                    break;
                }
            }
            if (!ok)
                continue;
            if (++*matches > 1)
                return 0;
            found = range.first + pos;
        }
    }
    return found;
}

// Sets or clears DR registers on the calling thread, which ApplyToThreads skips.
void ApplySelf(int slot, uint64_t address)
{
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    GetThreadContext(GetCurrentThread(), &c);
    if (address) {
        (&c.Dr0)[slot] = address;
        c.Dr7 |= (1ull << (2 * slot));
    } else {
        (&c.Dr0)[slot] = 0;
        c.Dr7 &= ~(1ull << (2 * slot));
    }
    c.Dr6 = 0;
    SetThreadContext(GetCurrentThread(), &c);
}

// Sets DR registers on every other thread of this process. Returns threads touched.
int ApplyToThreads(int slot, uint64_t address)
{
    int touched = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId();
    const DWORD self = GetCurrentThreadId();
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid)
                continue;
            if (te.th32ThreadID == self)
                continue; // handled by ApplySelf after the loop
            HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
            if (!t)
                continue;
            if (SuspendThread(t) == (DWORD)-1) {
                CloseHandle(t);
                continue;
            }
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                if (address) {
                    (&c.Dr0)[slot] = address;
                    c.Dr7 |= (1ull << (2 * slot)); // Ln, RW/LEN both 0 = execute, one byte
                } else {
                    (&c.Dr0)[slot] = 0;
                    c.Dr7 &= ~(1ull << (2 * slot));
                }
                c.Dr6 = 0;
                if (SetThreadContext(t, &c))
                    touched++;
            }
            ResumeThread(t);
            CloseHandle(t);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    ApplySelf(slot, address);
    return touched;
}

// 1 when the address is inside a loaded PE image, so breakpoints only land on mapped code.
bool InAnyImage(uint64_t address)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool ok = false;
    if (Module32FirstW(snap, &me)) {
        do {
            const uint64_t base = (uint64_t)me.modBaseAddr;
            if (address >= base && address - base < me.modBaseSize) {
                ok = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return ok;
}

} // namespace

void Shutdown()
{
    for (int slot = 0; slot < (int)kSlotCount; slot++)
        Disarm(slot);
    void* h = g_vehHandle.exchange(nullptr);
    if (h) {
        RemoveVectoredExceptionHandler(h);
        g_vehInstalled.store(false, std::memory_order_release);
    }
}

uint64_t ImageBase()
{
    LoadModuleFacts();
    return g_base.load(std::memory_order_relaxed);
}

uint64_t AbsAddress(uint64_t idaAddress)
{
    if (!LoadModuleFacts())
        return 0;
    const uint64_t preferred = g_preferredBase.load(std::memory_order_relaxed);
    const uint64_t base = g_base.load(std::memory_order_relaxed);
    const uint64_t size = g_imageSize.load(std::memory_order_relaxed);
    if (idaAddress < preferred || idaAddress - preferred >= size)
        return 0;
    return base + (idaAddress - preferred);
}

uint64_t Resolve(const char* id, const char* pattern)
{
    if (!id || !pattern || !LoadModuleFacts())
        return 0;
    const std::string key = id;
    {
        std::lock_guard<std::mutex> l(g_cacheMutex);
        auto it = g_sigCache.find(key);
        if (it != g_sigCache.end())
            return it->second;
        // Empty scans retry at most once per second.
        auto fail = g_sigFailedAt.find(key);
        if (fail != g_sigFailedAt.end() && GetTickCount64() - fail->second < 1000)
            return 0;
    }
    Pattern pat;
    if (!ParsePattern(pattern, pat))
        return 0;
    int matches = 0;
    const uint64_t hit = ScanOnce(pat, &matches);
    std::lock_guard<std::mutex> l(g_cacheMutex);
    if (hit) {
        g_sigCache[key] = hit;
        Log("memory: sig '%s' at 0x%llX", id, (unsigned long long)hit);
    } else {
        g_sigFailedAt[key] = GetTickCount64();
        if (matches > 1)
            Log("memory: sig '%s' refused (%d matches); re-pin the pattern", id, matches);
    }
    return hit;
}

uint32_t Read(uint64_t addr, void* out, uint32_t len)
{
    if (!out || !len)
        return 0;
    uint8_t* dst = (uint8_t*)out;
    uint64_t src = addr;
    uint32_t done = 0;
    while (done < len) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((LPCVOID)src, &mbi, sizeof(mbi)))
            break;
        const uint64_t regionStart = (uint64_t)mbi.BaseAddress;
        const uint64_t regionEnd = regionStart + mbi.RegionSize;
        if (src < regionStart || mbi.State != MEM_COMMIT || !ReadableProtect(mbi.Protect))
            break;
        while (src < regionEnd && done < len) {
            const uint64_t pageEnd = (src + 0x1000) & ~0xFFFull;
            const uint64_t stop = pageEnd < regionEnd ? pageEnd : regionEnd;
            size_t chunk = (size_t)(stop - src);
            if (chunk > len - done)
                chunk = len - done;
            const size_t copied = CopyChunk(dst + done, (const uint8_t*)src, chunk);
            done += (uint32_t)copied;
            if (copied < chunk)
                return done;
            src += chunk;
        }
    }
    return done;
}

uint8_t Probe(uint64_t addr, uint32_t len)
{
    uint8_t scratch[256];
    uint64_t p = addr;
    uint32_t left = len;
    while (left) {
        const uint32_t n = left < sizeof(scratch) ? left : (uint32_t)sizeof(scratch);
        if (Read(p, scratch, n) != n)
            return 0;
        p += n;
        left -= n;
    }
    return 1;
}

uint8_t Arm(int32_t slot, uint64_t address)
{
    if (slot < 0 || slot >= (int)kSlotCount || !address)
        return 0;
    SlotState& s = g_slots[slot];
    uint64_t expected = 0;
    if (!s.address.compare_exchange_strong(expected, (uint64_t)1)) // 1 = arming, blocks a second owner
        return 0;
    if (!InAnyImage(address)) {
        s.address.store(0, std::memory_order_release);
        return 0;
    }
    if (!EnsureVeh()) {
        s.address.store(0, std::memory_order_release);
        return 0;
    }
    s.hits.store(0, std::memory_order_relaxed);
    s.rcx.store(0, std::memory_order_relaxed);
    s.rdx.store(0, std::memory_order_relaxed);
    s.r8.store(0, std::memory_order_relaxed);
    s.r9.store(0, std::memory_order_relaxed);
    s.rsp.store(0, std::memory_order_relaxed);
    ApplyToThreads(slot, address);
    s.address.store(address, std::memory_order_release);
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, GetCurrentProcessId());
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            if (Thread32First(snap, &te)) {
                do {
                    if (te.th32OwnerProcessID == GetCurrentProcessId())
                        g_armedThreads.insert(te.th32ThreadID);
                } while (Thread32Next(snap, &te));
            }
            CloseHandle(snap);
        }
        g_armedThreads.insert(GetCurrentThreadId());
    }
    Log("memory: root slot %d armed at 0x%llX", slot, (unsigned long long)address);
    return 1;
}

void Disarm(int32_t slot)
{
    if (slot < 0 || slot >= (int)kSlotCount)
        return;
    SlotState& s = g_slots[slot];
    const uint64_t was = s.address.exchange(0, std::memory_order_release);
    if (!was)
        return;
    // Held across the clear so Maintain cannot re-arm this slot afterwards.
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        ApplyToThreads(slot, 0);
    }
    Log("memory: root slot %d disarmed (hits %llu)", slot, (unsigned long long)s.hits.load(std::memory_order_relaxed));
}

void Maintain()
{
    bool anyArmed = false;
    for (int i = 0; i < (int)kSlotCount; i++)
        anyArmed = anyArmed || g_slots[i].address.load(std::memory_order_relaxed) > 1; // >1: skip the arming sentinel
    if (!anyArmed)
        return;
    std::vector<uint32_t> fresh;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId();
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid)
                    continue;
                if (g_armedThreads.insert(te.th32ThreadID).second)
                    fresh.push_back(te.th32ThreadID);
            } while (Thread32Next(snap, &te));
        }
        g_armedThreads.insert(GetCurrentThreadId());
    }
    CloseHandle(snap);
    // Same lock as Disarm, so a slot disarmed meanwhile is never written into a new thread.
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        for (uint32_t tid : fresh) {
            for (int slot = 0; slot < (int)kSlotCount; slot++) {
                const uint64_t address = g_slots[slot].address.load(std::memory_order_relaxed);
                if (address < 2)
                    continue; // disarmed, or mid-arm sentinel
                HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, tid);
                if (!t)
                    continue;
                if (SuspendThread(t) != (DWORD)-1) {
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                    if (GetThreadContext(t, &c)) {
                        (&c.Dr0)[slot] = address;
                        c.Dr7 |= (1ull << (2 * slot));
                        c.Dr6 = 0;
                        SetThreadContext(t, &c);
                    }
                    ResumeThread(t);
                }
                CloseHandle(t);
            }
        }
    }
    if (!fresh.empty())
        Log("memory: armed %u new thread(s)", (unsigned)fresh.size());
}

uint8_t Latest(int32_t slot, uint64_t* outArgs, uint64_t* outHits)
{
    if (slot < 0 || slot >= (int)kSlotCount)
        return 0;
    SlotState& s = g_slots[slot];
    if (outArgs) {
        outArgs[0] = s.rcx.load(std::memory_order_relaxed);
        outArgs[1] = s.rdx.load(std::memory_order_relaxed);
        outArgs[2] = s.r8.load(std::memory_order_relaxed);
        outArgs[3] = s.r9.load(std::memory_order_relaxed);
        outArgs[4] = s.rsp.load(std::memory_order_relaxed);
    }
    if (outHits)
        *outHits = s.hits.load(std::memory_order_relaxed);
    return s.address.load(std::memory_order_relaxed) > 1 ? 1 : 0; // >1: not the arming sentinel
}

bool ClientImage(uint64_t* base, uint64_t* size)
{
    if (!base || !size || !LoadModuleFacts())
        return false;
    *base = g_base.load(std::memory_order_relaxed);
    *size = g_imageSize.load(std::memory_order_relaxed);
    return true;
}

} // namespace cg::memory
