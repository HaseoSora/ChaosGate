#include "roottrap.h"

#include <atomic>
#include <cstring>
#include <mutex>

#include "codewrite.h"
#include "log.h"
#include "safemem.h"

// Self-test target with a .pdata entry, so it passes the same function-start rule as a client site.
extern "C" uint64_t CgTrapProbe(uint64_t a, uint64_t b);
asm(R"(
    .text
    .globl CgTrapProbe
    .def CgTrapProbe; .scl 2; .type 32; .endef
    .balign 16
CgTrapProbe:
    .seh_proc CgTrapProbe
    pushq %rbp
    .seh_pushreg %rbp
    .seh_endprologue
    leaq (%rcx,%rdx), %rax
    popq %rbp
    ret
    .seh_endproc
)");

namespace cg::roottrap {
namespace {

struct Site {
    std::atomic<uint64_t> at{0}; // published last, release; never changes afterwards
    uint64_t tramp = 0;
    uint8_t len = 0, orig = 0, second = 0; // second: displaced byte 2 of a 41 5x entry
    uint32_t refs = 0; // g_trapMutex
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> rcx{0}, rdx{0}, r8{0}, r9{0}, rsp{0};
};
constexpr uint32_t kSites = kClientSites + 1;
Site g_sites[kSites];
std::atomic<uint32_t> g_published{0};
std::mutex g_trapMutex;
uint8_t* g_region = nullptr;
constexpr uint32_t kPage = 0x1000;
std::atomic<bool> g_fullLogged{false};

uint8_t PushLength(const uint8_t* b)
{
    if (b[0] >= 0x50 && b[0] <= 0x57)
        return 1;
    if (b[0] == 0x41 && b[1] >= 0x50 && b[1] <= 0x57)
        return 2;
    return 0;
}

// Displaced push, then jmp [rip+0] with the absolute return address. Committed, written, then executable; never
// written again.
uint64_t BuildTrampoline(uint32_t index, const uint8_t* push, uint8_t len, uint64_t resume)
{
    if (!g_region) {
        g_region = (uint8_t*)VirtualAlloc(nullptr, kSites * kPage, MEM_RESERVE, PAGE_NOACCESS);
        if (!g_region)
            return 0;
    }
    uint8_t* page = (uint8_t*)VirtualAlloc(g_region + index * kPage, kPage, MEM_COMMIT, PAGE_READWRITE);
    if (!page)
        return 0;
    uint8_t code[16] = {};
    memcpy(code, push, len);
    static const uint8_t jmp[6] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(code + len, jmp, sizeof(jmp));
    memcpy(code + len + 6, &resume, 8);
    memcpy(page, code, sizeof(code));
    DWORD old = 0;
    if (!VirtualProtect(page, kPage, PAGE_EXECUTE_READ, &old))
        return 0;
    FlushInstructionCache(GetCurrentProcess(), page, kPage);
    return (uint64_t)page;
}

using ProbeFn = uint64_t (*)(uint64_t, uint64_t);
ProbeFn volatile g_probeFn = &CgTrapProbe;

// No C++ objects here: __try needs a frame without unwinding.
bool CallGuarded(uint64_t a, uint64_t b, uint64_t* out)
{
    __try
    {
        *out = g_probeFn(a, b);
        return true;
    }
    // Any exception from the probe means the trap does not work here, whatever code the host reports.
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

} // namespace

bool FunctionStart(uint64_t moduleBase, uint64_t address)
{
    if (!moduleBase || address <= moduleBase)
        return false;
    auto* dos = (const IMAGE_DOS_HEADER*)moduleBase;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    auto* nt = (const IMAGE_NT_HEADERS*)(moduleBase + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION)
        return false;
    const uint64_t rva = address - moduleBase;
    if (rva >= nt->OptionalHeader.SizeOfImage)
        return false;
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!dir.VirtualAddress || dir.Size < sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) ||
        (uint64_t)dir.VirtualAddress + dir.Size > nt->OptionalHeader.SizeOfImage)
        return false;
    // Sorted by BeginAddress, as RtlLookupFunctionEntry requires.
    auto* fn = (const IMAGE_RUNTIME_FUNCTION_ENTRY*)(moduleBase + dir.VirtualAddress);
    size_t lo = 0, hi = dir.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (fn[mid].BeginAddress < rva)
            lo = mid + 1;
        else if (fn[mid].BeginAddress > rva)
            hi = mid;
        else
            return true;
    }
    return false;
}

