#include "memory.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "log.h"
#include "perf.h"
#include "safemem.h"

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
    // Last address written to the debug registers; kept after disarm, as threads that missed the clear still hit it.
    std::atomic<uint64_t> drAddress{0};
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> rcx{0}, rdx{0}, r8{0}, r9{0}, rsp{0};
};
SlotState g_slots[kSlotCount];
std::atomic<bool> g_vehInstalled{false};
// Set before the handler is installed.
std::atomic<bool> g_underWine{false};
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
// A signature that found no unique match is scanned again after 1 s, then 2, 4 ... up to kMaxRetryMs.
struct SigMiss {
    uint64_t next = 0;
    uint32_t scans = 0;
};
std::unordered_map<std::string, SigMiss> g_sigMisses;
constexpr uint64_t kMaxRetryMs = 64000;

// Offsets of unique matches found in an exe with the same identity, keyed by id and pattern; under g_cacheMutex.
std::unordered_map<std::string, uint64_t> g_diskSigs;
uint64_t g_exeIdentity = 0;
bool g_diskLoaded = false;
constexpr size_t kMaxDiskSigs = 1024;

std::once_flag g_workerOnce;
std::atomic<bool> g_workerUp{false};

// Ids of threads that started while a slot was armed, from DLL_THREAD_ATTACH; 0 = free. Thread ids are multiples of 4.
constexpr uint32_t kAttachSlots = 128;
std::atomic<uint32_t> g_attach[kAttachSlots];
std::atomic<uint32_t> g_attachLimit{kAttachSlots};
std::atomic<bool> g_attachOverflow{false};
std::atomic<bool> g_fullPass{false};
std::atomic<bool> g_attachLogged{false};
std::atomic<HANDLE> g_wake{nullptr};
// Catches threads that skip thread attach (THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH) or started during an Arm.
constexpr ULONGLONG kFullPassMs = 45000;

// Readable regions seen by Read on this thread, valid for the present they were queried in and at most one tick.
struct RegionHit {
    uint64_t start = 0, end = 0, gen = 0, tick = 0;
};
constexpr uint32_t kRegionHits = 8;
thread_local RegionHit t_regions[kRegionHits];
thread_local uint32_t t_regionNext = 0;
std::atomic<uint64_t> g_frameGen{1};

