#include "memory.h"

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "log.h"
#include "perf.h"
#include "roothook.h"
#include "roottrap.h"
#include "safemem.h"

#ifndef PAGE_EXECUTE_WRITECOPY
#define PAGE_EXECUTE_WRITECOPY 0x80
#endif
#ifndef CONTEXT_DEBUG_REGISTERS
#define CONTEXT_DEBUG_REGISTERS 0x00100010L
#endif

// Debug-register probe target; the volatile store keeps it a real function.
volatile uint32_t g_drProbeSink = 0;
extern "C" __attribute__((noinline, used)) void CgDrProbe() { g_drProbeSink = g_drProbeSink + 1; }

namespace cg::memory {
namespace {

// Debug registers; the slots after them are entry hooks, or entry traps in trap mode.
constexpr uint32_t kSlotCount = 4, kSlotTotal = kSlotCount + 512;
constexpr uint8_t kKindBreakpoint = 1, kKindTrap = 2, kKindHook = 3;

struct SlotState {
    std::atomic<uint64_t> address{0}; // 0 = disarmed
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> rcx{0}, rdx{0}, r8{0}, r9{0}, rsp{0};
    // Set at arm; a slot keeps its kind after a mode switch.
    std::atomic<uint8_t> kind{0};
    std::atomic<int> site{-1};
    std::atomic<uint64_t> hitsBase{0};
    std::atomic<bool> firstHitLogged{false};
    // Last address put in debug registers; kept through the set and clear passes for Dr6-clear hits.
    std::atomic<uint64_t> drAddress{0};
};
SlotState g_slots[kSlotTotal];
// The last 32 distinct addresses put in a debug register, for Dr6-clear hits on threads a disarm pass missed.
// Past 32 the oldest is overwritten.
constexpr uint32_t kDrEver = 32;
std::atomic<uint64_t> g_drEver[kDrEver];
std::atomic<uint32_t> g_drEverNext{0};
std::atomic<bool> g_drEverWrapped{false};
// Only Wine reports breakpoint hits with Dr6 clear. Set before the handler is registered from the ntdll exports, and
// by the mode thread before the mode is published when the probe hit arrives with Dr6 clear.
std::atomic<bool> g_wineHost{false};
std::atomic<bool> g_vehInstalled{false};
std::atomic<void*> g_vehHandle{nullptr};

std::mutex g_threadMutex;
std::unordered_set<uint32_t> g_armedThreads;

std::atomic<uint8_t> g_mode{kModePending};
// Set before the mode is published.
std::atomic<bool> g_hooks{false};
std::once_flag g_modeOnce;
// CHAOSGATE_ROOTS=breakpoints: no switch to entry traps.
std::atomic<bool> g_modeForced{false};
std::atomic<bool> g_drProbeHit{false};
std::atomic<bool> g_drProbeDr6Clear{false};
#ifdef CG_TEST
std::atomic<bool> g_testProbeDr6Clear{false};
#endif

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
constexpr uint32_t kRegionHits = 32;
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
    if (info->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT)
        return roottrap::Handle(*info->ContextRecord, (uint64_t)info->ExceptionRecord->ExceptionAddress) ||
                       roothook::Handle(*info->ContextRecord, (uint64_t)info->ExceptionRecord->ExceptionAddress)
                   ? EXCEPTION_CONTINUE_EXECUTION
                   : EXCEPTION_CONTINUE_SEARCH;
    if (info->ExceptionRecord->ExceptionCode != 0x80000004 /* STATUS_SINGLE_STEP */)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT& c = *info->ContextRecord;
    // Wine can report this hit with Dr6 clear; nothing else single-steps CgDrProbe.
    if (c.Rip == (uint64_t)&CgDrProbe) {
        uint64_t probeDr6 = c.Dr6;
#ifdef CG_TEST
        if (g_testProbeDr6Clear.load(std::memory_order_relaxed))
            probeDr6 = 0;
#endif
        g_drProbeDr6Clear.store(!(probeDr6 & 1), std::memory_order_relaxed);
        g_drProbeHit.store(true, std::memory_order_relaxed);
        c.Dr6 = 0;
        c.EFlags |= 0x10000;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    uint64_t dr6 = c.Dr6 & 0xF; // B0..B3, the instruction-breakpoint class only; TF (BS) passes through
    // A hit arrives with Dr6 clear when the thread's debug registers were set while it was on its way here, and on Wine for
    // every thread armed by another one: match Rip to the debug-register addresses.
    // BS (0x4000) marks a real single step; TF is already clear in the delivered context.
    if (!dr6 && !(c.Dr6 & 0x4000)) {
        for (uint32_t slot = 0; slot < kSlotCount; slot++)
            if (g_slots[slot].drAddress.load(std::memory_order_relaxed) == c.Rip)
                dr6 |= 1ull << slot;
        if (!dr6)
            for (const std::atomic<uint64_t>& a : g_drEver)
                if (a.load(std::memory_order_relaxed) == c.Rip) {
                    c.EFlags |= 0x10000;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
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
        if (armed > 1 && s.kind.load(std::memory_order_relaxed) == kKindBreakpoint) {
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

std::wstring TestEnv(const wchar_t* name);

bool WineHost()
{
    if (const std::wstring t = TestEnv(L"CHAOSGATE_TEST_WINE"); !t.empty())
        return t == L"1";
    return RunningUnderWine();
}

// Returns true the first time an older address is overwritten.
bool RememberDrAddress(uint64_t address)
{
    for (std::atomic<uint64_t>& a : g_drEver) {
        uint64_t seen = a.load(std::memory_order_relaxed);
        if (seen == address)
            return false;
        if (!seen && a.compare_exchange_strong(seen, address, std::memory_order_relaxed))
            return false;
        if (seen == address)
            return false;
    }
    g_drEver[g_drEverNext.fetch_add(1, std::memory_order_relaxed) % kDrEver].store(address, std::memory_order_relaxed);
    return !g_drEverWrapped.exchange(true, std::memory_order_relaxed);
}

bool EnsureVeh()
{
    if (g_vehInstalled.load(std::memory_order_acquire))
        return true;
    g_wineHost.store(WineHost(), std::memory_order_relaxed);
    void* h = AddVectoredExceptionHandler(1, &RootHandler);
    if (!h)
        return false;
    void* expected = nullptr;
    if (!g_vehHandle.compare_exchange_strong(expected, h)) {
        // Another thread installed its handler first.
        RemoveVectoredExceptionHandler(h);
        return true;
    }
    g_vehInstalled.store(true, std::memory_order_release);
    return true;
}

// Registers the handler again as first, then drops the older registration, so a handler added since start does not
// see the trap int3 first. Once for the self-test and once at the first client entry trap.
std::once_flag g_vehFirstSelfTest, g_vehFirstClient;
void PutVehFirst(std::once_flag& once)
{
    std::call_once(once, [] {
        void* h = AddVectoredExceptionHandler(1, &RootHandler);
        if (!h)
            return;
        if (void* old = g_vehHandle.exchange(h))
            RemoveVectoredExceptionHandler(old);
        g_vehInstalled.store(true, std::memory_order_release);
    });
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

#ifdef CG_TEST
std::atomic<bool> g_testAnchorFirst{false};
#endif

// Byte counts over a sample of the scanned image, so each scan can memchr for its rarest byte.
std::once_flag g_freqOnce;
uint32_t g_byteFreq[256];

void CountBytes()
{
    for (const auto& range : ScanRanges())
        for (uint64_t a = range.first; a < range.second; a += 61)
            g_byteFreq[*(const uint8_t*)a]++;
}

// Compares against the original bytes where an entry trap or hook sits.
bool MatchesAt(const Pattern& pat, const uint8_t* p)
{
    if (!roottrap::AnyPublished() && !roothook::AnyPublished()) {
        for (size_t j = 0; j < pat.bytes.size(); j++)
            if (pat.mask[j] && p[j] != pat.bytes[j])
                return false;
        return true;
    }
    for (size_t j = 0; j < pat.bytes.size(); j++)
        if (pat.mask[j] && roothook::Original((uint64_t)p + j, roottrap::Original((uint64_t)p + j, p[j])) != pat.bytes[j])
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
#ifdef CG_TEST
    if (g_testAnchorFirst.load(std::memory_order_relaxed))
        for (anchor = 0; anchor < pat.mask.size() && !pat.mask[anchor]; anchor++) {
        }
#endif
    if (anchor == pat.mask.size())
        return 0; // all wildcards match everywhere; meaningless
    *matches = 0;
    uint64_t found = 0;
    const uint8_t key = pat.bytes[anchor];
    // memchr cannot stop on an anchor that sits on a trapped or hooked byte; those starts are tried below.
    std::vector<uint64_t> trapped(roottrap::kClientSites + 1 + (roothook::AnyPublished() ? roothook::kMaxSites * 5 : 0));
    uint32_t trappedCount = roottrap::AnyPublished() && key != 0xCC ? roottrap::TrappedSites(trapped.data(), roottrap::kClientSites + 1) : 0;
    if (roothook::AnyPublished())
        trappedCount += roothook::Hidden(key, trapped.data() + trappedCount, (uint32_t)trapped.size() - trappedCount);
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
        for (uint32_t k = 0; k < trappedCount; k++) {
            if (trapped[k] < range.first + anchor || trapped[k] - anchor - range.first > last)
                continue;
            const size_t at = (size_t)(trapped[k] - anchor - range.first);
            // A site disarmed during the scan may already have been counted by the memchr pass.
            if (found == range.first + at)
                continue;
            if (MatchesAt(pat, p + at)) {
                if (++*matches > 1)
                    return 0;
                found = range.first + at;
            }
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

#ifdef CG_TEST
std::atomic<uint64_t> g_testSetContexts{0};
// CHAOSGATE_TEST_DRSET=fail: every debug-register write of a root arm fails, as on a host that refuses them.
BOOL SetContext(HANDLE t, const CONTEXT* c)
{
    static const bool fail = [] {
        wchar_t v[8] = L"";
        GetEnvironmentVariableW(L"CHAOSGATE_TEST_DRSET", v, 8);
        return wcscmp(v, L"fail") == 0;
    }();
    g_testSetContexts.fetch_add(1, std::memory_order_relaxed);
    return fail ? FALSE : SetThreadContext(t, c);
}
#else
BOOL SetContext(HANDLE t, const CONTEXT* c) { return SetThreadContext(t, c); }
#endif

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
    SetContext(GetCurrentThread(), &c);
}

using NtGetNextThreadFn = LONG(NTAPI*)(HANDLE process, HANDLE thread, ACCESS_MASK access, ULONG attributes, ULONG flags, HANDLE* next);
constexpr DWORD kThreadContextAccess = THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION;

// Calls fn(id, handle) for every thread of this process; false when they could not be listed. A Toolhelp snapshot lists
// the threads of every process and takes tens of milliseconds, so it is only the fallback.
template <class Fn>
bool ForEachThread(DWORD access, Fn&& fn)
{
    static const auto next = (NtGetNextThreadFn)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread");
    constexpr LONG kNoMoreEntries = (LONG)0x8000001A;
    if (next) {
        HANDLE t = nullptr;
        bool any = false;
        LONG status;
        for (;;) {
            HANDLE after = nullptr;
            status = next(GetCurrentProcess(), t, access, 0, 0, &after);
            if (t)
                CloseHandle(t);
            if (status < 0)
                break;
            t = after;
            any = true;
            if (const DWORD id = GetThreadId(t))
                fn(id, t);
        }
        if (any && status == kNoMoreEntries)
            return true;
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId();
    for (BOOL more = Thread32First(snap, &te); more; more = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid)
            continue;
        if (HANDLE t = OpenThread(access, FALSE, te.th32ThreadID)) {
            fn(te.th32ThreadID, t);
            CloseHandle(t);
        }
    }
    CloseHandle(snap);
    return true;
}

struct Applied {
    bool snapshot = false;
    int attempts = 0; // other threads opened and suspended
    int touched = 0;  // of those, SetThreadContext succeeded
};

// Sets DR registers on every other thread of this process, then on the caller. Ids of threads touched go to done.
Applied ApplyToThreads(int slot, uint64_t address, std::vector<uint32_t>* done = nullptr)
{
    Applied r;
    const DWORD self = GetCurrentThreadId();
    r.snapshot = ForEachThread(kThreadContextAccess, [&](DWORD id, HANDLE t) {
        if (id == self || SuspendThread(t) == (DWORD)-1)
            return; // the caller is handled by ApplySelf below
        r.attempts++;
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
            set = SetContext(t, &c) != 0;
        }
        ResumeThread(t);
        // After the resume: the suspended thread may hold the heap lock.
        if (set) {
            r.touched++;
            if (done)
                done->push_back(id);
        }
    });
    ApplySelf(slot, address);
    return r;
}

#ifdef CG_TEST
std::atomic<uint32_t> g_testSnapshotFails{0};
std::atomic<uint32_t> g_testSnapshots{0};
#endif

HANDLE ModuleSnapshot()
{
#ifdef CG_TEST
    g_testSnapshots.fetch_add(1);
    for (uint32_t n = g_testSnapshotFails.load(); n;)
        if (g_testSnapshotFails.compare_exchange_weak(n, n - 1)) {
            SetLastError(ERROR_BAD_LENGTH);
            return INVALID_HANDLE_VALUE;
        }
#endif
    return CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
}

enum class InImage { No, Yes, Unknown };
std::atomic<uint32_t> g_snapshotLogs{0};
// After a failed module snapshot, arms outside the exe return Pending for this long without taking another.
constexpr uint64_t kSnapshotRetryMs = 250;
std::atomic<uint64_t> g_snapshotFailedAt{0};

// Whether the address is inside a loaded PE image, so breakpoints only land on mapped code.
InImage InAnyImage(uint64_t address)
{
    uint64_t exeBase = 0, exeSize = 0;
    if (ClientImage(&exeBase, &exeSize) && address >= exeBase && address - exeBase < exeSize)
        return InImage::Yes;
    const uint64_t now = GetTickCount64();
    if (const uint64_t failedAt = g_snapshotFailedAt.load(std::memory_order_relaxed); failedAt && now - failedAt < kSnapshotRetryMs)
        return InImage::Unknown;
    // ERROR_BAD_LENGTH: the module list changed during the snapshot.
    HANDLE snap = INVALID_HANDLE_VALUE;
    DWORD error = 0;
    for (int attempt = 0; attempt < 3 && snap == INVALID_HANDLE_VALUE; attempt++) {
        snap = ModuleSnapshot();
        error = snap == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        if (error && error != ERROR_BAD_LENGTH)
            break;
    }
    if (snap == INVALID_HANDLE_VALUE) {
        g_snapshotFailedAt.store(now ? now : 1, std::memory_order_relaxed);
        if (g_snapshotLogs.fetch_add(1, std::memory_order_relaxed) < 4)
            Log("memory: module snapshot failed (error %lu); root arm left pending", error);
        return InImage::Unknown;
    }
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    InImage in = InImage::No;
    if (Module32FirstW(snap, &me)) {
        do {
            const uint64_t base = (uint64_t)me.modBaseAddr;
            if (address >= base && address - base < me.modBaseSize) {
                in = InImage::Yes;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return in;
}

// End of the readable pages around addr, or 0 when its page is not in memory; guard pages count as that. VirtualQuery
// walks a whole region for its answer, 20 us and more in a large heap; this takes 2 us anywhere. left: bytes wanted.
uint64_t ResidentEnd(uint64_t addr, uint32_t left, uint64_t gen, uint64_t tick)
{
    constexpr uint64_t kPages = 64, kStep = 4;
    PSAPI_WORKING_SET_EX_INFORMATION w[kPages];
    const uint64_t block = addr & ~(kStep * 0x1000 - 1);
    const uint32_t pages = (uint32_t)std::min(kPages, ((addr - block + left - 1) / (kStep * 0x1000) + 1) * kStep);
    for (uint32_t i = 0; i < pages; i++)
        w[i].VirtualAddress = (void*)(block + i * 0x1000ull);
    if (!K32QueryWorkingSetEx(GetCurrentProcess(), w, pages * sizeof(w[0])))
        return 0;
    const auto good = [&w](uint32_t i) {
        return w[i].VirtualAttributes.Valid && ReadableProtect((DWORD)w[i].VirtualAttributes.Win32Protection);
    };
    uint32_t first = (uint32_t)((addr - block) >> 12), last = first;
    if (!good(first))
        return 0;
    while (first && good(first - 1))
        first--;
    while (last + 1 < pages && good(last + 1))
        last++;
    const uint64_t end = block + (last + 1) * 0x1000ull;
    t_regions[t_regionNext++ % kRegionHits] = RegionHit{block + first * 0x1000ull, end, gen, tick};
    return end;
}

// End of the readable region holding addr, or 0. Only readable answers are reused: a guard page is always queried.
uint64_t ReadableEnd(uint64_t addr, uint32_t left)
{
    const uint64_t gen = g_frameGen.load(std::memory_order_relaxed), tick = GetTickCount64();
    for (const RegionHit& r : t_regions)
        if (r.gen == gen && r.tick == tick && addr >= r.start && addr < r.end)
            return r.end;
    // Wine reads /proc for the pages and answers VirtualQuery from its own tables.
    static const bool wine = WineHost();
    if (const uint64_t end = wine ? 0 : ResidentEnd(addr, left, gen, tick))
        return end;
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
        address[slot] = g_slots[slot].kind.load(std::memory_order_relaxed) == kKindBreakpoint
                            ? g_slots[slot].address.load(std::memory_order_relaxed)
                            : 0;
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
            set = SetContext(t, &c) != 0;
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
        if (address >= 2 && g_slots[slot].kind.load(std::memory_order_relaxed) == kKindBreakpoint)
            ApplySelf(slot, address);
    }
}

// Breakpoint slots only: entry traps need no thread work.
bool AnyArmed()
{
    for (uint32_t i = 0; i < kSlotCount; i++)
        if (g_slots[i].address.load(std::memory_order_relaxed) > 1 && // >1: skip the arming sentinel
            g_slots[i].kind.load(std::memory_order_relaxed) == kKindBreakpoint)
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
    std::vector<uint32_t> ids, fresh;
    if (!ForEachThread(THREAD_QUERY_LIMITED_INFORMATION, [&](DWORD id, HANDLE) { ids.push_back(id); }))
        return;
    const DWORD self = GetCurrentThreadId();
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        if (g_armedThreads.insert(self).second)
            ArmSelf();
        for (uint32_t id : ids)
            if (g_armedThreads.insert(id).second)
                fresh.push_back(id);
    }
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

std::wstring Env(const wchar_t* name)
{
    wchar_t buf[64];
    const DWORD n = GetEnvironmentVariableW(name, buf, 64);
    std::wstring v = n && n < 64 ? std::wstring(buf, n) : std::wstring();
    for (wchar_t& c : v)
        c = (wchar_t)towlower(c);
    return v;
}

#ifdef CG_TEST
std::wstring TestEnv(const wchar_t* name) { return Env(name); }
#else
std::wstring TestEnv(const wchar_t*) { return {}; }
#endif

uint16_t HostMachine()
{
    if (const std::wstring t = TestEnv(L"CHAOSGATE_TEST_HOST"); !t.empty())
        return (uint16_t)wcstoul(t.c_str(), nullptr, 16);
    using Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    auto fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2");
    USHORT process = 0, native = 0;
    return fn && fn(GetCurrentProcess(), &process, &native) ? native : 0;
}

void NameThread(HANDLE h, const wchar_t* name)
{
    using Fn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    if (auto fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))
        fn(h, name);
}

const char* ModeName(uint8_t m)
{
    return m == kModeBreakpoints ? "breakpoints" : m == kModeTrap ? "trap" : m == kModeUnavailable ? "unavailable" : "pending";
}

// False when a thread keeps standing in [from, to) or cannot be looked at. The entry is held by an int3, so a thread seen
// outside once cannot come in again; one that is taking the int3 shows the byte after it for a moment.
bool ThreadsClear(uint64_t from, uint64_t to)
{
    const DWORD self = GetCurrentThreadId();
    std::vector<DWORD> left, still;
    for (int pass = 0; pass < 50; pass++) {
        still.clear();
        const bool listed = ForEachThread(kThreadContextAccess, [&](DWORD id, HANDLE t) {
            if (id == self || (pass && std::find(left.begin(), left.end(), id) == left.end()))
                return;
            bool seen = false;
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            if (SuspendThread(t) != (DWORD)-1) {
                seen = GetThreadContext(t, &c) != 0;
                ResumeThread(t);
            }
            DWORD code = 0;
            if (seen ? c.Rip >= from && c.Rip < to : !GetExitCodeThread(t, &code) || code == STILL_ACTIVE)
                still.push_back(id);
        });
        if (!listed)
            return false;
        if (still.empty())
            return true;
        left.swap(still);
        Sleep(1);
    }
    return false;
}

bool HooksWork()
{
    // A crash inside the test leaves the marker behind; the next launch then keeps to breakpoints.
    const std::wstring marker = HomeDir() + L"\\hooks-selftest.marker";
    if (GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES) {
        Log("memory: an earlier entry hook self-test did not finish; delete %s to try again", ToUtf8(marker).c_str());
        return false;
    }
    HANDLE f = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
    double perHit = 0;
    const char* failure = "no exception handler";
    bool ok = false;
    if (EnsureVeh()) {
        PutVehFirst(g_vehFirstSelfTest);
        ok = roothook::SelfTest(&ThreadsClear, &perHit, &failure);
    }
    DeleteFileW(marker.c_str());
    if (ok)
        Log("memory: entry hook self-test passed: %.3f us per hit", perHit);
    else
        Log("memory: entry hook self-test failed: %s", failure ? failure : "?");
    return ok;
}

// A crash inside the self-test leaves the marker behind; the next launch then keeps entry traps off.
bool SelfTestPasses(bool ignoreMarker, std::string& why)
{
    const std::wstring marker = HomeDir() + L"\\roots-selftest.marker";
    if (!ignoreMarker && GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES) {
        Log("memory: an earlier entry trap self-test did not finish; delete %s to try again", ToUtf8(marker).c_str());
        why = "earlier self-test did not finish";
        return false;
    }
    HANDLE f = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wrote = 0;
        WriteFile(f, "1", 1, &wrote, nullptr);
        FlushFileBuffers(f);
        CloseHandle(f);
    }
    if (TestEnv(L"CHAOSGATE_TEST_SELFTEST") == L"crash")
        TerminateProcess(GetCurrentProcess(), 0xC6);
    if (!EnsureVeh()) {
        DeleteFileW(marker.c_str());
        why = "no exception handler";
        return false;
    }
    PutVehFirst(g_vehFirstSelfTest);
    double perHit = 0, untrapped = 0;
    const char* failure = nullptr;
    const bool ok = roottrap::SelfTest(&perHit, &untrapped, &failure);
    DeleteFileW(marker.c_str());
    if (ok)
        Log("memory: entry trap self-test passed: %.2f us per hit, untrapped call %.3f us", perHit, untrapped);
    else
        Log("memory: entry trap self-test failed: %s", failure ? failure : "?");
    if (!ok)
        why = std::string("self-test failed: ") + (failure ? failure : "?");
    return ok;
}

struct DrProbe {
    HANDLE ready = nullptr, go = nullptr;
    std::atomic<bool> ran{false};
    bool stall = false;
};
DrProbe g_drProbe;

DWORD WINAPI DrProbeThread(void* p)
{
    auto* d = (DrProbe*)p;
    // Debug registers set before a new thread finishes its start-up are lost; the probe waits for this.
    SetEvent(d->ready);
    WaitForSingleObject(d->go, 10000);
    if (d->stall)
        Sleep(4000);
    CgDrProbe();
    d->ran.store(true, std::memory_order_release);
    return 0;
}

// Sets DR0 on the overlay's helper thread and lets it call CgDrProbe. Never touches g_slots.
uint8_t ProbeDebugRegisters(std::string& why)
{
    if (!EnsureVeh()) {
        why = "no exception handler";
        return kModeUnavailable;
    }
    const std::wstring dr = TestEnv(L"CHAOSGATE_TEST_DR");
#ifdef CG_TEST
    g_testProbeDr6Clear.store(dr == L"dr6clear", std::memory_order_relaxed);
#endif
    g_drProbe.stall = TestEnv(L"CHAOSGATE_TEST_PROBE") == L"stall";
    g_drProbe.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_drProbe.go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE t = g_drProbe.go && g_drProbe.ready ? CreateThread(nullptr, 64 * 1024, &DrProbeThread, &g_drProbe, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)
                            : nullptr;
    if (!t) {
        Log("memory: root probe thread not started (error %lu)", GetLastError());
        why = "probe not started";
        return kModeBreakpoints;
    }
    NameThread(t, L"chaosgate roots probe");
    HANDLE started[2] = {g_drProbe.ready, t};
    const bool ready = WaitForMultipleObjects(2, started, FALSE, 2500) == WAIT_OBJECT_0;
    bool set = true, readBack = true, suspended = false;
    if (ready && SuspendThread(t) != (DWORD)-1) {
        suspended = true;
        if (dr != L"noop") {
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            set = dr != L"fail" && GetThreadContext(t, &c);
            if (set) {
                c.Dr0 = (uint64_t)&CgDrProbe;
                c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1; // L0, execute, one byte
                c.Dr6 = 0;
#ifdef CG_TEST
                g_testSetContexts.fetch_add(1, std::memory_order_relaxed);
#endif
                set = SetThreadContext(t, &c) != 0;
            }
            if (set) {
                CONTEXT r{};
                r.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                readBack = GetThreadContext(t, &r) && r.Dr0 == (uint64_t)&CgDrProbe && (r.Dr7 & 1);
            }
        }
        ResumeThread(t);
    }
    SetEvent(g_drProbe.go);
    uint8_t mode = kModeBreakpoints;
    if (!suspended) {
        Log("memory: the root probe thread did not start in time; keeping hardware breakpoints");
        why = "probe did not run";
    } else if (!set) {
        why = "SetThreadContext failed";
        mode = kModeTrap;
    } else if (!readBack) {
        why = "debug registers did not read back";
        mode = kModeTrap;
    } else {
        WaitForSingleObject(t, 500);
        if (!g_drProbe.ran.load(std::memory_order_acquire)) {
            Log("memory: the root probe thread did not run within 0.5 s; waiting 2 s more");
            WaitForSingleObject(t, 2000);
        }
        if (!g_drProbe.ran.load(std::memory_order_acquire)) {
            Log("memory: the root probe thread did not run; keeping hardware breakpoints");
            why = "probe did not run";
        } else if (g_drProbeHit.load(std::memory_order_relaxed)) {
            why = "probe hit";
            if (g_drProbeDr6Clear.load(std::memory_order_relaxed) && !g_wineHost.load(std::memory_order_relaxed)) {
                g_wineHost.store(true, std::memory_order_relaxed);
                why += " with Dr6 clear, taken as Wine";
            }
        } else {
            why = "probe ran without a hit";
            mode = kModeTrap;
        }
    }
    CloseHandle(t);
    return mode;
}

void DecideMode()
{
    const uint16_t machine = HostMachine();
    const std::string sysname = HostSysname();
    const std::wstring env = Env(L"CHAOSGATE_ROOTS");
    if (IsDebuggerPresent())
        Log("memory: debugger attached, probe and entry traps may be caught by it");
    std::string why;
    uint8_t mode;
    bool trap = false, ignoreMarker = false;
    if (env == L"off") {
        mode = kModeUnavailable;
        why = "CHAOSGATE_ROOTS=off";
    } else if (env == L"breakpoints") {
        g_modeForced.store(true, std::memory_order_relaxed);
        mode = kModeBreakpoints;
        why = "CHAOSGATE_ROOTS=breakpoints";
    } else if (env == L"trap") {
        trap = ignoreMarker = true;
        why = "CHAOSGATE_ROOTS=trap";
    } else {
        if (!env.empty() && env != L"auto")
            Log("memory: CHAOSGATE_ROOTS=%s is not auto, breakpoints, trap or off; using auto", ToUtf8(env).c_str());
        if (machine && machine != IMAGE_FILE_MACHINE_AMD64) {
            trap = true;
            why = "host is not x64";
        } else if (sysname == "Darwin") {
            trap = true;
            why = "macOS host";
        } else {
            mode = ProbeDebugRegisters(why);
            trap = mode == kModeTrap;
        }
    }
    if (trap) {
        std::string failed;
        mode = SelfTestPasses(ignoreMarker, failed) ? kModeTrap : kModeUnavailable;
        if (!failed.empty())
            why += "; " + failed;
    }
    if (mode == kModeBreakpoints && !g_modeForced.load(std::memory_order_relaxed))
        g_hooks.store(HooksWork(), std::memory_order_relaxed);
    Log("memory: roots by %s%s (%s, host 0x%04X, sysname %s)", g_hooks.load(std::memory_order_relaxed) ? "entry hooks, else " : "", ModeName(mode), why.c_str(), (unsigned)machine,
        sysname.empty() ? "-" : sysname.c_str());
    g_mode.store(mode, std::memory_order_release);
}

DWORD WINAPI ModeThread(void*)
{
    DecideMode();
    return 0;
}

// Debug registers were set on none of the threads tried: entry traps from here on, after the self-test.
DWORD WINAPI LateSwitchThread(void*)
{
    std::string why;
    const uint8_t mode = SelfTestPasses(false, why) ? kModeTrap : kModeUnavailable;
    Log("memory: roots by %s (debug registers were set on no thread%s%s)", ModeName(mode), why.empty() ? "" : "; ", why.c_str());
    g_mode.store(mode, std::memory_order_release);
    return 0;
}

uint32_t ArmBreakpoint(int32_t slot, uint64_t address)
{
    SlotState& s = g_slots[slot];
    if (const InImage in = InAnyImage(address); in != InImage::Yes)
        return in == InImage::No ? kOutsideImage : kArmPending;
    if (!EnsureVeh())
        return kArmUnavailable;
    s.hits.store(0, std::memory_order_relaxed);
    s.rcx.store(0, std::memory_order_relaxed);
    s.rdx.store(0, std::memory_order_relaxed);
    s.r8.store(0, std::memory_order_relaxed);
    s.r9.store(0, std::memory_order_relaxed);
    s.rsp.store(0, std::memory_order_relaxed);
    Applied applied;
    uint32_t result = kArmed;
    bool switchNow = false, drWrapped = false;
    {
        // Same lock as Disarm and Maintain: each rewrites whole debug-register sets.
        std::lock_guard<std::mutex> l(g_threadMutex);
        // Only threads actually set count as armed; Maintain covers the rest.
        std::vector<uint32_t> done;
        s.drAddress.store(address, std::memory_order_relaxed);
        drWrapped = RememberDrAddress(address);
        applied = ApplyToThreads(slot, address, &done);
        if (!applied.snapshot || (applied.attempts > 0 && applied.touched == 0)) {
            ApplySelf(slot, 0);
            result = kArmPending;
            if (applied.snapshot) {
                bool live = false;
                for (uint32_t i = 0; i < kSlotCount; i++)
                    live = live || (i != (uint32_t)slot && g_slots[i].address.load(std::memory_order_relaxed) != 0);
                uint8_t expected = kModeBreakpoints;
                if (g_modeForced.load(std::memory_order_relaxed))
                    result = kNoThreadArmed;
                else if (!live)
                    switchNow = g_mode.compare_exchange_strong(expected, kModePending, std::memory_order_acq_rel);
            }
        } else {
            s.address.store(address, std::memory_order_release);
            g_armedThreads.insert(done.begin(), done.end());
            g_armedThreads.insert(GetCurrentThreadId());
        }
    }
    if (drWrapped)
        Log("memory: more than %u debug-register addresses used; the oldest no longer match Dr6-clear hits", kDrEver);
    if (result != kArmed) {
        if (!applied.snapshot)
            Log("memory: root slot %d not armed: thread snapshot failed", slot);
        else
            Log("memory: root slot %d not armed: debug registers were set on none of %d thread(s)", slot, applied.attempts);
        if (switchNow) {
            HANDLE h = CreateThread(nullptr, 64 * 1024, &LateSwitchThread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
            if (h) {
                NameThread(h, L"chaosgate roots");
                CloseHandle(h);
            } else {
                g_mode.store(kModeUnavailable, std::memory_order_release);
                Log("memory: roots by unavailable (no thread for the entry trap self-test, error %lu)", GetLastError());
            }
        }
        return result;
    }
    Log("memory: root slot %d armed at 0x%llX", slot, (unsigned long long)address);
    // Threads started during the pass above were queued while the slot was still the sentinel.
    g_fullPass.store(true, std::memory_order_release);
    StartWorker();
    WakeWorker();
    return kArmed;
}

uint32_t ArmTrap(int32_t slot, uint64_t address)
{
    SlotState& s = g_slots[slot];
    uint64_t base = 0, size = 0;
    if (!ClientImage(&base, &size) || address < base || address - base >= size)
        return kOutsideImage;
    if (!roottrap::FunctionStart(base, address))
        return kNotPatchable;
    if (!EnsureVeh())
        return kArmUnavailable;
    PutVehFirst(g_vehFirstClient);
    uint32_t reason = kNotPatchable;
    const int site = roottrap::Arm(address, false, &reason);
    if (site < 0)
        return reason;
    s.site.store(site, std::memory_order_relaxed);
    s.hitsBase.store(roottrap::Hits(site), std::memory_order_relaxed);
    s.firstHitLogged.store(false, std::memory_order_relaxed);
    s.address.store(address, std::memory_order_release);
    Log("memory: root slot %d trapped at 0x%llX", slot, (unsigned long long)address);
    return kArmed;
}

uint32_t ArmHook(int32_t slot, uint64_t address)
{
    SlotState& s = g_slots[slot];
    uint64_t base = 0, size = 0;
    if (!ClientImage(&base, &size) || address < base || address - base >= size)
        return kOutsideImage;
    PutVehFirst(g_vehFirstClient);
    uint32_t reason = kNotPatchable;
    const int64_t t0 = perf::Now();
    const int site = roothook::Arm(address, &ThreadsClear, &reason);
    if (site < 0)
        return reason;
    s.site.store(site, std::memory_order_relaxed);
    s.hitsBase.store(roothook::Hits(site), std::memory_order_relaxed);
    s.address.store(address, std::memory_order_release);
    Log("memory: root slot %d hooked at 0x%llX in %lld us", slot, (unsigned long long)address, (long long)perf::Since(t0));
    return kArmed;
}

uint32_t ArmAs(int32_t slot, uint64_t address, uint8_t kind)
{
    if (slot < 0 || slot >= (int)(kind == kKindBreakpoint ? kSlotCount : kSlotTotal))
        return kSlotBusy;
    if (!address)
        return kOutsideImage;
    SlotState& s = g_slots[slot];
    uint64_t expected = 0;
    if (!s.address.compare_exchange_strong(expected, (uint64_t)1)) // 1 = arming, blocks a second owner
        return kSlotBusy;
    s.kind.store(kind, std::memory_order_relaxed);
    const uint32_t r = kind == kKindTrap ? ArmTrap(slot, address) : kind == kKindHook ? ArmHook(slot, address) : ArmBreakpoint(slot, address);
    if (r != kArmed)
        s.address.store(0, std::memory_order_release);
    return r;
}

} // namespace

void StartRootMode()
{
    std::call_once(g_modeOnce, [] {
        HANDLE h = CreateThread(nullptr, 64 * 1024, &ModeThread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!h) {
            g_mode.store(kModeBreakpoints, std::memory_order_release);
            Log("memory: roots by breakpoints (no thread for the mode decision, error %lu)", GetLastError());
            return;
        }
        NameThread(h, L"chaosgate roots");
        CloseHandle(h);
    });
}

uint8_t RootMode()
{
    StartRootMode();
    return g_mode.load(std::memory_order_acquire);
}

uint8_t ArmEx(int32_t slot, uint64_t address, uint32_t* reason)
{
    uint32_t r;
    switch (slot < (int32_t)kSlotCount ? RootMode() : 0xFF) {
        case 0xFF: r = kSlotBusy; break;
        case kModeBreakpoints: r = ArmAs(slot, address, kKindBreakpoint); break;
        case kModeTrap: r = ArmAs(slot, address, kKindTrap); break;
        case kModeUnavailable: r = kArmUnavailable; break;
        default: r = kArmPending; break;
    }
    if (reason)
        *reason = r;
    return r == kArmed ? 1 : 0;
}

uint8_t Arm(int32_t slot, uint64_t address) { return ArmEx(slot, address, nullptr); }

uint8_t ArmAny(int32_t preferred, uint64_t address, int32_t* slot, uint32_t* reason)
{
    const uint8_t mode = RootMode();
    uint32_t r = kSlotBusy;
    int32_t got = -1;
    const uint8_t kind = mode == kModeTrap ? kKindTrap : mode == kModeBreakpoints && g_hooks.load(std::memory_order_relaxed) ? kKindHook : 0;
    for (int32_t i = kSlotCount; kind && r == kSlotBusy && i < (int32_t)kSlotTotal; i++)
        if (!g_slots[i].address.load(std::memory_order_relaxed) && (r = ArmAs(i, address, kind)) == kArmed)
            got = i;
    if (got < 0 && kind != kKindTrap) {
        const int32_t first = preferred >= 0 && preferred < (int32_t)kSlotCount ? preferred : 0;
        r = kSlotBusy;
        for (int32_t i = 0; r == kSlotBusy && i < (int32_t)kSlotCount; i++)
            if (ArmEx((first + i) % (int32_t)kSlotCount, address, &r))
                got = (first + i) % (int32_t)kSlotCount;
    }
    if (slot)
        *slot = got;
    if (reason)
        *reason = r;
    return got >= 0 ? 1 : 0;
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

uint64_t ResolveNear(const char* id, const char* pattern, uint32_t rva)
{
    Pattern pat;
    if (!LoadModuleFacts() || !ParsePattern(pattern, pat))
        return 0;
    const uint64_t at = VerifyAt(pat, rva);
    return at || !id ? at : Resolve(id, pattern);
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
        const uint64_t regionEnd = ReadableEnd(src, len - done);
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
    if (done && roottrap::AnyPublished())
        roottrap::Substitute(addr, (uint8_t*)out, done);
    if (done && roothook::AnyPublished())
        roothook::Substitute(addr, (uint8_t*)out, done);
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

void Disarm(int32_t slot)
{
    if (slot < 0 || slot >= (int)kSlotTotal)
        return;
    SlotState& s = g_slots[slot];
    if (!s.address.load(std::memory_order_acquire))
        return;
    if (const uint8_t kind = s.kind.load(std::memory_order_relaxed); kind != kKindBreakpoint) {
        const uint64_t was = s.address.exchange(0, std::memory_order_acq_rel);
        if (was > 1) {
            const int site = s.site.load(std::memory_order_relaxed);
            const uint64_t all = kind == kKindHook ? roothook::Hits(site) : roottrap::Hits(site);
            const uint64_t hits = all - s.hitsBase.load(std::memory_order_relaxed);
            kind == kKindHook ? roothook::Disarm(site) : roottrap::Disarm(site);
            Log("memory: root slot %d disarmed (hits %llu)", slot, (unsigned long long)hits);
        }
        return;
    }
    // Held across the clear so Maintain cannot re-arm this slot afterwards. The slot is freed under the lock too: an arm
    // that takes it over waits until its registers are cleared.
    {
        std::lock_guard<std::mutex> l(g_threadMutex);
        if (!s.address.exchange(0, std::memory_order_acq_rel))
            return;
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
        any = any || (g_slots[i].address.load(std::memory_order_relaxed) != 0 &&
                      g_slots[i].kind.load(std::memory_order_relaxed) == kKindBreakpoint);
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

uint8_t TestArmAs(int32_t slot, uint64_t address, bool trap, uint32_t* reason)
{
    const uint32_t r = ArmAs(slot, address, trap ? kKindTrap : kKindBreakpoint);
    if (reason)
        *reason = r;
    return r == kArmed;
}

void TestAnchorFirst(bool on) { g_testAnchorFirst.store(on); }

uint64_t TestSetContexts() { return g_testSetContexts.load(); }

long TestHandler(void* exceptionPointers) { return RootHandler((PEXCEPTION_POINTERS)exceptionPointers); }

void TestFailModuleSnapshots(uint32_t n) { g_testSnapshotFails.store(n); }

bool TestWineHost() { return g_wineHost.load(); }

void TestForceWine(bool on) { g_wineHost.store(on); }

uint32_t TestModuleSnapshots() { return g_testSnapshots.load(); }

void* TestVehHandle() { return g_vehHandle.load(); }

bool TestWaitMode(uint32_t ms)
{
    StartRootMode();
    for (uint32_t waited = 0; g_mode.load(std::memory_order_acquire) == kModePending; waited += 5) {
        if (waited >= ms)
            return false;
        Sleep(5);
    }
    return true;
}
#endif

void Maintain()
{
    if (!g_workerUp.load(std::memory_order_relaxed))
        MaintainNow();
}

uint8_t Latest(int32_t slot, uint64_t* outArgs, uint64_t* outHits)
{
    if (slot < 0 || slot >= (int)kSlotTotal)
        return 0;
    SlotState& s = g_slots[slot];
    if (const uint8_t kind = s.kind.load(std::memory_order_relaxed); kind != kKindBreakpoint) {
        // Site hits count from this slot's arm; no hit yet reads as zero arguments, as a fresh breakpoint slot does.
        const uint64_t armed = s.address.load(std::memory_order_acquire);
        uint64_t hits = 0, args[5] = {};
        if (armed > 1) {
            const int site = s.site.load(std::memory_order_relaxed);
            hits = (kind == kKindHook ? roothook::Hits(site) : roottrap::Hits(site)) - s.hitsBase.load(std::memory_order_relaxed);
            if (hits) {
                kind == kKindHook ? roothook::Args(site, args) : roottrap::Args(site, args);
                if (kind == kKindTrap && !s.firstHitLogged.exchange(true, std::memory_order_relaxed))
                    Log("memory: root slot %d first trap hit", slot);
            }
        }
        if (outArgs)
            memcpy(outArgs, args, sizeof(args));
        if (outHits)
            *outHits = hits;
        return armed > 1 ? 1 : 0;
    }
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