int Arm(uint64_t address, bool selfTest, uint32_t* reason)
{
    *reason = kNotPatchable;
    if (!address)
        return -1;
    if (codewrite::Patched(address)) {
        *reason = kCodePatched;
        return -1;
    }
    int index = -1;
    bool full = false;
    uint8_t written = codewrite::kDone;
    {
        std::lock_guard<std::mutex> l(g_trapMutex);
        // Read under the lock: a disarm of the same site restores the byte under it.
        uint8_t now[2] = {};
        if (!safemem::Copy(now, (const void*)address, 2))
            return -1;
        const uint32_t first = selfTest ? kClientSites : 0, last = selfTest ? kSites : kClientSites;
        for (uint32_t i = first; i < last && index < 0; i++)
            if (g_sites[i].at.load(std::memory_order_relaxed) == address)
                index = (int)i;
        if (index < 0) {
            const uint8_t len = PushLength(now);
            if (!len)
                return -1;
            for (uint32_t i = first; i < last && index < 0; i++)
                if (!g_sites[i].at.load(std::memory_order_relaxed))
                    index = (int)i;
            if (index < 0) {
                full = true;
            } else {
                // The trampoline keeps these bytes for good, so a live patch on either of them refuses the site.
                uint8_t clean[2] = {};
                const uint8_t read = codewrite::ReadUnpatched(address, len, clean);
                if (read == codewrite::kRefused)
                    *reason = kCodePatched;
                if (read != codewrite::kDone || memcmp(clean, now, len) != 0)
                    return -1;
                Site& s = g_sites[index];
                s.tramp = BuildTrampoline((uint32_t)index, clean, len, address + len);
                if (!s.tramp)
                    return -1;
                s.len = len;
                s.orig = clean[0];
                s.second = clean[1];
                s.at.store(address, std::memory_order_release);
                g_published.fetch_add(1, std::memory_order_release);
            }
        }
        if (index >= 0) {
            Site& s = g_sites[index];
            if (s.refs == 0) {
                // Different bytes mean someone else changed the entry since the site was published.
                uint8_t clean[2] = {};
                const uint8_t read = codewrite::ReadUnpatched(address, s.len, clean);
                if (read == codewrite::kRefused)
                    *reason = kCodePatched;
                if (read != codewrite::kDone || clean[0] != s.orig || (s.len == 2 && clean[1] != s.second))
                    return -1;
                written = codewrite::TrapByte(address, s.len, s.orig, 0xCC, true);
                if (written != codewrite::kDone) {
                    if (written == codewrite::kRefused)
                        *reason = kCodePatched;
                    index = -1;
                }
            }
            if (index >= 0)
                s.refs++;
        }
    }
    if (full && !g_fullLogged.exchange(true))
        Log("memory: all %u entry trap sites are in use; 0x%llX refused", kClientSites, (unsigned long long)address);
    if (written == codewrite::kMismatch || written == codewrite::kProtectFailed)
        Log("memory: entry trap at 0x%llX not written (%s)", (unsigned long long)address,
            written == codewrite::kMismatch ? "byte changed by someone else" : "VirtualProtect failed");
    if (index >= 0)
        *reason = kOk;
    return index;
}

void Disarm(int site)
{
    if (site < 0 || site >= (int)kSites)
        return;
    Site& s = g_sites[site];
    uint8_t r = codewrite::kDone;
    {
        std::lock_guard<std::mutex> l(g_trapMutex);
        if (!s.refs || --s.refs)
            return;
        r = codewrite::TrapByte(s.at.load(std::memory_order_relaxed), s.len, 0xCC, s.orig, false);
    }
    if (r == codewrite::kMismatch)
        Log("memory: entry trap at 0x%llX: byte changed by someone else, left alone", (unsigned long long)s.at.load());
    else if (r != codewrite::kDone)
        Log("memory: entry trap at 0x%llX: not restored (VirtualProtect failed)", (unsigned long long)s.at.load());
}

uint64_t Hits(int site) { return site >= 0 && site < (int)kSites ? g_sites[site].hits.load(std::memory_order_acquire) : 0; }

void Args(int site, uint64_t out[5])
{
    const Site& s = g_sites[site];
    out[0] = s.rcx.load(std::memory_order_relaxed);
    out[1] = s.rdx.load(std::memory_order_relaxed);
    out[2] = s.r8.load(std::memory_order_relaxed);
    out[3] = s.r9.load(std::memory_order_relaxed);
    out[4] = s.rsp.load(std::memory_order_relaxed);
}