// Reads memory that may be unmapped at any time. Returns bytes copied; faults are contained.
size_t CopyChunk(uint8_t* dst, const uint8_t* src, size_t n) { return safemem::Copy(dst, src, n) ? n : 0; }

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
    uint64_t dr6 = c.Dr6 & 0xF; // B0..B3, the instruction-breakpoint class only; TF (BS) passes through
    // Proton-Wine reports hits on threads armed from another thread with Dr6 = 0; a real single-step carries BS.
    if (!dr6 && !(c.Dr6 & 0x4000) && g_underWine.load(std::memory_order_relaxed)) {
        for (uint32_t slot = 0; slot < kSlotCount; slot++)
            if (g_slots[slot].drAddress.load(std::memory_order_relaxed) == c.Rip)
                dr6 |= 1ull << slot;
    }
    if (!dr6)
        return EXCEPTION_CONTINUE_SEARCH;
    // Only these breakpoints raise instruction-class single-steps here, so every one is consumed,
    // including hits racing a disarm. An escaped step is an unhandled exception in the game.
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
            s.hits.fetch_add(1, std::memory_order_release);
        }
    }
    c.Dr6 = 0; // bits are clear-on-write
    c.EFlags |= 0x10000; // resume flag: run the watched instruction without re-faulting
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool EnsureVeh()
{
    if (g_vehInstalled.load(std::memory_order_acquire))
        return true;
    g_underWine.store(RunningUnderWine(), std::memory_order_relaxed);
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

// Byte counts over a sample of the scanned image, so each scan can memchr for its rarest byte.
std::once_flag g_freqOnce;
uint32_t g_byteFreq[256];

void CountBytes()
{
    for (const auto& range : ScanRanges())
        for (uint64_t a = range.first; a < range.second; a += 61)
            g_byteFreq[*(const uint8_t*)a]++;
}

bool MatchesAt(const Pattern& pat, const uint8_t* p)
{
    for (size_t j = 0; j < pat.bytes.size(); j++)
        if (pat.mask[j] && p[j] != pat.bytes[j])
            return false;
    return true;
}

// Returns the unique match or 0; *matches gets the hit count. Multiple matches fail closed.
uint64_t ScanOnce(const Pattern& pat, int* matches)
{
    std::call_once(g_freqOnce, CountBytes);
    size_t anchor = pat.mask.size();
    for (size_t j = 0; j < pat.mask.size(); j++)
        if (pat.mask[j] && (anchor == pat.mask.size() || g_byteFreq[pat.bytes[j]] < g_byteFreq[pat.bytes[anchor]]))
            anchor = j;
    if (anchor == pat.mask.size())
        return 0; // all wildcards match everywhere; meaningless
    *matches = 0;
    uint64_t found = 0;
    const uint8_t key = pat.bytes[anchor];
    for (const auto& range : ScanRanges()) {
        const uint8_t* p = (const uint8_t*)range.first;
        size_t n = (size_t)(range.second - range.first);
        if (pat.bytes.size() > n)
            continue;
        const size_t last = n - pat.bytes.size();
        size_t pos = 0;
        while (pos <= last) {
            const uint8_t* hit = Memchr(p + pos + anchor, key, last - pos + 1);
            if (!hit)
                break;
            pos = (size_t)(hit - p) - anchor;
            if (MatchesAt(pat, p + pos)) {
                if (++*matches > 1)
                    return 0;
                found = range.first + pos;
            }
            pos++;
        }
    }
    return found;
}

uint64_t Fnv(uint64_t h, const void* data, size_t n)
{
    const uint8_t* b = (const uint8_t*)data;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

uint64_t PatternHash(const Pattern& pat)
{
    uint64_t h = Fnv(0xCBF29CE484222325ull, pat.bytes.data(), pat.bytes.size());
    return Fnv(h, pat.mask.data(), pat.mask.size());
}

// File size and write time, PE stamp, checksum and image size, and the mapped header bytes without ImageBase,
// which the loader rewrites when it relocates the image.
uint64_t ExeIdentity()
{
    const uint64_t base = g_base.load(std::memory_order_relaxed);
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!n || n >= sizeof(path) / sizeof(path[0]) || !GetFileAttributesExW(path, GetFileExInfoStandard, &fa))
        return 0;
    uint64_t h = Fnv(0xCBF29CE484222325ull, &fa.nFileSizeHigh, 4);
    h = Fnv(h, &fa.nFileSizeLow, 4);
    h = Fnv(h, &fa.ftLastWriteTime, sizeof(fa.ftLastWriteTime));
    h = Fnv(h, &nt->FileHeader.TimeDateStamp, 4);
    h = Fnv(h, &nt->OptionalHeader.CheckSum, 4);
    h = Fnv(h, &nt->OptionalHeader.SizeOfImage, 4);
    const uint64_t headers = nt->OptionalHeader.SizeOfHeaders;
    const uint64_t field = (uint64_t)&nt->OptionalHeader.ImageBase - base;
    if (headers && headers <= g_imageSize.load(std::memory_order_relaxed) && field + 8 <= headers) {
        h = Fnv(h, (const void*)base, (size_t)field);
        h = Fnv(h, (const void*)(base + field + 8), (size_t)(headers - field - 8));
    }
    return h ? h : 1;
}

std::wstring SigCachePath() { return HomeDir() + L"\\sigcache.txt"; }

std::string DiskKey(const std::string& id, uint64_t patternHash)
{
    char hex[20];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)patternHash);
    return std::string(hex) + " " + id;
}

