#include "texswap_core.h"
#include "texswap_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "log.h"
#include "perf.h"

namespace cg::texswap::core {

Config g_cfg;
std::atomic<int32_t> g_state{Off};

namespace {
std::once_flag g_cfgOnce;

// "WxH exact|mask hash xK", separated by ';'.
void ParsePromote(const wchar_t* text)
{
    std::wstring all(text);
    size_t pos = 0;
    while (pos <= all.size() && g_cfg.promote.size() < kMaxPromoteKeys) {
        size_t end = all.find(L';', pos);
        if (end == std::wstring::npos)
            end = all.size();
        std::wstring tok = all.substr(pos, end - pos);
        pos = end + 1;
        PromoteKey p{};
        wchar_t kind[8] = L"";
        unsigned long long hash = 0;
        if (swscanf(tok.c_str(), L" %ux%u %5[a-z] %16llx x%u", &p.key.width, &p.key.height, kind, &hash, &p.scale) != 5)
            continue;
        if (wcscmp(kind, L"exact") != 0 && wcscmp(kind, L"mask") != 0)
            continue;
        p.key.match = kind[0] == L'm' ? AlphaMask : Exact;
        p.key.hash = hash;
        if (!p.key.width || !p.key.height || p.scale < 1 || p.scale > kMaxScale || p.key.width * p.scale > kMaxSide ||
            p.key.height * p.scale > kMaxSide)
            continue;
        g_cfg.promote.push_back(p);
    }
}

bool ParseUploadMemory(const wchar_t* v, UploadMemory* out)
{
    if (!_wcsicmp(v, L"auto"))
        *out = UploadAuto;
    else if (!_wcsicmp(v, L"cached"))
        *out = UploadCached;
    else if (!_wcsicmp(v, L"off"))
        *out = UploadOff;
    else
        return false;
    return true;
}

void ReadConfig()
{
    std::wstring ini = HomeDir() + L"\\overlay.ini";
    // On unless enabled=0 is set by hand, so texture plugins work in the session they are installed.
    g_cfg.enabled = GetPrivateProfileIntW(L"texswap", L"enabled", 1, ini.c_str()) == 1;
    g_cfg.late = g_cfg.enabled && GetPrivateProfileIntW(L"texswap", L"late", 0, ini.c_str()) == 1;
    g_cfg.log = GetPrivateProfileIntW(L"texswap", L"log", 0, ini.c_str()) == 1;
    UINT dump = GetPrivateProfileIntW(L"texswap", L"dump", 0, ini.c_str());
    g_cfg.dump = g_cfg.log ? (dump > kMaxDumps ? kMaxDumps : dump) : 0;
    // Smallest side worth dumping; text pages are 128 wide and would use up the dump budget.
    g_cfg.dumpMin = GetPrivateProfileIntW(L"texswap", L"dump_min", 0, ini.c_str());
    wchar_t upload[16] = L"";
    GetPrivateProfileStringW(L"texswap", L"upload_memory", L"auto", upload, 16, ini.c_str());
    if (!ParseUploadMemory(upload, &g_cfg.uploadMemory))
        Log("texswap: upload_memory=%ls is not auto, cached or off; auto is used", upload);
    upload[0] = 0;
    const DWORD un = GetEnvironmentVariableW(L"CHAOSGATE_UPLOAD_MEMORY", upload, 16);
    if (un > 0 && un < 16 && ParseUploadMemory(upload, &g_cfg.uploadMemory))
        g_cfg.uploadFromEnv = true;
    if (g_cfg.enabled) {
        wchar_t promote[1024] = L"";
        // Same as PluginManager.DefaultKeys, for sessions before the framework first writes the key.
        GetPrivateProfileStringW(L"texswap", L"promote", L"256x256 exact 07a96b822b7f00c6 x1", promote, 1024, ini.c_str());
        try {
            ParsePromote(promote);
        } catch (...) {
            g_cfg.promote.clear();
        }
    }
#ifdef CG_TEST
    // Runs the flush path on coherent memory.
    wchar_t v[4] = L"";
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NONCOHERENT", v, 4);
    g_cfg.forceNonCoherent = v[0] == L'1';
    // Positive control for sync validation: drops the barrier between a text page's clear and its copies.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_HAZARD", v, 4);
    g_cfg.textHazard = v[0] == L'1';
    // One command slot, 8 MB rings, a 0.5 ms frame budget and a short idle time, so slot waits, ring growth, quick first
    // writes and the idle trim run offline.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_TIGHT", v, 4);
    g_cfg.tight = v[0] == L'1';
    // A fault in the DX12 upload hook with its locks taken: nothing may wait on them afterwards.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_FAULT", v, 4);
    g_cfg.fault = v[0] == L'1';
    // Staging that reads at uncached-BAR speed, and the GPU upscale of late pages turned off (the CPU-only path).
    wchar_t us[12] = L"";
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_SLOWREAD", us, 12);
    g_cfg.slowReadUs = (uint32_t)wcstoul(us, nullptr, 10);
    us[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_STREAMDELAY", us, 12);
    g_cfg.streamDelayMs = (uint32_t)wcstoul(us, nullptr, 10);
    us[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_STREAMCACHE", us, 12);
    g_cfg.streamCacheBytes = size_t(wcstoul(us, nullptr, 10)) << 10;
    // count:error, as 2:121.
    us[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_STREAMFAULT", us, 12);
    wchar_t* rest = nullptr;
    g_cfg.streamReadFaults = (uint32_t)wcstoul(us, &rest, 10);
    g_cfg.streamReadFaultError = rest && *rest == L':' ? (uint32_t)wcstoul(rest + 1, nullptr, 10) : 0;
    us[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_LOWMEMWAIT", us, 12);
    g_cfg.lowMemoryWaitMs = (uint32_t)wcstoul(us, nullptr, 10);
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NOGPU", v, 4);
    g_cfg.noGpuFirst = v[0] == L'1';
    // Control for the device-loss pass: the DX12 layer keeps its objects on a removed device.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_KEEPDEVICE", v, 4);
    g_cfg.keepDevice = v[0] == L'1';
    // GPU first writes of text pages lost to the game's submit, so their pages are read on the CPU instead.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_LOSEGPU", v, 4);
    g_cfg.loseGpu = v[0] == L'1';
    // Upload memory planning sees no host-cached type, as on drivers without one.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NOCACHED", v, 4);
    g_cfg.noCachedMemory = v[0] == L'1';
    // The remembered-pixels budget is used up from the start.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_LIVEFULL", v, 4);
    g_cfg.liveFull = v[0] == L'1';
    // HD copies of game pixels made on the CPU, as when the GPU copy is unavailable.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NOGPUCOPY", v, 4);
    g_cfg.noGpuCopy = v[0] == L'1';
    // Every app command pool counts as one on a queue family without graphics.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NOGFXPOOL", v, 4);
    g_cfg.noGraphicsPools = v[0] == L'1';
    // Every insert into the map of command buffers without graphics fails.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_CMDMAPFAIL", v, 4);
    g_cfg.cmdMapFail = v[0] == L'1';
    // The loader gives no vkSetDeviceLoaderData, so the layer cannot record its own command buffers.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NOLOADERDATA", v, 4);
    g_cfg.noLoaderData = v[0] == L'1';
#endif
}

} // namespace

void EnsureConfig() { std::call_once(g_cfgOnce, ReadConfig); }

std::mutex g_regLock;
std::atomic<bool> g_backendFailed{false};
std::atomic<bool> g_backendGuarded{false};

void Backoff(uint32_t i)
{
    if (i < 64) {
        YieldProcessor();
        return;
    }
    if (i < 256) {
        SwitchToThread();
        return;
    }
    // Sleep(1) lasts a whole timer tick (up to 15.6 ms); a high-resolution timer (Windows 10 1803+) wakes after 100 us.
    struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Timer()
        {
            if (h)
                CloseHandle(h);
        }
    };
    thread_local Timer timer;
    LARGE_INTEGER due;
    due.QuadPart = -1000;
    if (timer.h && SetWaitableTimer(timer.h, &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(timer.h, INFINITE);
    else
        Sleep(1);
}

bool LockRegistry(std::unique_lock<std::mutex>& lk)
{
    if (!g_backendGuarded.load(std::memory_order_acquire)) {
        lk.lock();
        return true;
    }
    for (uint32_t i = 0; !lk.try_lock(); ++i) {
        if (g_backendFailed.load(std::memory_order_relaxed))
            return false;
        Backoff(i);
    }
    return true;
}
std::vector<std::unique_ptr<Entry>> g_entries;
std::atomic<uint32_t> g_regCount{0};
std::atomic<uint64_t> g_regGen{0};
std::atomic<size_t> g_liveBytes{0};
std::unordered_map<uint64_t, std::pair<size_t, uint64_t>> g_prefixes;

std::mutex g_logLock;
std::atomic<bool> g_logFull{false};
uint32_t g_dumps = 0;
std::atomic<int> g_swapLogs{0};
std::atomic<uint64_t> g_uploads{0}, g_replaced{0};
std::atomic<uint64_t> g_promoted{0}, g_hdFreed{0}, g_liveWrites{0};

std::mutex g_textLock;
std::atomic<bool> g_textActive{false};
std::atomic<uint64_t> g_textGen{0}, g_textLook{0};
TextCounters g_tc;

namespace {
uint32_t g_nextId = 1;
size_t g_regBytes = 0;
std::atomic<bool> g_refusalLogged{false};
std::unordered_map<uint64_t, uint32_t> g_seen;
std::unordered_map<uint32_t, uint32_t> g_perWidth;
int g_logLines = 0;
std::shared_ptr<const TextCfg> g_textCfg;
std::atomic<bool> g_textRefusalLogged{false};
std::atomic<uint64_t> g_textLogNext{0};
constexpr int kTextCounters = 16;
uint64_t g_textLogged[kTextCounters]{};
uint64_t g_textLoggedAllocs[3]{};
thread_local std::vector<uint32_t> t_sum;
} // namespace

std::shared_ptr<const TextCfg> TextSnapshot()
{
    std::lock_guard<std::mutex> lk(g_textLock);
    return g_textCfg;
}

uint64_t Fnv(uint64_t h, const void* data, size_t n)
{
    auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * kFnvPrime;
    return h;
}

// Counts sightings of a key; returns the count when this one may be logged (within maxRepeats and the line budget), else 0.
// width != 0 caps distinct contents per width: the client uploads every text string as its own 128-wide texture.
uint32_t Sighting(uint64_t key, uint32_t maxRepeats, uint32_t width)
{
    std::lock_guard<std::mutex> lk(g_logLock);
    if (g_logLines > kMaxLogLines)
        return 0;
    auto it = g_seen.find(key);
    if (it == g_seen.end()) {
        try {
            it = g_seen.emplace(key, 0).first;
        } catch (...) {
            return 0;
        }
    }
    uint32_t& n = it->second;
    if (n == 0 && width) {
        auto wi = g_perWidth.find(width);
        if (wi == g_perWidth.end()) {
            try {
                wi = g_perWidth.emplace(width, 0).first;
            } catch (...) {
                return 0;
            }
        }
        uint32_t& distinct = wi->second;
        if (distinct == kDistinctPerWidth && g_logLines < kMaxLogLines) {
            g_logLines++;
            Log("texswap: more than %u distinct uploads %u texels wide; the rest of that width is not logged",
                kDistinctPerWidth, width);
        }
        if (distinct++ >= kDistinctPerWidth) {
            n = UINT32_MAX / 2;
            return 0;
        }
    }
    if (++n > maxRepeats)
        return 0;
    if (g_logLines++ < kMaxLogLines)
        return n;
    g_logFull = true;
    Log("texswap: log limit (%d lines) reached; later uploads are not logged", kMaxLogLines);
    return 0;
}

bool FirstSighting(uint64_t key) { return Sighting(key, 1) != 0; }

// Whether a new content of this width could still be logged; checked before any copy or hash.
bool WidthOpen(uint32_t width)
{
    std::lock_guard<std::mutex> lk(g_logLock);
    if (g_logLines >= kMaxLogLines)
        return false;
    auto it = g_perWidth.find(width);
    return it == g_perWidth.end() || it->second < kDistinctPerWidth;
}

uint64_t MaskHash(const uint8_t* p, size_t n)
{
    uint64_t m = kFnvOffset;
    for (size_t i = 3; i < n; i += 4)
        m = (m ^ (p[i] ? 1u : 0u)) * kFnvPrime;
    return m;
}

// *prefixState is the exact hash's state after the first `prefix` bytes.
void HashCopy(const uint8_t* p, size_t n, size_t prefix, bool alphaMask, uint64_t* exact, uint64_t* mask, uint64_t* prefixState)
{
    prefix = std::min(prefix, n);
    *prefixState = Fnv(kFnvOffset, p, prefix);
    *exact = Fnv(*prefixState, p + prefix, n - prefix);
    *mask = alphaMask ? MaskHash(p, n) : 0;
}

// Bytes of an upload hashed before the prefix filter decides; whole rows.
size_t PrefixBytes(size_t rowBytes, uint32_t h)
{
    const size_t rows = std::min<size_t>(h, std::max<size_t>(1, (4096 + rowBytes - 1) / rowBytes));
    return rows * rowBytes;
}

int64_t MicrosSince(const LARGE_INTEGER& t0)
{
    LARGE_INTEGER t1, f;
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    return (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart;
}

#ifdef CG_TEST
void SlowRead(size_t bytes, uint32_t src)
{
    if (!g_cfg.slowReadUs || (src & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
        return;
    const int64_t us = int64_t(uint64_t(g_cfg.slowReadUs) * bytes / 65536);
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    while (MicrosSince(t0) < us)
        YieldProcessor();
}
#endif

uint32_t BytesPerTexel(uint32_t f)
{
    if (f >= VK_FORMAT_R8_UNORM && f <= VK_FORMAT_R8_SRGB) return 1;
    if (f >= VK_FORMAT_R8G8_UNORM && f <= VK_FORMAT_R8G8_SRGB) return 2;
    if (f >= VK_FORMAT_R8G8B8A8_UNORM && f <= VK_FORMAT_A8B8G8R8_SRGB_PACK32) return 4;
    if (f >= VK_FORMAT_R16_UNORM && f <= VK_FORMAT_R16_SFLOAT) return 2;
    if (f >= VK_FORMAT_R16G16B16A16_UNORM && f <= VK_FORMAT_R16G16B16A16_SFLOAT) return 8;
    if (f >= VK_FORMAT_R32_UINT && f <= VK_FORMAT_R32_SFLOAT) return 4;
    if (f >= VK_FORMAT_R32G32B32A32_UINT && f <= VK_FORMAT_R32G32B32A32_SFLOAT) return 16;
    return 0;
}

bool IsRgba8(uint32_t f) { return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB; }
bool IsBgra8(uint32_t f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }

bool FormatAccepts(uint32_t keyFormat, uint32_t f)
{
    return keyFormat == 0 ? (IsRgba8(f) || IsBgra8(f)) : keyFormat == (uint32_t)f;
}

bool KeyMatches(const Key& k, uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask)
{
    return k.width == w && k.height == h && FormatAccepts(k.format, f) && k.hash == (k.match == AlphaMask ? mask : exact);
}

// Called with g_regLock held. The first enabled entry for this content, which is what the texture should show.
Entry* Desired(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask)
{
    for (auto& e : g_entries)
        if (e->enabled && KeyMatches(e->key, w, h, f, exact, mask))
            return e.get();
    return FindStreamArt(w, h, f, exact);
}

void LateKeys(std::vector<Key>* out)
{
    out->clear();
    for (auto& e : g_entries)
        if (e->enabled && !IsStream(*e))
            out->push_back(e->key);
}

void NoteLateFound(uint32_t w, uint32_t h, uint32_t f, const Entry& e, const void* image, long long us)
{
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: found %ux%u fmt=%u %s=%016llx uploaded before '%s' was registered (id %u, image=%p, read us=%lld); shows at "
            "the texture's size%s",
            w, h, f, e.key.match == AlphaMask ? "mask" : "exact", (unsigned long long)e.key.hash, e.name.c_str(), e.id, image, us,
            e.scale > 1 ? " until the next game start" : "");
}

uint32_t PromoteScale(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask)
{
    for (const PromoteKey& p : g_cfg.promote)
        if (KeyMatches(p.key, w, h, f, exact, mask))
            return p.scale;
    return 0;
}

// Log mode only, at most kMaxDumps files of at most 1 MB, written on the recording thread.
void Dump(const uint8_t* bytes, size_t n, uint32_t w, uint32_t h, uint32_t f, uint64_t exact)
{
    try {
        wchar_t name[96];
        swprintf(name, 96, L"\\%ux%u-fmt%d-%016llx.rgba", w, h, (int)f, (unsigned long long)exact);
        std::wstring dir = HomeDir() + L"\\texswap-dump";
        CreateDirectoryW(dir.c_str(), nullptr);
        if (FILE* fp = _wfopen((dir + name).c_str(), L"wb")) {
            fwrite(bytes, 1, n, fp);
            fclose(fp);
        }
    } catch (...) {
    }
}

void Skip(const char* why, uint32_t w, uint32_t h, uint32_t f, uint32_t regions)
{
    if (!g_cfg.log)
        return;
    uint64_t k = Fnv(kFnvOffset, why, strlen(why));
    k = Fnv(k, &w, 4);
    k = Fnv(k, &h, 4);
    k = Fnv(k, &f, 4);
    if (FirstSighting(k))
        Log("texswap: upload %ux%u fmt=%d regions=%u not inspected (%s)", w, h, (int)f, regions, why);
}

void CollectWants(uint32_t w, uint32_t h, uint32_t f, size_t prefixBytes, Wants* out)
{
    bool learned = false;
    if (StreamPackWants(w, h, f, &learned)) {
        out->exact = true;
        if (learned)
            out->streamPrefix = true;
        else
            out->prefixKnown = false;
    }
    auto note = [&](const Key& k) {
        if (k.width != w || k.height != h || !FormatAccepts(k.format, f))
            return;
        (k.match == AlphaMask ? out->mask : out->exact) = true;
        if (k.match == AlphaMask || !out->prefixKnown)
            return;
        auto it = g_prefixes.find(k.hash);
        if (it == g_prefixes.end() || it->second.first != prefixBytes || out->prefixCount == kMaxPrefixKeys)
            out->prefixKnown = false;
        else
            out->prefixStates[out->prefixCount++] = it->second.second;
    };
    for (auto& e : g_entries)
        note(e->key);
    for (const PromoteKey& p : g_cfg.promote)
        note(p.key);
}

MatchResult MatchLocked(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t* mask, bool maskDone, size_t bytes,
                        size_t prefixBytes, uint64_t prefixState)
{
    if (!maskDone) {
        // Same lock as the match, so a mask key added meanwhile is seen; a match keeps the mask hash for later registry changes.
        bool need = false;
        auto check = [&](const Key& k) {
            if (k.width == w && k.height == h && FormatAccepts(k.format, f))
                need = need || k.match == AlphaMask || k.hash == exact;
        };
        for (auto& e : g_entries)
            check(e->key);
        for (const PromoteKey& p : g_cfg.promote)
            check(p.key);
        if (need)
            *mask = MaskHash(t_copy.data(), bytes);
    }
    MatchResult r;
    r.hit = Desired(w, h, f, exact, *mask);
    bool matched = r.hit != nullptr;
    for (auto& e : g_entries)
        matched = matched || KeyMatches(e->key, w, h, f, exact, *mask);
    r.promoteScale = PromoteScale(w, h, f, exact, *mask);
    r.matched = matched || r.promoteScale;
    if (!r.matched)
        return r;
    if (g_prefixes.size() < kMaxPrefixes) {
        auto learn = [&](const Key& k) {
            if (k.match != AlphaMask && KeyMatches(k, w, h, f, exact, *mask))
                g_prefixes[k.hash] = {prefixBytes, prefixState};
        };
        for (auto& e : g_entries)
            learn(e->key);
        for (const PromoteKey& p : g_cfg.promote)
            learn(p.key);
    }
    if (r.hit && IsStream(*r.hit))
        LearnStreamPrefix(*r.hit, prefixState);
    return r;
}

void LogUpload(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask, size_t pitch, uint32_t memFlags, long long us,
               const void* image, uint32_t uploads, size_t bytes, uint32_t bpp)
{
    uint64_t k = Fnv(kFnvOffset, &w, 4);
    k = Fnv(k, &h, 4);
    k = Fnv(k, &f, 4);
    k = Fnv(k, &exact, 8);
    const uint32_t seen = Sighting(k, kRepeatLogs, w);
    if (seen > 1)
        Log("texswap: upload again %ux%u fmt=%d exact=%016llx image=%p (sighting %u)", w, h, (int)f, (unsigned long long)exact, image,
            seen);
    if (seen != 1)
        return;
    Log("texswap: upload %ux%u fmt=%d exact=%016llx mask=%016llx pitch=%zu mem=0x%x us=%lld image=%p uploads=%u", w, h, (int)f,
        (unsigned long long)exact, (unsigned long long)mask, pitch, (unsigned)memFlags, us, image, uploads);
    bool dump = false;
    {
        std::lock_guard<std::mutex> lk(g_logLock);
        if (g_dumps < g_cfg.dump && bpp == 4 && w <= kMaxDumpSide && h <= kMaxDumpSide && w >= g_cfg.dumpMin && h >= g_cfg.dumpMin) {
            g_dumps++;
            dump = true;
        }
    }
    if (dump)
        Dump(t_copy.data(), bytes, w, h, f, exact);
}

// ---------------------------------------------------------------- pixels

thread_local std::vector<uint8_t> t_copy;
thread_local std::vector<uint8_t> t_base;

namespace {

// Per output texel of one axis: the source texels it covers and how much of each, in units where all of its weights add
// up to the source length s.
struct AreaAxis {
    std::vector<uint32_t> start, first, weight;
};
thread_local AreaAxis t_ax, t_ay;
thread_local std::vector<uint64_t> t_area;

void BuildAxis(uint32_t d, uint32_t s, AreaAxis& a)
{
    a.start.resize(size_t(d) + 1);
    a.first.resize(d);
    a.weight.clear();
    for (uint32_t i = 0; i < d; ++i) {
        const uint64_t lo = uint64_t(i) * s, hi = uint64_t(i + 1) * s;
        a.start[i] = uint32_t(a.weight.size());
        a.first[i] = uint32_t(lo / d);
        for (uint64_t j = lo / d; j * d < hi; ++j)
            a.weight.push_back(uint32_t(std::min<uint64_t>((j + 1) * d, hi) - std::max<uint64_t>(j * d, lo)));
    }
    a.start[d] = uint32_t(a.weight.size());
}

// Any ratio: each output texel is the area-weighted average of the source texels under it, colour weighted by alpha.
template <class Emit>
bool AreaFill(uint8_t* row, uint32_t dw, uint32_t dh, const uint8_t* src, uint32_t sw, uint32_t sh, const Emit& emit)
{
    try {
        BuildAxis(dw, sw, t_ax);
        BuildAxis(dh, sh, t_ay);
        t_area.resize(size_t(dw) * 7);
    } catch (...) {
        return false;
    }
    const uint64_t total = uint64_t(sw) * sh;
    for (uint32_t y = 0; y < dh; ++y) {
        std::fill(t_area.begin(), t_area.end(), 0ull);
        for (uint32_t ty = t_ay.start[y]; ty < t_ay.start[y + 1]; ++ty) {
            const uint64_t wy = t_ay.weight[ty];
            const uint8_t* s = src + size_t(t_ay.first[y] + (ty - t_ay.start[y])) * sw * 4;
            for (uint32_t x = 0; x < dw; ++x) {
                uint64_t* acc = &t_area[size_t(x) * 7];
                const uint8_t* p = s + size_t(t_ax.first[x]) * 4;
                for (uint32_t tx = t_ax.start[x]; tx < t_ax.start[x + 1]; ++tx, p += 4) {
                    const uint64_t w = wy * t_ax.weight[tx], wa = w * p[3];
                    acc[0] += p[0] * wa;
                    acc[1] += p[1] * wa;
                    acc[2] += p[2] * wa;
                    acc[3] += wa;
                    acc[4] += p[0] * w;
                    acc[5] += p[1] * w;
                    acc[6] += p[2] * w;
                }
            }
        }
        for (uint32_t x = 0; x < dw; ++x) {
            const uint64_t* acc = &t_area[size_t(x) * 7];
            uint8_t* o = row + size_t(x) * 4;
            const uint64_t a = acc[3];
            for (int c = 0; c < 3; ++c)
                o[c] = (uint8_t)(a ? (acc[c] + a / 2) / a : (acc[4 + c] + total / 2) / total);
            o[3] = (uint8_t)((a + total / 2) / total);
        }
        emit(y);
    }
    return true;
}

bool AreaScaled(uint32_t dw, uint32_t dh, uint32_t sw, uint32_t sh)
{
    const bool enlarge = dw >= sw && dh >= sh && !(dw % sw) && !(dh % sh) && dw / sw == dh / sh;
    const bool shrink = sw > dw && sh >= dh && !(sw % dw) && !(sh % dh) && sw / dw == sh / dh;
    return !enlarge && !shrink;
}

} // namespace

bool CheapScale(uint32_t dw, uint32_t dh, uint32_t sw, uint32_t sh)
{
    return FillSizesOk(dw, dh, sw, sh) && dw >= sw && dh >= sh && !(dw % sw) && !(dh % sh) && dw / sw == dh / sh;
}

bool FillSizesOk(uint32_t dw, uint32_t dh, uint32_t sw, uint32_t sh)
{
    return dw && dh && sw && sh && dw <= kMaxSide && sw <= kMaxSide && dh <= kMaxSide && sh <= kMaxSide;
}

void FillBand(uint8_t* dst, size_t pitch, uint32_t dw, const uint8_t* src, uint32_t sw, bool swapRb, uint32_t y0, uint32_t y1)
{
    const uint32_t m = dw / sw;
    const size_t rowBytes = size_t(dw) * 4;
    alignas(16) uint8_t row[4 * kMaxSide];
    uint32_t built = UINT32_MAX;
    for (uint32_t y = y0; y < y1; ++y, dst += pitch) {
        const uint32_t sy = y / m;
        if (sy != built) {
            const uint8_t* s = src + size_t(sy) * sw * 4;
            if (m == 1) {
                memcpy(row, s, rowBytes);
            } else {
                auto* o = reinterpret_cast<uint32_t*>(row);
                for (uint32_t x = 0; x < sw; ++x) {
                    uint32_t px;
                    memcpy(&px, s + size_t(x) * 4, 4);
                    for (uint32_t j = 0; j < m; ++j)
                        *o++ = px;
                }
            }
            if (swapRb)
                for (size_t x = 0; x < rowBytes; x += 4)
                    std::swap(row[x], row[x + 2]);
            built = sy;
        }
        memcpy(dst, row, rowBytes);
    }
}

bool FillRows(uint8_t* dst, size_t pitch, uint32_t dw, uint32_t dh, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb)
{
    if (!FillSizesOk(dw, dh, sw, sh))
        return false;
    if (CheapScale(dw, dh, sw, sh)) {
        FillBand(dst, pitch, dw, src, sw, swapRb, 0, dh);
        return true;
    }
    uint8_t row[4 * kMaxSide];
    const size_t rowBytes = size_t(dw) * 4;
    auto emit = [&](uint32_t y) {
        if (swapRb)
            for (size_t x = 0; x < rowBytes; x += 4)
                std::swap(row[x], row[x + 2]);
        memcpy(dst + y * pitch, row, rowBytes);
    };
    if (AreaScaled(dw, dh, sw, sh))
        return AreaFill(row, dw, dh, src, sw, sh, emit);
    const uint32_t m = sw / dw, n = m * m;
    try {
        t_sum.resize(size_t(dw) * 4);
    } catch (...) {
        return false;
    }
    for (uint32_t y = 0; y < dh; ++y) {
        std::fill(t_sum.begin(), t_sum.end(), 0u);
        for (uint32_t by = 0; by < m; ++by) {
            const uint8_t* s = src + size_t(y * m + by) * sw * 4;
            for (uint32_t x = 0; x < dw; ++x) {
                uint32_t* acc = &t_sum[size_t(x) * 4];
                for (uint32_t bx = 0; bx < m; ++bx, s += 4) {
                    const uint32_t a = s[3];
                    acc[0] += s[0] * a;
                    acc[1] += s[1] * a;
                    acc[2] += s[2] * a;
                    acc[3] += a;
                }
            }
        }
        // Fully transparent blocks keep the plain colour average, so later filtering sees no black fringe.
        for (uint32_t x = 0; x < dw; ++x) {
            uint32_t* acc = &t_sum[size_t(x) * 4];
            uint8_t* o = row + size_t(x) * 4;
            const uint32_t a = acc[3];
            if (a) {
                o[0] = (uint8_t)((acc[0] + a / 2) / a);
                o[1] = (uint8_t)((acc[1] + a / 2) / a);
                o[2] = (uint8_t)((acc[2] + a / 2) / a);
            } else {
                uint32_t c[3] = {0, 0, 0};
                for (uint32_t by = 0; by < m; ++by) {
                    const uint8_t* s = src + (size_t(y * m + by) * sw + size_t(x) * m) * 4;
                    for (uint32_t bx = 0; bx < m; ++bx, s += 4) {
                        c[0] += s[0];
                        c[1] += s[1];
                        c[2] += s[2];
                    }
                }
                o[0] = (uint8_t)((c[0] + n / 2) / n);
                o[1] = (uint8_t)((c[1] + n / 2) / n);
                o[2] = (uint8_t)((c[2] + n / 2) / n);
            }
            o[3] = (uint8_t)((a + n / 2) / n);
        }
        emit(y);
    }
    return true;
}
uint32_t HdScale(uint32_t promoteScale, const Entry* art)
{
    const uint32_t s = art && art->scale > 1 ? art->scale : 0;
    if (promoteScale >= kMinScale && (!s || promoteScale % s == 0))
        return promoteScale;
    return s ? s : 1;
}

void HdNote(const char* what, const char* why, uint32_t w, uint32_t h)
{
    uint64_t k = Fnv(kFnvOffset, what, strlen(what));
    k = Fnv(k, why, strlen(why));
    k = Fnv(k, &w, 4);
    k = Fnv(k, &h, 4);
    if (FirstSighting(k))
        Log("texswap: %s %ux%u (%s)", what, w, h, why);
}
void TextNote(const char* why)
{
    uint64_t k = Fnv(kFnvOffset, "text", 4);
    k = Fnv(k, why, strlen(why));
    if (FirstSighting(k))
        Log("texswap: HD text not used; page stays as the game drew it (%s)", why);
}
namespace {
std::atomic<uint32_t> g_prewarmedK{0};
} // namespace

// Called with no lock held, after the text config changed.
void MaybePrewarm()
{
    const auto cfg = TextSnapshot();
    if (!cfg || !cfg->font || cfg->mode < TextUpscale) {
        g_prewarmedK = 0;
        return;
    }
    if (g_prewarmedK.exchange(cfg->k) == cfg->k)
        return;
    vk::Prewarm(cfg->k);
    dx::Prewarm(cfg->k);
}
void TextLogTick()
{
    const uint64_t now = GetTickCount64();
    uint64_t next = g_textLogNext.load(std::memory_order_relaxed);
    if (now < next || !g_textLogNext.compare_exchange_strong(next, now + perf::IntervalMs()))
        return;
    if (next == 0)
        return;
    const uint64_t cur[kTextCounters] = {g_tc.seen,     g_tc.text,     g_tc.notText,  g_tc.blank,  g_tc.promoted, g_tc.shared,
                              g_tc.vanilla,  g_tc.budget,   g_tc.glyphs,   g_tc.unknown, g_tc.rewrites, g_tc.freed,
                              g_tc.quick,    g_tc.gpuFirst, g_tc.gpuLost,  g_tc.gpuSaved};
    uint64_t dl[kTextCounters];
    bool any = false;
    for (int i = 0; i < kTextCounters; ++i) {
        dl[i] = cur[i] - g_textLogged[i];
        any = any || dl[i];
        g_textLogged[i] = cur[i];
    }
    const unsigned long long slowest = perf::Take(g_tc.minuteSlowestUs), readUs = perf::Take(g_tc.readUs),
                             composeUs = perf::Take(g_tc.composeUs), slotUs = perf::Take(g_tc.slotUs),
                             imageUs = perf::Take(g_tc.imageUs), pumpUs = perf::Take(g_tc.pumpUs),
                             allocUs = perf::Take(g_tc.allocUs), rescueUs = perf::Take(g_tc.rescueUs);
    const uint64_t blocks = g_tc.blockAllocs.load(), rings = g_tc.ringInits.load(), slots = g_tc.slotAdds.load();
    const unsigned long long dBlocks = blocks - g_textLoggedAllocs[0], dRings = rings - g_textLoggedAllocs[1],
                             dSlots = slots - g_textLoggedAllocs[2];
    g_textLoggedAllocs[0] = blocks;
    g_textLoggedAllocs[1] = rings;
    g_textLoggedAllocs[2] = slots;
    if (any)
        Log("texswap: text pages in the last minute: %llu seen, %llu text, %llu not text, %llu blank, %llu promoted, %llu shared, "
            "%llu left as drawn (%llu over the frame cap), %llu upscaled first, %llu upscaled on the GPU first (%llu not sent, "
            "%llu read on the CPU instead), "
            "%llu glyphs, %llu unknown cells, %llu rewritten, %llu freed; slowest %llu us (session %lld us)",
            (unsigned long long)dl[0], (unsigned long long)dl[1], (unsigned long long)dl[2], (unsigned long long)dl[3],
            (unsigned long long)dl[4], (unsigned long long)dl[5], (unsigned long long)dl[6], (unsigned long long)dl[7],
            (unsigned long long)dl[12], (unsigned long long)dl[13], (unsigned long long)dl[14], (unsigned long long)dl[15],
            (unsigned long long)dl[8],
            (unsigned long long)dl[9], (unsigned long long)dl[10], (unsigned long long)dl[11], slowest, (long long)g_tc.slowestUs.load());
    if (any || pumpUs || rescueUs || dBlocks || dRings || dSlots)
        Log("texswap: text page phases in the last minute, max us: read and levels %llu, slot %llu, compose %llu, image %llu, "
            "submit pass %llu, CPU read of a lost GPU first write %llu; allocations: %llu rings, %llu pool blocks, %llu slots, "
            "max %llu us",
            readUs, slotUs, composeUs, imageUs, pumpUs, rescueUs, dRings, dBlocks, dSlots, allocUs);
}
} // namespace cg::texswap::core

namespace cg::texswap {
using namespace core;

State Current() { return (State)g_state.load(); }

uint32_t Add(const Key* key, const void* rgba, uint32_t width, uint32_t height, uint32_t stride, const char* name)
{
    const char* label = name && *name ? name : "unnamed";
    if (g_backendFailed.load())
        return 0;
    if (Current() < On) {
        if (!g_refusalLogged.exchange(true))
            Log("texswap: refused '%s': texture swap is off (overlay.ini [texswap] enabled=1, then restart the game)", label);
        return 0;
    }
    if (!key || !rgba || key->width == 0 || key->height == 0 || key->width > kMaxSide || key->height > kMaxSide ||
        key->match > AlphaMask)
        return 0;
    const uint32_t f = key->format;
    if (key->format != 0 && !IsRgba8(f) && !IsBgra8(f))
        return 0;
    uint32_t scale = 1;
    if (width != key->width || height != key->height) {
        scale = width / key->width;
        if (width % key->width || height % key->height || height / key->height != scale || scale < kMinScale ||
            scale > kMaxScale || width > kMaxSide || height > kMaxSide) {
            Log("texswap: refused '%s': art %ux%u is not %u to %u times %ux%u on both sides, within %u", label, width, height,
                kMinScale, kMaxScale, key->width, key->height, kMaxSide);
            return 0;
        }
    }
    const size_t row = size_t(width) * 4;
    if (stride != 0 && stride < row)
        return 0;
    const size_t pitch = stride ? stride : row, bytes = row * height;
    std::unique_ptr<Entry> e;
    try {
        e = std::make_unique<Entry>();
        e->name = label;
        auto px = std::make_shared<std::vector<uint8_t>>(bytes);
        for (uint32_t y = 0; y < height; ++y)
            memcpy(px->data() + y * row, static_cast<const uint8_t*>(rgba) + y * pitch, row);
        e->rgba = std::move(px);
    } catch (...) {
        return 0;
    }
    e->key = *key;
    e->artW = width;
    e->artH = height;
    e->scale = scale;
    std::unique_lock<std::mutex> lk(g_regLock, std::defer_lock);
    if (!LockRegistry(lk))
        return 0;
    if (g_regBytes + bytes > kMaxRegistryBytes) {
        Log("texswap: refused '%s': replacement memory limit reached", label);
        return 0;
    }
    e->id = g_nextId++;
    g_regBytes += bytes;
    Log("texswap: registered '%s' for %ux%u fmt=%u %s=%016llx art %ux%u (id %u)", label, key->width, key->height, key->format,
        key->match == AlphaMask ? "mask" : "exact", (unsigned long long)key->hash, width, height, e->id);
    const uint32_t id = e->id;
    try {
        g_entries.push_back(std::move(e));
    } catch (...) {
        g_regBytes -= bytes;
        return 0;
    }
    g_regCount = (uint32_t)g_entries.size();
    g_regGen++;
    return id;
}

void Remove(uint32_t id)
{
    std::unique_lock<std::mutex> lk(g_regLock, std::defer_lock);
    if (g_backendFailed.load() || !LockRegistry(lk))
        return;
    for (auto it = g_entries.begin(); it != g_entries.end(); ++it) {
        if ((*it)->id != id)
            continue;
        Log("texswap: removed '%s' (id %u) after %llu replacements", (*it)->name.c_str(), id, (unsigned long long)(*it)->hits);
        g_regBytes -= (*it)->rgba->size();
        g_entries.erase(it);
        g_regCount = (uint32_t)g_entries.size();
        g_regGen++;
        return;
    }
}

uint8_t Update(uint32_t id, const void* rgba, uint32_t width, uint32_t height, uint32_t stride)
{
    if (g_backendFailed.load() || !rgba || width == 0 || height == 0 || width > kMaxSide || height > kMaxSide)
        return 0;
    const size_t row = size_t(width) * 4;
    if (stride != 0 && stride < row)
        return 0;
    const size_t pitch = stride ? stride : row, bytes = row * height;
    // Copied before the registry lock: a frame of HD art is megabytes, and uploads wait on the lock.
    std::shared_ptr<std::vector<uint8_t>> px;
    try {
        px = std::make_shared<std::vector<uint8_t>>(bytes);
    } catch (...) {
        return 0;
    }
    for (uint32_t y = 0; y < height; ++y)
        memcpy(px->data() + y * row, static_cast<const uint8_t*>(rgba) + y * pitch, row);
    std::unique_lock<std::mutex> lk(g_regLock, std::defer_lock);
    if (!LockRegistry(lk))
        return 0;
    for (auto& e : g_entries) {
        if (e->id != id)
            continue;
        // Same size as registered (so the memory count and the HD factor stay); texture pack rows have no pixels here.
        if (IsStream(*e) || !e->rgba || e->artW != width || e->artH != height)
            return 0;
        // Fills and the pack worker hold the old pixels by their shared pointer; they finish with those.
        e->rgba = std::move(px);
        e->artGen++;
        g_regGen++;
        return 1;
    }
    return 0;
}

uint8_t Enable(uint32_t id, uint8_t on)
{
    std::unique_lock<std::mutex> lk(g_regLock, std::defer_lock);
    if (g_backendFailed.load() || !LockRegistry(lk))
        return 0;
    for (auto& e : g_entries)
        if (e->id == id) {
            if (e->enabled != (on != 0)) {
                e->enabled = on != 0;
                g_regGen++;
            }
            return 1;
        }
    return 0;
}

uint8_t GetInfo(uint32_t id, Info* out)
{
    if (!out)
        return 0;
    std::unique_lock<std::mutex> lk(g_regLock, std::defer_lock);
    if (g_backendFailed.load() || !LockRegistry(lk))
        return 0;
    for (auto& e : g_entries)
        if (e->id == id) {
            out->hits = e->hits;
            out->enabled = e->enabled ? 1 : 0;
            out->lastFormat = e->lastFormat;
            return 1;
        }
    return 0;
}

uint8_t GetShown(uint32_t id, Shown* out)
{
    if (!out)
        return 0;
    *out = Shown{};
    std::unique_lock<std::mutex> rl(g_regLock, std::defer_lock);
    if (g_backendFailed.load() || !LockRegistry(rl))
        return 0;
    const Entry* e = nullptr;
    for (auto& x : g_entries)
        if (x->id == id)
            e = x.get();
    if (!e)
        return 0;
    vk::AddShown(*e, out);
    dx::AddShown(*e, out);
    return 1;
}

namespace {

bool TextAllowed(const char* what)
{
    if (Current() >= On)
        return true;
    if (!g_textRefusalLogged.exchange(true))
        Log("texswap: refused %s: texture swap is off (overlay.ini [texswap] enabled=1, then restart the game)", what);
    return false;
}

bool GlyphsFit(const textpage::Glyphs& g, const textpage::Font& f)
{
    const size_t kk = size_t(g.k) * g.k;
    return g.half.size() == size_t(f.halfCount) * textpage::kHalfW * textpage::kCellH * kk &&
           g.full.size() == size_t(f.fullCount) * textpage::kFullW * textpage::kCellH * kk;
}

// Called with g_textLock held. A new look rewrites pages already shown; a scale change alone does not.
void PublishText(std::shared_ptr<TextCfg> next, bool newLook)
{
    next->gen = ++g_textGen;
    if (newLook)
        next->look = next->gen;
    g_textLook = next->look;
    g_textActive = next->mode != TextOff && next->font != nullptr;
    g_textCfg = std::move(next);
}

std::shared_ptr<TextCfg> CopyCfgLocked()
{
    return std::make_shared<TextCfg>(g_textCfg ? *g_textCfg : TextCfg{});
}

const char* ModeName(uint32_t mode)
{
    switch (mode) {
    case TextCount: return "counted only";
    case TextUpscale: return "upscaled";
    case TextGlyphs: return "drawn with HD glyphs";
    default: return "off";
    }
}

} // namespace

uint8_t SetTextFont(const TextFont* f)
{
    if (f && !TextAllowed("the text font"))
        return 0;
    std::shared_ptr<textpage::Font> font;
    if (f) {
        if (f->size != sizeof(TextFont) && f->size != offsetof(TextFont, halfLen))
            return 0;
        if (f->size == sizeof(TextFont) &&
            (f->halfLen < uint64_t(f->halfCount) * textpage::kHalfW * textpage::kCellH ||
             f->fullLen < uint64_t(f->fullCount) * textpage::kFullW * textpage::kCellH)) {
            Log("texswap: text font refused (glyph tables shorter than their counts)");
            return 0;
        }
        const char* why = nullptr;
        try {
            font = std::make_shared<textpage::Font>();
            why = textpage::BuildFont(*font, f->palette, f->half, f->halfCount, f->full, f->fullCount);
        } catch (...) {
            why = "out of memory";
        }
        if (why) {
            Log("texswap: text font refused (%s)", why);
            return 0;
        }
    }
    try {
        std::lock_guard<std::mutex> lk(g_textLock);
        auto next = CopyCfgLocked();
        next->font = font;
        if (!font || (next->glyphs && !GlyphsFit(*next->glyphs, *font)))
            next->glyphs.reset();
        PublishText(std::move(next), true);
    } catch (...) {
        return 0;
    }
    if (f)
        Log("texswap: text font set (%u half-width, %u full-width glyphs)", f->halfCount, f->fullCount);
    else
        Log("texswap: text font cleared");
    MaybePrewarm();
    return 1;
}

uint8_t SetTextGlyphs(const TextGlyphSet* g)
{
    if (g && !TextAllowed("text glyphs"))
        return 0;
    const auto cur = TextSnapshot();
    const std::shared_ptr<const textpage::Font> font = cur ? cur->font : nullptr;
    std::shared_ptr<textpage::Glyphs> gl;
    if (g) {
        if ((g->size != sizeof(TextGlyphSet) && g->size != offsetof(TextGlyphSet, halfLen)) || !font ||
            g->scale < textpage::kMinScale || g->scale > textpage::kMaxScale)
            return 0;
        const size_t kk = size_t(g->scale) * g->scale;
        if (g->size == sizeof(TextGlyphSet) &&
            (g->halfLen < uint64_t(font->halfCount) * textpage::kHalfW * textpage::kCellH * kk ||
             g->fullLen < uint64_t(font->fullCount) * textpage::kFullW * textpage::kCellH * kk)) {
            Log("texswap: text glyphs refused (tables shorter than the font's glyphs at %ux)", g->scale);
            return 0;
        }
        if ((size_t(font->halfCount) * textpage::kHalfW + size_t(font->fullCount) * textpage::kFullW) * textpage::kCellH * kk >
            kMaxGlyphBytes) {
            Log("texswap: text glyphs refused (over %zu MB at %ux)", kMaxGlyphBytes >> 20, g->scale);
            return 0;
        }
        const char* why = nullptr;
        try {
            gl = std::make_shared<textpage::Glyphs>();
            why = textpage::BuildGlyphs(*gl, *font, g->scale, g->ramp, g->half, g->full);
        } catch (...) {
            why = "out of memory";
        }
        if (why) {
            Log("texswap: text glyphs refused (%s)", why);
            return 0;
        }
    }
    try {
        std::lock_guard<std::mutex> lk(g_textLock);
        if (g && (!g_textCfg || g_textCfg->font != font))
            return 0;
        auto next = CopyCfgLocked();
        next->glyphs = gl;
        PublishText(std::move(next), true);
    } catch (...) {
        return 0;
    }
    if (g)
        Log("texswap: text glyphs set at %ux", g->scale);
    else
        Log("texswap: text glyphs cleared");
    return 1;
}

uint8_t SetTextMode(uint32_t mode, uint32_t scale)
{
    if (mode > TextGlyphs || (mode >= TextUpscale && (scale < textpage::kMinScale || scale > textpage::kMaxScale)))
        return 0;
    if (mode != TextOff && !TextAllowed("text pages"))
        return 0;
    try {
        std::lock_guard<std::mutex> lk(g_textLock);
        const uint32_t oldMode = g_textCfg ? g_textCfg->mode : TextOff, oldK = g_textCfg ? g_textCfg->k : 0;
        if (oldMode == mode && (mode < TextUpscale || oldK == scale))
            return 1;
        auto next = CopyCfgLocked();
        next->mode = mode;
        if (mode >= TextUpscale)
            next->k = scale;
        PublishText(std::move(next), mode != oldMode);
    } catch (...) {
        return 0;
    }
    if (mode >= TextUpscale)
        Log("texswap: text pages %s at %ux", ModeName(mode), scale);
    else
        Log("texswap: text pages %s", ModeName(mode));
    MaybePrewarm();
    return 1;
}

uint8_t GetTextStats(TextStats* out)
{
    if (!out)
        return 0;
    TextStats s{};
    s.size = sizeof(TextStats);
    if (const auto cfg = TextSnapshot()) {
        s.mode = cfg->mode;
        s.scale = cfg->k;
        s.glyphScale = cfg->glyphs ? cfg->glyphs->k : 0;
        s.fontLoaded = cfg->font ? 1 : 0;
    }
    s.seen = g_tc.seen;
    s.text = g_tc.text;
    s.notText = g_tc.notText;
    s.promoted = g_tc.promoted;
    s.shared = g_tc.shared;
    s.vanilla = g_tc.vanilla;
    s.glyphs = g_tc.glyphs;
    s.unknown = g_tc.unknown;
    s.rewrites = g_tc.rewrites;
    s.freed = g_tc.freed;
    s.slowestUs = (uint64_t)std::max<int64_t>(0, g_tc.slowestUs.load());
    vk::TextTotals(&s.alive, &s.hdKb);
    dx::TextTotals(&s.alive, &s.hdKb);
    *out = s;
    return 1;
}

#ifdef CG_TEST
void TextInternals(uint64_t out[12])
{
    out[8] = g_tc.gpuFirst;
    out[9] = g_tc.gpuLost;
    out[10] = g_tc.intervalUs;
    out[11] = g_tc.gpuSaved;
    out[0] = g_tc.ringBytes;
    out[1] = g_tc.ringFull;
    out[2] = g_tc.blockAllocs;
    out[3] = g_tc.blockFrees;
    out[4] = g_tc.slotWaits;
    out[5] = g_tc.deferred;
    out[6] = out[7] = 0;
    vk::TextInternals(out);
    dx::TextInternals(out);
}
#endif

} // namespace cg::texswap

namespace cg::texswap::core {

#ifdef CG_TEST
// CHAOSGATE_TEXSWAP_SEED names a folder of WxH-exact|mask-hash[-fmtN][-hdK].rgba files; -hdK files hold K-times art.
void LoadSeed()
{
    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_SEED", dir, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((std::wstring(dir) + L"\\*.rgba").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE)
        return;
    do {
        Key k{};
        wchar_t kind[8] = L"";
        unsigned long long hash = 0;
        unsigned fmt = 0;
        int got = swscanf(fd.cFileName, L"%ux%u-%5[a-z]-%16llx-fmt%u", &k.width, &k.height, kind, &hash, &fmt);
        if (got < 4 || (wcscmp(kind, L"exact") != 0 && wcscmp(kind, L"mask") != 0))
            continue;
        k.match = kind[0] == L'm' ? AlphaMask : Exact;
        k.hash = hash;
        k.format = got == 5 ? fmt : 0;
        uint32_t scale = 1;
        if (const wchar_t* hd = wcsstr(fd.cFileName, L"-hd"))
            scale = wcstoul(hd + 3, nullptr, 10);
        std::wstring path = std::wstring(dir) + L"\\" + fd.cFileName;
        FILE* fp = _wfopen(path.c_str(), L"rb");
        if (!fp)
            continue;
        if (!k.width || !k.height || scale < 1 || scale > kMaxScale || k.width * scale > kMaxSide || k.height * scale > kMaxSide) {
            fclose(fp);
            continue;
        }
        std::vector<uint8_t> px(size_t(k.width) * scale * k.height * scale * 4);
        size_t read = fread(px.data(), 1, px.size(), fp);
        fclose(fp);
        if (read == px.size() && read)
            cg::texswap::Add(&k, px.data(), k.width * scale, k.height * scale, 0, ToUtf8(fd.cFileName).c_str());
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}
#endif

} // namespace cg::texswap::core