uint64_t Address(int site) { return site >= 0 && site < (int)kSites ? g_sites[site].at.load(std::memory_order_relaxed) : 0; }

bool Handle(CONTEXT& c, uint64_t ex)
{
    if (!g_published.load(std::memory_order_acquire))
        return false;
    // Windows reports the int3 itself; a host that reports the next byte is accepted too.
    for (Site& s : g_sites) {
        const uint64_t at = s.at.load(std::memory_order_acquire);
        if (!at || (ex != at && ex != at + 1) || (c.Rip != at && c.Rip != at + 1))
            continue;
        s.rcx.store(c.Rcx, std::memory_order_relaxed);
        s.rdx.store(c.Rdx, std::memory_order_relaxed);
        s.r8.store(c.R8, std::memory_order_relaxed);
        s.r9.store(c.R9, std::memory_order_relaxed);
        s.rsp.store(c.Rsp, std::memory_order_relaxed);
        s.hits.fetch_add(1, std::memory_order_release);
        c.Rip = s.tramp;
        return true;
    }
    return false;
}

bool AnyPublished() { return g_published.load(std::memory_order_acquire) != 0; }

uint8_t Original(uint64_t address, uint8_t current)
{
    if (current != 0xCC)
        return current;
    for (const Site& s : g_sites)
        if (s.at.load(std::memory_order_acquire) == address)
            return s.orig;
    return current;
}

void Substitute(uint64_t address, uint8_t* buf, uint32_t len)
{
    for (const Site& s : g_sites) {
        const uint64_t at = s.at.load(std::memory_order_acquire);
        if (at >= address && at - address < len && buf[at - address] == 0xCC)
            buf[at - address] = s.orig;
    }
}

uint32_t TrappedSites(uint64_t* out, uint32_t max)
{
    uint32_t n = 0;
    for (const Site& s : g_sites) {
        const uint64_t at = s.at.load(std::memory_order_acquire);
        if (at && n < max && *(const volatile uint8_t*)at == 0xCC)
            out[n++] = at;
    }
    return n;
}

bool SelfTest(double* usPerHit, double* usUntrapped, const char** failure)
{
    *usPerHit = *usUntrapped = 0;
    *failure = nullptr;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    constexpr int kCalls = 64;
    uint64_t out = 0;
    int64_t untrapped = 0, trapped = 0;
    for (int i = 0; i < kCalls; i++) {
        QueryPerformanceCounter(&t0);
        const bool ok = CallGuarded(0x1000 + i, 1, &out);
        QueryPerformanceCounter(&t1);
        untrapped += t1.QuadPart - t0.QuadPart;
        if (!ok) {
            *failure = "breakpoint in the untrapped probe";
            return false;
        }
    }
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)(void*)&CgTrapProbe, &self);
    if (!FunctionStart((uint64_t)self, (uint64_t)&CgTrapProbe)) {
        *failure = "the probe has no function entry";
        return false;
    }
    uint32_t reason = 0;
    const int site = Arm((uint64_t)&CgTrapProbe, true, &reason);
    if (site < 0) {
        *failure = "the probe could not be trapped";
        return false;
    }
    bool ok = true;
    const uint64_t base = Hits(site);
    uint64_t args[5];
    // Warm-up call, untimed.
    ok = CallGuarded(0x5150, 1, &out) && out == 0x5151 && Hits(site) == base + 1;
    for (int i = 0; ok && i < kCalls; i++) {
        const uint64_t rcx = 0x7000 + (uint64_t)i * 0x111;
        QueryPerformanceCounter(&t0);
        const bool called = CallGuarded(rcx, 2, &out);
        QueryPerformanceCounter(&t1);
        trapped += t1.QuadPart - t0.QuadPart;
        Args(site, args);
        ok = called && out == rcx + 2 && Hits(site) == base + 2 + (uint64_t)i && args[0] == rcx && args[1] == 2;
        if (!called)
            *failure = "a breakpoint escaped the handler";
    }
    Disarm(site);
    if (ok) {
        const uint64_t before = Hits(site);
        ok = CallGuarded(1, 1, &out) && Hits(site) == before;
        if (!ok)
            *failure = "the probe still traps after disarm";
    }
    if (!ok && !*failure)
        *failure = "a trapped call was not recorded";
    const double us = 1e6 / (double)f.QuadPart;
    *usUntrapped = untrapped * us / kCalls;
    *usPerHit = trapped * us / kCalls;
    return ok;
}

} // namespace cg::roottrap