// Called with g_cacheMutex held. Lines: "chaosgate sigcache 1", "exe <identity>", then "<offset> <pattern hash> <id>".
void LoadDiskSigs()
{
    if (g_diskLoaded)
        return;
    g_diskLoaded = true;
    g_exeIdentity = ExeIdentity();
    if (!g_exeIdentity)
        return;
    FILE* f = _wfopen(SigCachePath().c_str(), L"rb");
    if (!f)
        return;
    char line[512];
    unsigned long long identity = 0;
    if (!fgets(line, sizeof(line), f) || strncmp(line, "chaosgate sigcache 1", 20) != 0 || !fgets(line, sizeof(line), f) ||
        sscanf(line, "exe %llx", &identity) != 1 || identity != g_exeIdentity) {
        fclose(f);
        return;
    }
    while (fgets(line, sizeof(line), f) && g_diskSigs.size() < kMaxDiskSigs) {
        unsigned long long offset = 0, hash = 0;
        int used = 0;
        if (sscanf(line, "%llx %llx %n", &offset, &hash, &used) != 2 || used <= 0)
            continue;
        std::string id(line + used);
        while (!id.empty() && (id.back() == '\n' || id.back() == '\r'))
            id.pop_back();
        if (!id.empty())
            g_diskSigs[DiskKey(id, hash)] = offset;
    }
    fclose(f);
}

// Called with g_cacheMutex held.
void SaveDiskSigs()
{
    if (!g_exeIdentity)
        return;
    const std::wstring path = SigCachePath(), tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f)
        return;
    fprintf(f, "chaosgate sigcache 1\nexe %016llx\n", (unsigned long long)g_exeIdentity);
    for (const auto& kv : g_diskSigs)
        fprintf(f, "%llx %s\n", (unsigned long long)kv.second, kv.first.c_str());
    const bool ok = fflush(f) == 0;
    fclose(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        DeleteFileW(tmp.c_str());
}

// The cached offset holds only when the pattern still matches there, inside the scanned ranges.
uint64_t VerifyAt(const Pattern& pat, uint64_t offset)
{
    const uint64_t base = g_base.load(std::memory_order_relaxed);
    if (offset >= g_imageSize.load(std::memory_order_relaxed))
        return 0;
    const uint64_t at = base + offset;
    for (const auto& range : ScanRanges())
        if (at >= range.first && at <= range.second && range.second - at >= pat.bytes.size())
            return MatchesAt(pat, (const uint8_t*)at) ? at : 0;
    return 0;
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

// Sets DR registers on every other thread of this process. Returns threads touched; their ids go to done.
int ApplyToThreads(int slot, uint64_t address, std::vector<uint32_t>* done = nullptr)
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
            bool set = false;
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
                set = SetThreadContext(t, &c) != 0;
            }
            ResumeThread(t);
            CloseHandle(t);
            // After the resume: the suspended thread may hold the heap lock.
            if (set) {
                touched++;
                if (done)
                    done->push_back(te.th32ThreadID);
            }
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

// End of the readable region holding addr, or 0. Only readable answers are reused: a guard page is always queried.
uint64_t ReadableEnd(uint64_t addr)
{
    const uint64_t gen = g_frameGen.load(std::memory_order_relaxed), tick = GetTickCount64();
    for (const RegionHit& r : t_regions)
        if (r.gen == gen && r.tick == tick && addr >= r.start && addr < r.end)
            return r.end;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)))
        return 0;
    const uint64_t start = (uint64_t)mbi.BaseAddress, end = start + mbi.RegionSize;
    if (addr < start || addr >= end || mbi.State != MEM_COMMIT || !ReadableProtect(mbi.Protect))
        return 0;
    t_regions[t_regionNext++ % kRegionHits] = RegionHit{start, end, gen, tick};
    return end;
}

// Writes every armed slot into one other thread. Caller holds g_threadMutex; nothing allocates while the thread is suspended.
bool ArmThread(DWORD tid)
{
    uint64_t address[kSlotCount];
    bool any = false;
    for (uint32_t slot = 0; slot < kSlotCount; slot++) {
        address[slot] = g_slots[slot].address.load(std::memory_order_relaxed);
        any = any || address[slot] >= 2; // <2: disarmed, or mid-arm sentinel
    }
    if (!any)
        return false;
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, tid);
    if (!t)
        return false;
    bool set = false;
    if (SuspendThread(t) != (DWORD)-1) {
        CONTEXT c{};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &c)) {
            for (uint32_t slot = 0; slot < kSlotCount; slot++) {
                if (address[slot] < 2)
                    continue;
                (&c.Dr0)[slot] = address[slot];
                c.Dr7 |= (1ull << (2 * slot));
            }
            c.Dr6 = 0;
            set = SetThreadContext(t, &c) != 0;
        }
        ResumeThread(t);
    }
    CloseHandle(t);
    return set;
}

void ArmSelf()
{
    for (int slot = 0; slot < (int)kSlotCount; slot++) {
        const uint64_t address = g_slots[slot].address.load(std::memory_order_relaxed);
        if (address >= 2)
            ApplySelf(slot, address);
    }
}

bool AnyArmed()
{
    for (uint32_t i = 0; i < kSlotCount; i++)
        if (g_slots[i].address.load(std::memory_order_relaxed) > 1) // >1: skip the arming sentinel
            return true;
    return false;
}

// Arms threads created since the last pass. The calling thread is armed through its own context, never suspended.
void MaintainNow()
{
    if (!AnyArmed())
        return;
    const int64_t t0 = perf::Now();
    struct Timed {
        int64_t t0;
        ~Timed() { perf::maintain.Add(perf::Since(t0)); }
    } timed{t0};
    std::vector<uint32_t> fresh;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        if (g_armedThreads.insert(self).second)
            ArmSelf();
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid)
                    continue;
                if (g_armedThreads.insert(te.th32ThreadID).second)
                    fresh.push_back(te.th32ThreadID);
            } while (Thread32Next(snap, &te));
        }
    }
    CloseHandle(snap);
    // Same lock as Disarm, so a slot disarmed meanwhile is never written into a new thread.
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        for (uint32_t tid : fresh)
            ArmThread(tid);
    }
    if (!fresh.empty())
        Log("memory: armed %u new thread(s)", (unsigned)fresh.size());
}

// Arms the threads queued by thread attach. Ids are armed even when already in g_armedThreads: ids are reused.
void ArmAttached()
{
    // Left queued while nothing is armed, so a thread started during Arm is not dropped.
    if (!AnyArmed())
        return;
    uint32_t tids[kAttachSlots];
    uint32_t n = 0;
    for (std::atomic<uint32_t>& slot : g_attach)
        if (slot.load(std::memory_order_relaxed))
            if (const uint32_t tid = slot.exchange(0, std::memory_order_acquire))
                tids[n++] = tid;
    if (!n)
        return;
    const DWORD self = GetCurrentThreadId();
    uint32_t armed = 0, first = 0;
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        for (uint32_t i = 0; i < n; i++) {
            if (tids[i] == self) {
                ArmSelf();
                g_armedThreads.insert(self);
                continue;
            }
            if (ArmThread(tids[i])) {
                g_armedThreads.insert(tids[i]);
                first = first ? first : tids[i];
                armed++;
            }
        }
    }
    perf::attachArmed.fetch_add(armed, std::memory_order_relaxed);
    if (armed && !g_attachLogged.exchange(true))
        Log("memory: thread attach arming active (first thread %lu)", (unsigned long)first);
}

DWORD WINAPI MaintainWorker(void* wake)
{
    if (!wake) {
        for (;;) {
            Sleep(1000);
            MaintainNow();
        }
    }
    ULONGLONG nextFull = 0; // first full pass right after the first Arm
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        WaitForSingleObject((HANDLE)wake, now >= nextFull ? 0 : (DWORD)(nextFull - now));
        ArmAttached();
        const bool overflow = g_attachOverflow.exchange(false, std::memory_order_acquire);
        const bool asked = g_fullPass.exchange(false, std::memory_order_acquire);
        if (overflow || asked || GetTickCount64() >= nextFull) {
            if (overflow) {
                // Dropped ids may belong to new threads that reuse an id still listed as armed.
                std::lock_guard<std::mutex> l(g_threadMutex);
                g_armedThreads.clear();
            }
            MaintainNow();
            nextFull = GetTickCount64() + kFullPassMs;
        }
    }
}

// The DLL is pinned, so the worker never outlives its code.
void StartWorker()
{
    std::call_once(g_workerOnce, [] {
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const DWORD eventError = wake ? 0 : GetLastError();
        HANDLE h = CreateThread(nullptr, 64 * 1024, &MaintainWorker, wake, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (h) {
            CloseHandle(h);
            g_wake.store(wake, std::memory_order_release);
            g_workerUp = true;
            if (wake)
                Log("memory: new threads are armed by a worker as they start, with a full check every %llu s",
                    (unsigned long long)(kFullPassMs / 1000));
            else
                Log("memory: new threads are armed by a worker thread once a second (no wake event, error %lu)", eventError);
        } else {
            if (wake)
                CloseHandle(wake);
            Log("memory: no worker thread (error %lu); new threads are armed on the frame", GetLastError());
        }
    });
}

void WakeWorker()
{
    if (HANDLE wake = g_wake.load(std::memory_order_acquire))
        SetEvent(wake);
}

} // namespace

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
        auto miss = g_sigMisses.find(key);
        if (miss != g_sigMisses.end() && GetTickCount64() < miss->second.next)
            return 0;
    }
    Pattern pat;
    if (!ParsePattern(pattern, pat))
        return 0;
    const bool storable = key.find_first_of("\r\n") == std::string::npos && key.size() < 400;
    const std::string diskKey = storable ? DiskKey(key, PatternHash(pat)) : std::string();
    {
        std::lock_guard<std::mutex> l(g_cacheMutex);
        LoadDiskSigs();
        auto d = storable ? g_diskSigs.find(diskKey) : g_diskSigs.end();
        if (d != g_diskSigs.end()) {
            if (const uint64_t at = VerifyAt(pat, d->second)) {
                g_sigCache[key] = at;
                g_sigMisses.erase(key);
                Log("memory: sig '%s' at 0x%llX (cached)", id, (unsigned long long)at);
                return at;
            }
            g_diskSigs.erase(d);
        }
    }
    int matches = 0;
    const int64_t t0 = perf::Now();
    const uint64_t hit = ScanOnce(pat, &matches);
    const uint64_t us = perf::Since(t0);
    perf::scans.Add(us);
    std::lock_guard<std::mutex> l(g_cacheMutex);
    if (hit) {
        g_sigCache[key] = hit;
        g_sigMisses.erase(key);
        Log("memory: sig '%s' at 0x%llX (scan %llu us)", id, (unsigned long long)hit, (unsigned long long)us);
        if (storable && g_exeIdentity && g_diskSigs.size() < kMaxDiskSigs) {
            g_diskSigs[diskKey] = hit - g_base.load(std::memory_order_relaxed);
            SaveDiskSigs();
        }
        return hit;
    }
    SigMiss& m = g_sigMisses[key];
    m.scans++;
    if (m.scans > 1 && matches == 0)
        perf::emptyRescans.fetch_add(1, std::memory_order_relaxed);
    const uint64_t delay = std::min<uint64_t>(kMaxRetryMs, 1000ull << std::min<uint32_t>(m.scans - 1, 16));
    m.next = GetTickCount64() + delay;
    if (m.scans == 1 || delay == kMaxRetryMs) {
        if (matches > 1)
            Log("memory: sig '%s' refused (%d matches, scan %llu us); re-pin the pattern; next try in %llu s", id, matches,
                (unsigned long long)us, (unsigned long long)(delay / 1000));
        else
            Log("memory: sig '%s' not found (scan %llu us); next try in %llu s", id, (unsigned long long)us,
                (unsigned long long)(delay / 1000));
    }
    return 0;
}

uint32_t Read(uint64_t addr, void* out, uint32_t len)
{
    if (!out || !len)
        return 0;
    perf::reads.fetch_add(1, std::memory_order_relaxed);
    uint8_t* dst = (uint8_t*)out;
    uint64_t src = addr;
    uint32_t done = 0;
    while (done < len) {
        const uint64_t regionEnd = ReadableEnd(src);
        if (!regionEnd)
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

void NewFrame() { g_frameGen.fetch_add(1, std::memory_order_relaxed); }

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
    {
        // Same lock as Disarm and Maintain: each rewrites whole debug-register sets.
        std::lock_guard<std::mutex> l(g_threadMutex);
        // Only threads actually set count as armed; Maintain covers the rest.
        std::vector<uint32_t> done;
        s.drAddress.store(address, std::memory_order_relaxed);
        ApplyToThreads(slot, address, &done);
        s.address.store(address, std::memory_order_release);
        g_armedThreads.insert(done.begin(), done.end());
        g_armedThreads.insert(GetCurrentThreadId());
    }
    Log("memory: root slot %d armed at 0x%llX", slot, (unsigned long long)address);
    // Threads started during the pass above were queued while the slot was still the sentinel.
    g_fullPass.store(true, std::memory_order_release);
    StartWorker();
    WakeWorker();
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
        // Thread ids are reused; with nothing armed, forget them so the next Arm covers every thread.
        bool any = false;
        for (int i = 0; i < (int)kSlotCount; i++)
            any = any || g_slots[i].address.load(std::memory_order_relaxed) != 0;
        if (!any)
            g_armedThreads.clear();
    }
    Log("memory: root slot %d disarmed (hits %llu)", slot, (unsigned long long)s.hits.load(std::memory_order_relaxed));
}

void OnThreadAttach()
{
    HANDLE wake = g_wake.load(std::memory_order_acquire);
    if (!wake)
        return;
    bool any = false;
    for (uint32_t i = 0; i < kSlotCount; i++)
        any = any || g_slots[i].address.load(std::memory_order_relaxed) != 0;
    if (!any)
        return;
    const uint32_t tid = GetCurrentThreadId(), limit = g_attachLimit.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < limit; i++) {
        uint32_t expected = 0;
        if (g_attach[(tid / 4 + i) % limit].compare_exchange_strong(expected, tid, std::memory_order_release,
                                                                   std::memory_order_relaxed)) {
            SetEvent(wake);
            return;
        }
    }
    g_attachOverflow.store(true, std::memory_order_release);
    SetEvent(wake);
}

#ifdef CG_TEST
void TestAttachSlots(uint32_t n) { g_attachLimit.store(n < kAttachSlots ? n : kAttachSlots, std::memory_order_relaxed); }
void TestForceWine(bool on) { g_underWine.store(on, std::memory_order_relaxed); }
long TestRootHandler(void* exceptionPointers) { return RootHandler((PEXCEPTION_POINTERS)exceptionPointers); }
#endif

void Maintain()
{
    if (!g_workerUp.load(std::memory_order_relaxed))
        MaintainNow();
}

uint8_t Latest(int32_t slot, uint64_t* outArgs, uint64_t* outHits)
{
    if (slot < 0 || slot >= (int)kSlotCount)
        return 0;
    SlotState& s = g_slots[slot];
    // Hits first: a hit landing between the loads must not pair a count with empty arguments.
    const uint64_t hits = s.hits.load(std::memory_order_acquire);
    if (outArgs) {
        outArgs[0] = s.rcx.load(std::memory_order_relaxed);
        outArgs[1] = s.rdx.load(std::memory_order_relaxed);
        outArgs[2] = s.r8.load(std::memory_order_relaxed);
        outArgs[3] = s.r9.load(std::memory_order_relaxed);
        outArgs[4] = s.rsp.load(std::memory_order_relaxed);
    }
    if (outHits)
        *outHits = hits;
    return s.address.load(std::memory_order_relaxed) > 1 ? 1 : 0; // >1: not the arming sentinel
}

uint8_t CompareExchange(uint64_t addr, uint32_t value, uint32_t expected, uint32_t* observed)
{
    uint32_t seen = 0;
    if (observed)
        *observed = 0;
    if (!addr || (addr & 3))
        return 0;
    uint64_t base = 0, size = 0;
    if (ClientImage(&base, &size) && addr >= base && addr - base < size)
        return 0;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)))
        return 0;
    // Exact PAGE_READWRITE also refuses guard, no-cache and write-combine pages; MEM_PRIVATE refuses image and mapped views.
    if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || mbi.Protect != PAGE_READWRITE)
        return 0;
    if (!safemem::CompareExchange32(reinterpret_cast<uint32_t*>(addr), value, expected, &seen))
        return 0;
    if (observed)
        *observed = seen;
    return 1;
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
