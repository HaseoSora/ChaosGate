// DX12 backend of texture swap. Matched game textures get a layer-owned copy that their shader resource views are
// built on; the layer writes those copies with its own command lists, executed ahead of the game's on the same queue.
#include "texswap_dx12.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "api.h"
#include "dx12.h"
#include "fencewait.h"
#include "guard.h"
#include "log.h"
#include "perf.h"
#include "safemem.h"
#include "texswap_core.h"
#include "texswap_pack.h"

extern "C" HRESULT WINAPI cg_D3DCompile(const void* data, SIZE_T size, const char* name, const D3D_SHADER_MACRO* defines,
                                        ID3DInclude* include, const char* entry, const char* target, UINT flags1, UINT flags2,
                                        ID3DBlob** code, ID3DBlob** errors);

namespace cg::texswap::d3d {
namespace {

using namespace core;

constexpr int kVtCreateSrv = 18;            // ID3D12Device::CreateShaderResourceView
constexpr int kVtCopyTex = 16;              // ID3D12GraphicsCommandList::CopyTextureRegion
constexpr int kVtCreateCommitted1 = 53;     // ID3D12Device4::CreateCommittedResource1
constexpr int kVtCreateCommitted2 = 69;     // ID3D12Device8::CreateCommittedResource2
constexpr int kVtCreatePlaced1 = 70;        // ID3D12Device8::CreatePlacedResource1
constexpr int kVtCreateCommitted3 = 76;     // ID3D12Device10::CreateCommittedResource3
constexpr int kVtCreatePlaced2 = 77;        // ID3D12Device10::CreatePlacedResource2

constexpr GUID kTagGuid = {0x8d2e6b13, 0x4c7a, 0x4f19, {0xa5, 0x3b, 0x1e, 0x90, 0x6c, 0x2d, 0x47, 0xb8}};
constexpr uint32_t kMaxTags = 65536;
// How long one call waits for a replaced device's queue; while it is busy, later calls look again.
constexpr DWORD kDropWaitMs = 100;
constexpr D3D12_RESOURCE_STATES kShaderRead =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

using CopyTexFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                           const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using CreateSrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
using Committed1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*,
                                                 ID3D12ProtectedResourceSession*, REFIID, void**);
using Committed2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*,
                                                 ID3D12ProtectedResourceSession*, REFIID, void**);
using Placed1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
                                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using Committed3Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*,
                                                 ID3D12ProtectedResourceSession*, UINT32, DXGI_FORMAT*, REFIID, void**);
using Placed2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
                                              D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, UINT32, DXGI_FORMAT*, REFIID, void**);

struct VSlot {
    void** slot = nullptr;
    void* volatile orig = nullptr;
};
VSlot g_srv, g_copy, g_cc1, g_cc2, g_cp1, g_cc3, g_cp2;

std::atomic<bool> g_installed{false}, g_failed{false}, g_cfgOff{false};

// Takes l unless DX12 texswap turns off while waiting: a fault can leave l taken for good.
bool Take(SRWLOCK* l)
{
    for (uint32_t i = 0;; ++i) {
        if (TryAcquireSRWLockExclusive(l))
            return true;
        if (g_failed.load(std::memory_order_relaxed))
            return false;
        Backoff(i);
    }
}

// Thrown by the locks below when they are lost to a fault; Run absorbs it.
struct LockLost {};

// Inside Run only.
class Excl {
public:
    explicit Excl(SRWLOCK* l) : l_(l)
    {
        if (!Take(l_))
            throw LockLost{};
    }
    ~Excl() { ReleaseSRWLockExclusive(l_); }
    Excl(const Excl&) = delete;
    Excl& operator=(const Excl&) = delete;

private:
    SRWLOCK* l_;
};

// Shared, inside Run only.
class Shared {
public:
    explicit Shared(SRWLOCK* l) : l_(l)
    {
        for (uint32_t i = 0;; ++i) {
            if (TryAcquireSRWLockShared(l_))
                return;
            if (g_failed.load(std::memory_order_relaxed))
                throw LockLost{};
            Backoff(i);
        }
    }
    ~Shared() { ReleaseSRWLockShared(l_); }
    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;

private:
    SRWLOCK* l_;
};

// g_regLock, inside Run only.
class RegLock {
public:
    RegLock()
    {
        if (!LockRegistry(lk_))
            throw LockLost{};
    }

private:
    std::unique_lock<std::mutex> lk_{g_regLock, std::defer_lock};
};

// A layer-owned copy of a game texture. Without res it only records what the game texture shows, for TexSwapShown.
struct Own {
    ID3D12Resource* res = nullptr;
    uint32_t w = 0, h = 0, k = 1;
    uint32_t vkf = 0;
    DXGI_FORMAT copyFmt = DXGI_FORMAT_UNKNOWN;
    // The game's upload the copy stands for, in the texture's channel order.
    uint64_t content = 0, exact = 0, mask = 0;
    std::vector<uint8_t> orig;
    // Bytes of orig counted against the live budget; stream: the texture pack budget.
    size_t counted = 0;
    bool stream = false;
    std::string name;
    const void* game = nullptr;
    // Fields below: g_lock.
    uint32_t shown = kShownUnknown;
    // Shown id of the last queued write.
    uint32_t target = 0;
    uint32_t reuploads = 0;
    bool active = true, viewBuilt = false, failed = false, noHd = false, staleLogged = false, keptArtNoted = false;
    // stuck: a first write could not be sent; written: one was.
    bool stuck = false, written = false;
    // g_execLock: the first write is recorded (the resource left COPY_DEST), and the fence value of the last list that wrote it.
    bool recorded = false;
    uint64_t lastUse = 0;
    // g_lock: in g_waitArt / g_waitSubmit (kListArt, kListSubmit). g_execLock: a Fill is staging a write for it.
    uint8_t listed = 0;
    bool filling = false;
    // Found by the late search: res is the game's texture itself, not referenced, written in its tracked state.
    bool inPlace = false;
    uint64_t candSerial = 0;
    uint32_t stateWaits = 0;

    ~Own()
    {
        if (res && !inPlace)
            res->Release();
        if (stream)
            StreamLiveRelease(counted);
        else
            g_liveBytes -= counted;
    }
};

// Heaps for HD text pages, split into equal slots: one CreateHeap serves many pages.
struct PoolBlock {
    ID3D12Heap* heap = nullptr;
    uint64_t slot = 0;
    uint32_t slots = 0, used = 0;
    // GetTickCount64 when the last slot was freed; empty blocks are released after IdleMs.
    ULONGLONG emptySince = 0;
    std::vector<uint32_t> free;
};

struct PoolSlot {
    PoolBlock* block = nullptr;
    uint32_t index = 0;
    // g_poolGen at allocation: a slot from before a device loss has no block left to return to.
    uint32_t gen = 0;
};

struct RingSpan {
    ID3D12Resource* buf = nullptr;
    uint64_t off = 0, len = 0, id = 0;
    uint32_t ring = 0;
};

// A layer-owned HD text page. Freed with its last reference: the dead list and the text ops keep it until the GPU is done.
struct Page {
    ID3D12Resource* res = nullptr;
    PoolSlot slot;
    uint32_t h = 0, k = 2, vkf = 0;
    DXGI_FORMAT copyFmt = DXGI_FORMAT_UNKNOWN, descFmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_FLAGS descFlags = D3D12_RESOURCE_FLAG_NONE;
    uint32_t pal[16]{};
    std::vector<uint8_t> levels;
    std::atomic<bool> dead{false};
    bool listed = false;
    // Fields below: g_lock.
    uint64_t key = 0;
    // Look (TextCfg::look) of the composition the page holds or is about to hold.
    uint64_t look = 0;
    uint32_t games = 0;
    bool uploaded = false, queued = false, viewBuilt = false, stuck = false;
    // g_execLock: the first write is recorded (the page left COPY_DEST), and the fence value of the last list that wrote it.
    bool recorded = false;
    uint64_t lastUse = 0;

    ~Page();
};

// Held by a game texture as private data; the runtime releases it when the texture is destroyed.
struct Tag final : IUnknown {
    std::atomic<ULONG> refs{1};
    bool attached = false;
    // Fields below: g_lock.
    uint32_t uploads = 0, misses = 0;
    bool viewed = false, dropped = false;
    std::shared_ptr<Own> own;
    std::shared_ptr<Page> page;
    // Late search candidate: its key in g_cands, compared only.
    ID3D12Resource* candRes = nullptr;
    std::atomic<uint64_t> candSerial{0};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out)
            return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown))) {
            AddRef();
            *out = static_cast<IUnknown*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override;
};

// staging is a buffer of the write's own, or Ring::buf of `span` (not referenced; the span goes back to the ring).
struct Write {
    std::shared_ptr<Own> own;
    ID3D12Resource* staging = nullptr;
    UINT pitch = 0;
    uint32_t shown = 0;
    RingSpan span;
    // Over 1: the span holds the game's pixels at 1x, scaled up this many times on the GPU.
    uint32_t up = 1;
    // In place: the game's texture and its state when the write is recorded.
    ID3D12Resource* game = nullptr;
    D3D12_RESOURCE_STATES state = kShaderRead;
};

enum : uint8_t { kListArt = 1, kListSubmit = 2 };

// A live write staged row band by row band, up to kStreamBytesPerSubmit an execute; queued once every row is in.
struct Fill {
    std::shared_ptr<Own> own;
    // Art at sw x sh, which CheapScale turns into the copy's size; null: the game's pixels.
    std::shared_ptr<const std::vector<uint8_t>> px;
    uint32_t sw = 0, sh = 0;
    uint32_t target = 0;
    uint64_t exact = 0;
    UINT pitch = 0;
    // In g_liveRing, or in a buffer of its own when the ring stayed full.
    RingSpan span;
    ID3D12Resource* buf = nullptr;
    uint8_t* map = nullptr;
    uint32_t rows = 0, ringWaits = 0;
};

// Lock order: g_execLock, g_regLock, g_lock, g_resLock. A tag is never released with g_lock held: its last release takes
// g_lock. g_resLock (rings, pool blocks, text slots) is a leaf. The texture pack cache and queue locks are leaves under
// g_regLock. Containers are never destroyed: the module is pinned and textures may be released after static destruction.
SRWLOCK g_lock = SRWLOCK_INIT;
SRWLOCK g_resLock = SRWLOCK_INIT;
auto& g_owns = *new std::vector<std::shared_ptr<Own>>;
auto& g_pending = *new std::vector<Write>;
auto& g_grave = *new std::vector<std::shared_ptr<Own>>;
std::atomic<uint32_t> g_ownCount{0}, g_pendingCount{0}, g_graveCount{0}, g_tagCount{0};
std::atomic<uint64_t> g_seenGen{0}, g_seenReady{0};
// The next SyncLive walks every copy.
std::atomic<bool> g_syncRetry{false};
// Under g_lock: copies SyncLive looks at without walking all of them. waitArt: once the ready count moves; waitSubmit:
// at the next execute.
auto& g_waitArt = *new std::vector<std::shared_ptr<Own>>;
auto& g_waitSubmit = *new std::vector<std::shared_ptr<Own>>;
std::atomic<uint32_t> g_waitArtCount{0}, g_waitSubmitCount{0};

// Under g_execLock.
SRWLOCK g_execLock = SRWLOCK_INIT;
std::atomic<ID3D12Device*> g_dev{nullptr};
std::atomic<ID3D12CommandQueue*> g_okQueue{nullptr};
// The game queue the layer's work runs on, referenced until the device goes.
ID3D12CommandQueue* g_queueRef = nullptr;
ID3D12Fence* g_fence = nullptr;
uint64_t g_fenceValue = 0;
struct Cmd {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    uint64_t value = 0;
};
auto& g_cmds = *new std::vector<Cmd>;
auto& g_inflight = *new std::vector<std::pair<uint64_t, ID3D12Resource*>>;
// Live ring spans of submitted writes, by fence value.
auto& g_liveSpans = *new std::vector<std::pair<uint64_t, RingSpan>>;
auto& g_fills = *new std::vector<Fill>;
std::atomic<uint32_t> g_inflightCount{0}, g_fillCount{0};

// Text pages. Under g_lock.
auto& g_pages = *new std::unordered_map<Page*, std::shared_ptr<Page>>;
auto& g_byContent = *new std::unordered_map<uint64_t, Page*>;
auto& g_textDead = *new std::vector<std::shared_ptr<Page>>;
size_t g_levelBytes = 0;
std::atomic<uint32_t> g_pageCount{0}, g_textDeadCount{0}, g_textQueued{0};
std::atomic<bool> g_textRetry{false};
std::atomic<uint64_t> g_textSeenLook{0};
std::atomic<int64_t> g_textFrameUs{0};
std::atomic<uint32_t> g_prewarmK{0}, g_lastK{0};
// Bumped with g_lock held when the game's device is lost. Copies and pages made for an upload are listed only when it is
// unchanged since the upload's device was checked (t_gen).
std::atomic<uint32_t> g_devGen{0};
thread_local uint32_t t_gen = 0;

// Late search: plain RGBA/BGRA textures with a seen upload. Their state after the last executed list that touched them
// comes from the barriers and copies recorded per list, applied at ExecuteCommandLists.
struct Cand {
    uint64_t serial = 0;
    // Alive while the entry is listed: its release erases the entry first.
    Tag* tag = nullptr;
    uint32_t w = 0, h = 0, vkf = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    // mixed: touched on more than one queue, so copy-queue decay may apply.
    // evicted: named in an Evict call and not made resident since.
    bool known = false, mixed = false, reading = false, evicted = false;
    const ID3D12CommandQueue* queue = nullptr;
    // writes: copies into it recorded; pending: of those, not executed yet.
    uint32_t writes = 0, pending = 0, readAt = UINT32_MAX;
    uint64_t readExact = 0, readMask = 0;
};
// kRecWrite: a whole-resource copy into a candidate, which leaves its state unknown.
enum : uint8_t { kRecTransition, kRecCopy, kRecUnknown, kRecWrite };
struct Rec {
    ID3D12Resource* res;
    uint64_t serial;
    D3D12_RESOURCE_STATES before, after;
    uint8_t kind;
    bool applied;
};
// Lock order: g_relLock, g_recLock, g_candLock; g_lock before g_candLock. None is held while a resource is released.
SRWLOCK g_candLock = SRWLOCK_INIT;
auto& g_cands = *new std::unordered_map<ID3D12Resource*, Cand>;
std::atomic<uint32_t> g_candCount{0};
uint64_t g_candSerial = 0;
SRWLOCK g_recLock = SRWLOCK_INIT;
auto& g_recs = *new std::unordered_map<ID3D12GraphicsCommandList*, std::vector<Rec>>;
std::atomic<uint32_t> g_recListCount{0};
// Game textures the layer's GPU work uses, until g_fence passes the value; and textures inside a Release call. A release
// waits for that work, and no new work starts on a texture being released.
SRWLOCK g_relLock = SRWLOCK_INIT;
auto& g_busy = *new std::vector<std::pair<ID3D12Resource*, uint64_t>>;
auto& g_releasing = *new std::vector<ID3D12Resource*>;
std::atomic<uint32_t> g_busyCount{0};
// Releases on the lock-free path, and layer calls about to mark textures busy: while one marks, releases take g_relLock.
std::atomic<uint32_t> g_relFast{0}, g_marking{0};
std::atomic<bool> g_lateOk{false};
// Set once the game makes a texture with an initial layout (enhanced barriers), whose layouts ResourceBarrier does not show.
std::atomic<bool> g_lateRefused{false};
// Heaps the game evicted and has not made resident again, under g_candLock; their placed textures are not touched.
auto& g_evictedHeaps = *new std::vector<ID3D12Pageable*>;
std::atomic<uint32_t> g_heapsEvicted{0};
// Held while the layer checks that textures are alive and marks them busy: releases already past the lock-free check
// finish first, later ones see g_releasing and g_busy.
struct MarkScope {
    MarkScope()
    {
        g_marking.fetch_add(1);
        for (uint32_t i = 0; g_relFast.load(); ++i)
            Backoff(i);
    }
    ~MarkScope() { g_marking.fetch_sub(1); }
    MarkScope(const MarkScope&) = delete;
    MarkScope& operator=(const MarkScope&) = delete;
};

// Set while the layer records its own lists, whose barriers are not the game's.
thread_local bool t_layer = false;

// Under g_resLock.
struct Ring {
    ID3D12Resource* buf = nullptr;
    uint8_t* map = nullptr;
    uint64_t size = 0, head = 0;
    bool failed = false;
    uint64_t nextId = 1;
    ULONGLONG emptySince = 0;
    std::deque<std::pair<RingSpan, bool>> live;
    // The live ring is made on the helper thread once asked for.
    bool asked = false;
};
auto& g_rings = *new std::array<Ring, kMaxRings>;
// Staging for live writes, made at the first one and kept with the device.
Ring& g_liveRing = *new Ring;
constexpr uint32_t kLiveRing = kMaxRings;
constexpr uint64_t kLiveRingBytes = uint64_t(16) << 20;
auto& g_blocks = *new std::vector<std::unique_ptr<PoolBlock>>;
uint32_t g_poolGen = 0;
uint64_t g_poolBytes = 0;
std::atomic<uint64_t> g_hdBytes{0};
ULONGLONG g_textTrimAt = 0;
std::atomic<bool> g_textIdleWork{false};
// A reusable command list for text writes; free once the fence passed its value.
struct TextSlot {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    uint64_t value = 0;
};
auto& g_textSlots = *new std::vector<TextSlot>;
// Ring buffers (still mapped) and heaps of a lost device: a composition or a page creation may still use them outside
// g_resLock. Released once g_resUsers is back to 0.
auto& g_retired = *new std::vector<IUnknown*>;
std::atomic<uint32_t> g_resUsers{0}, g_retiredCount{0};

// Called with g_resLock held.
void FreeRetiredLocked()
{
    if (g_resUsers.load())
        return;
    for (IUnknown* u : g_retired)
        u->Release();
    g_retired.clear();
    g_retiredCount = 0;
}

// Called with g_resLock held. Released at once when nothing can use it; kept for the session when it cannot be listed.
void RetireLocked(IUnknown* u)
{
    if (!g_resUsers.load()) {
        u->Release();
        return;
    }
    try {
        g_retired.push_back(u);
    } catch (...) {
    }
    g_retiredCount = (uint32_t)g_retired.size();
}

// Ends a use of a ring map or heap handed out with g_resUsers raised.
void EndResUse()
{
    if (g_resUsers.fetch_sub(1) != 1 || !g_retiredCount.load())
        return;
    if (Take(&g_resLock)) {
        FreeRetiredLocked();
        ReleaseSRWLockExclusive(&g_resLock);
    }
}

struct ResUse {
    bool on = false;
    ~ResUse()
    {
        if (on)
            EndResUse();
    }
};

std::atomic<bool> g_offLogged{false};

// Runs in the exception filter too, before the faulting stack unwinds.
void MarkFailed()
{
    g_failed.store(true);
    g_backendFailed.store(true);
    g_state.store(int32_t(texswap::Off));
}

void TurnOff(const char* where, unsigned long code)
{
    MarkFailed();
    if (!g_offLogged.exchange(true) && !InLog())
        Log("texswap: DX12 texture swap off after exception 0x%08lX in %s; the game keeps running", code, where);
}

// A fault leaves the locks taken, so everything stays off for the session.
template <class F>
void Run(const char* where, F f)
{
    if (g_failed.load(std::memory_order_relaxed) || InLog())
        return;
    unsigned long code = 0;
    void* addr = nullptr;
    struct Ctx {
        F* f;
    } ctx{&f};
    bool ok = false;
    try {
        ok = RunGuarded(
            [](void* p) {
                try {
                    (*static_cast<Ctx*>(p)->f)();
                } catch (const LockLost&) {
                }
            },
            &ctx, &code, &addr, &MarkFailed);
    } catch (...) {
        ok = true;
    }
    if (!ok)
        TurnOff(where, code);
}

void UnlistPageLocked(const std::shared_ptr<Page>& p);
void BuryPageLocked(const std::shared_ptr<Page>& p);
void UnlistWaitLocked(const Own* o);

ULONG Tag::Release()
{
    const ULONG r = --refs;
    if (r != 0)
        return r;
    if (const uint64_t serial = candSerial.load(); attached && serial && !g_failed.load() && Take(&g_candLock)) {
        auto it = g_cands.find(candRes);
        if (it != g_cands.end() && it->second.serial == serial) {
            g_cands.erase(it);
            g_candCount = (uint32_t)g_cands.size();
        }
        ReleaseSRWLockExclusive(&g_candLock);
    }
    // After a fault the locks may stay taken: the page and copy are kept for the session rather than freed under the GPU.
    const bool locked = attached && (page || own) && !g_failed.load() && Take(&g_lock);
    if (attached && page) {
        if (!locked) {
            new (std::nothrow) std::shared_ptr<Page>(std::move(page));
        } else {
            if (page->games)
                page->games--;
            if (!page->games && !page->dead) {
                UnlistPageLocked(page);
                BuryPageLocked(page);
            }
            page.reset();
        }
    }
    if (attached) {
        g_tagCount--;
        if (own) {
            if (!locked) {
                new (std::nothrow) std::shared_ptr<Own>(std::move(own));
            } else {
                own->active = false;
                auto it = std::find(g_owns.begin(), g_owns.end(), own);
                if (it != g_owns.end())
                    g_owns.erase(it);
                g_ownCount = (uint32_t)g_owns.size();
                UnlistWaitLocked(own.get());
                if (own->inPlace) {
                    own->res = nullptr;
                } else if (own->res) {
                    try {
                        g_grave.push_back(own);
                    } catch (...) {
                        new (std::nothrow) std::shared_ptr<Own>(own);
                    }
                    g_graveCount = (uint32_t)g_grave.size();
                }
                own.reset();
            }
        }
    }
    if (locked)
        ReleaseSRWLockExclusive(&g_lock);
    delete this;
    return 0;
}

struct TagRef {
    Tag* t = nullptr;
    TagRef() = default;
    TagRef(const TagRef&) = delete;
    TagRef& operator=(const TagRef&) = delete;
    ~TagRef()
    {
        if (t)
            t->Release();
    }
};

Tag* FindTag(ID3D12Resource* res)
{
    IUnknown* p = nullptr;
    UINT size = sizeof(p);
    if (FAILED(res->GetPrivateData(kTagGuid, &size, &p)) || size != sizeof(p) || !p)
        return nullptr;
    return static_cast<Tag*>(p);
}

Tag* AttachTag(ID3D12Resource* res)
{
    if (g_tagCount.load(std::memory_order_relaxed) >= kMaxTags)
        return nullptr;
    Tag* t = new (std::nothrow) Tag();
    if (!t)
        return nullptr;
    if (FAILED(res->SetPrivateDataInterface(kTagGuid, t))) {
        t->Release();
        return nullptr;
    }
    t->attached = true;
    g_tagCount++;
    return t;
}

uint32_t VkFormatOf(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return kFmtRgba8;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return kFmtRgba8Srgb;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return kFmtBgra8;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return kFmtBgra8Srgb;
    case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    default: return 0;
    }
}

bool PlainFormat(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_TYPELESS || f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

// A sampled 2D texture the layer can stand a copy in for.
bool Plain(const D3D12_RESOURCE_DESC& d)
{
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.MipLevels == 1 && d.DepthOrArraySize == 1 &&
           d.SampleDesc.Count == 1 && d.Flags == D3D12_RESOURCE_FLAG_NONE && d.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
           PlainFormat(d.Format) && d.Width <= kMaxSide && d.Height <= kMaxSide;
}

bool CpuReadable(const D3D12_HEAP_PROPERTIES& p)
{
    if (p.Type == D3D12_HEAP_TYPE_UPLOAD || p.Type == D3D12_HEAP_TYPE_READBACK || (int)p.Type == 5)
        return true;
    return p.Type == D3D12_HEAP_TYPE_CUSTOM && p.CPUPageProperty >= D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
}

uint32_t Align256(uint32_t v) { return (v + 255u) & ~255u; }

// The game's staging buffer, mapped for the inspection. Unmapped with the written range when the layer wrote into it.
struct Mapped {
    ID3D12Resource* buf = nullptr;
    uint8_t* px = nullptr;
    uint64_t off = 0, span = 0;
    bool written = false;
    ~Mapped()
    {
        if (!px)
            return;
        D3D12_RANGE r = {0, 0};
        if (written)
            r = {(SIZE_T)off, (SIZE_T)(off + span)};
        buf->Unmap(0, &r);
    }
};

bool MapSource(ID3D12Resource* buf, uint64_t off, uint64_t span, Mapped* m)
{
    void* p = nullptr;
    const D3D12_RANGE read = {(SIZE_T)off, (SIZE_T)(off + span)};
    if (FAILED(buf->Map(0, &read, &p)) || !p)
        return false;
    m->buf = buf;
    m->px = static_cast<uint8_t*>(p) + off;
    m->off = off;
    m->span = span;
    return true;
}

struct Staged {
    Mapped* map;
    size_t pitch;
    uint32_t w, h, f;
};

// Called with g_regLock held. Writes the entry's art at the texture's size into the game's staging buffer. With follows,
// art that needs a shrink or an area average is written only once the pack worker has it cached; until then false with
// *later set. Without, or when the worker could not make it, it is scaled here.
bool WriteHit1x(Entry& e, const Staged& s, long long us, bool follows, bool* later)
{
    *later = false;
    const uint8_t* px = e.rgba->data();
    ArtSrc src;
    bool scaleHere = e.scale != 1;
    if (follows && !CheapScale(s.w, s.h, e.artW, e.artH)) {
        const ArtState st = LiveArt(e, s.w, s.h, &src);
        if (st == ArtState::Waiting) {
            *later = true;
            return false;
        }
        if (st == ArtState::Ready) {
            px = src.px->data();
            scaleHere = false;
        }
    }
    if (scaleHere) {
        try {
            t_base.resize(size_t(s.w) * s.h * 4);
        } catch (...) {
            return false;
        }
        if (!FillRows(t_base.data(), size_t(s.w) * 4, s.w, s.h, e.rgba->data(), e.artW, e.artH, false))
            return false;
        px = t_base.data();
    }
    if (!safemem::WriteRows(s.map->px, px, s.w, s.h, s.pitch, IsBgra8(s.f))) {
        Skip("staging memory not writable", s.w, s.h, s.f, 1);
        return false;
    }
    s.map->written = true;
    e.hits++;
    e.lastFormat = s.f;
    g_replaced++;
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: replaced %ux%u fmt=%d %s=%016llx with '%s'%s (id %u, hit %llu, dx12, hash us=%lld)", s.w, s.h, (int)s.f,
            e.key.match == AlphaMask ? "mask" : "exact", (unsigned long long)e.key.hash, e.name.c_str(),
            e.scale != 1 ? " at the texture's size" : "", e.id, (unsigned long long)e.hits, us);
    return true;
}

ID3D12Device* Device() { return g_dev.load(std::memory_order_acquire); }

void PrewarmText(uint32_t k);
bool UpscaleReady();

void DropDevice(DWORD waitMs);

// Whether dev is the game's device: the one its swapchain presents with. Until the first present that is the first device
// to upload or view a texture, as the start screen's textures can come earlier. When the game presents with another
// device, the layer lets go of the old one and takes the new one.
bool GameDevice(ID3D12Device* dev)
{
    ID3D12Device* cur = Device();
    ID3D12Device* sc = cg::dx12::SwapchainDevice();
    if (cur) {
        if (cur == dev)
            return true;
        if (sc != dev)
            return false;
        DropDevice(kDropWaitMs);
        if (Device())
            return Device() == dev;
    }
    const bool early = !sc && cg::dx12::AwaitingPresent();
    if (!sc && !early) {
        if (FirstSighting(Fnv(kFnvOffset, "dx12-before-present", 19)))
            Log("texswap: an upload while the game's DX12 device is not known is left as drawn");
        return false;
    }
    if ((!early && sc != dev) || dev->GetDeviceRemovedReason() != S_OK)
        return false;
    ID3D12Device* none = nullptr;
    dev->AddRef();
    if (!g_dev.compare_exchange_strong(none, dev)) {
        dev->Release();
        return none == dev;
    }
    if (g_devGen.load())
        Log("texswap: texture swap on again on the game's new DX12 device");
    else if (early)
        Log("texswap: DX12 device taken before the game's first present");
    if (const uint32_t k = g_prewarmK.exchange(0))
        PrewarmText(k);
    // The helper thread starts and makes the upscale pipeline before the first promotion needs it.
    if (g_cfg.enabled && (g_regCount.load() > 0 || !g_cfg.promote.empty() || HasStreamPacks()))
        UpscaleReady();
    return true;
}

// An UPLOAD buffer holding src scaled to w x h with rows at *pitch. Returns null on success, else the reason.
const char* MakeStaging(uint32_t w, uint32_t h, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb, ID3D12Resource** out,
                        UINT* pitch)
{
    ID3D12Device* dev = Device();
    if (!dev)
        return "no device";
    *pitch = Align256(w * 4);
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = uint64_t(*pitch) * h;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buf = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&buf))) ||
        !buf)
        return "staging buffer creation failed";
    void* map = nullptr;
    const D3D12_RANGE none = {0, 0};
    if (FAILED(buf->Map(0, &none, &map)) || !map) {
        buf->Release();
        return "staging buffer map failed";
    }
    const bool ok = FillRows(static_cast<uint8_t*>(map), *pitch, w, h, src, sw, sh, swapRb);
    buf->Unmap(0, nullptr);
    if (!ok) {
        buf->Release();
        return "art could not be scaled to the image";
    }
    *out = buf;
    return nullptr;
}

const char* CreateCopy(const D3D12_RESOURCE_DESC& game, Own& o)
{
    ID3D12Device* dev = Device();
    if (!dev)
        return "no device";
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = game;
    d.Alignment = 0;
    d.Width = o.w;
    d.Height = o.h;
    ID3D12Resource* res = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&res))) ||
        !res)
        return "HD image creation failed";
    o.res = res;
    return nullptr;
}

void ReleaseSpan(const RingSpan& s);
const char* StageWrite(const Own& o, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb, bool gpuUp, Write* w);
bool UpscaleReady();
ID3D12Resource* UnstageLocked(Write& w);

// Called with g_lock held. Returns the staging buffer when the write could not be queued, for release after unlocking.
ID3D12Resource* QueueLocked(Write&& w)
{
    w.own->target = w.shown;
    ID3D12Resource* drop = nullptr;
    try {
        g_pending.push_back(std::move(w));
    } catch (...) {
        if (w.span.len)
            ReleaseSpan(w.span);
        else
            drop = w.staging;
        w.own->failed = true;
    }
    g_pendingCount = (uint32_t)g_pending.size();
    return drop;
}

// Called with g_lock held. A dropped copy leaves the wait lists, which would otherwise keep it.
void UnlistWaitLocked(const Own* o)
{
    auto drop = [o](std::vector<std::shared_ptr<Own>>& v, std::atomic<uint32_t>& count) {
        v.erase(std::remove_if(v.begin(), v.end(), [o](const std::shared_ptr<Own>& x) { return x.get() == o; }), v.end());
        count = (uint32_t)v.size();
    };
    if (o->listed & kListArt)
        drop(g_waitArt, g_waitArtCount);
    if (o->listed & kListSubmit)
        drop(g_waitSubmit, g_waitSubmitCount);
}

// Called with g_lock held. The next SyncLive looks at o: at the next execute, or once the ready count moves.
void ListWaitLocked(const std::shared_ptr<Own>& o, uint8_t list)
{
    if (o->listed & list)
        return;
    auto& v = list == kListArt ? g_waitArt : g_waitSubmit;
    try {
        v.push_back(o);
    } catch (...) {
        g_syncRetry = true;
        return;
    }
    o->listed |= list;
    (list == kListArt ? g_waitArtCount : g_waitSubmitCount) = (uint32_t)v.size();
}

void ReleaseLater(std::vector<ID3D12Resource*>& v);

void ReleaseAll(std::vector<ID3D12Resource*>& v) { ReleaseLater(v); }

// Called with g_lock held.
void ListLocked(const std::shared_ptr<Own>& o, Tag* tag)
{
    tag->own = o;
    try {
        g_owns.push_back(o);
    } catch (...) {
        tag->own.reset();
    }
    g_ownCount = (uint32_t)g_owns.size();
}

// Called with g_lock held. The copy is no longer used for new views; GPU work already recorded keeps it until it is done.
void DropLocked(const std::shared_ptr<Own>& o, Tag* tag)
{
    o->active = false;
    auto it = std::find(g_owns.begin(), g_owns.end(), o);
    if (it != g_owns.end())
        g_owns.erase(it);
    g_ownCount = (uint32_t)g_owns.size();
    UnlistWaitLocked(o.get());
    if (tag && tag->own == o) {
        tag->own.reset();
        tag->dropped = !o->inPlace;
    }
    if (o->res && !o->inPlace) {
        try {
            g_grave.push_back(o);
        } catch (...) {
            new (std::nothrow) std::shared_ptr<Own>(o);
        }
        g_graveCount = (uint32_t)g_grave.size();
    }
}

// Before its first view a dropped copy leaves the texture vanilla; after it, the copy can only keep its art.
void Unreadable(const std::shared_ptr<Own>& o, Tag* tag, const char* why, uint32_t w, uint32_t h)
{
    bool dropped = false, stale = false;
    {
        Excl lk(&g_lock);
        if (!o->viewBuilt) {
            dropped = o->active;
            DropLocked(o, tag);
        } else if (!o->staleLogged) {
            o->staleLogged = stale = true;
        }
    }
    if (dropped)
        HdNote("HD promotion dropped, texture stays vanilla: unreadable re-upload", why, w, h);
    if (stale)
        Log("texswap: copy of %p (%ux%u) keeps its art after an upload it cannot follow (%s)", o->game, w, h, why);
}

// Called with g_regLock held, t_copy holding the game's pixels. Gives the texture a layer-owned copy at k times its size,
// or records what the game texture shows when it cannot have one.
void Hold(ID3D12Resource* gameRes, Tag* tag, const D3D12_RESOURCE_DESC& dd, DXGI_FORMAT copyFmt, uint32_t k, Entry* hit,
          uint64_t exact, uint64_t mask, const Staged& s, long long us, bool viewed, bool dropped)
{
    const uint32_t w = s.w, h = s.h;
    const char* why = viewed ? "a view of the image existed before the upload"
                      : dropped ? "image was promoted before"
                      : !Plain(dd) ? "image is not a plain sampled texture"
                      : !tag ? "too many textures tracked"
                      : nullptr;
    bool noHd = why != nullptr;
    std::shared_ptr<Own> o;
    if (!why) {
        try {
            o = std::make_shared<Own>();
            o->name = hit ? hit->name : "game pixels";
            if (g_liveBytes.load() + size_t(w) * h * 4 <= MaxLiveBytes())
                o->orig.assign(t_copy.begin(), t_copy.begin() + size_t(w) * h * 4);
        } catch (...) {
            why = "out of memory";
            o.reset();
        }
    }
    const char* hdWhy = nullptr;
    if (o) {
        uint32_t kk = k;
        if (k > 1 && (w * k > kMaxSide || h * k > kMaxSide)) {
            hdWhy = "HD size is over the device's image limit";
            noHd = true;
            kk = 1;
        }
        o->w = w * kk;
        o->h = h * kk;
        o->k = kk;
        o->vkf = s.f;
        o->copyFmt = copyFmt;
        o->content = o->exact = exact;
        o->mask = mask;
        o->game = gameRes;
        o->noHd = noHd;
        const char* cwhy = CreateCopy(dd, *o);
        if (cwhy && kk > 1) {
            hdWhy = cwhy;
            o->w = w;
            o->h = h;
            o->k = kk = 1;
            cwhy = CreateCopy(dd, *o);
        }
        Write wr;
        // Art that only a shrink or an area average fits to the copy comes through SyncLive once the pack worker has it.
        bool artLater = false;
        if (!cwhy && hit && !CheapScale(o->w, o->h, hit->artW, hit->artH)) {
            ArtSrc src;
            artLater = LiveArt(*hit, o->w, o->h, &src) != ArtState::Failed;
        }
        if (!cwhy)
            cwhy = hit && !artLater ? StageWrite(*o, hit->rgba->data(), hit->artW, hit->artH, IsBgra8(s.f), false, &wr)
                                    : StageWrite(*o, t_copy.data(), w, h, false, kk > 1 && UpscaleReady(), &wr);
        if (cwhy) {
            why = cwhy;
            o.reset();
        } else {
            if (hdWhy)
                HdNote(hit ? "HD art not used; shown at the texture's size:" : "HD copy not made; texture stays as uploaded:", hdWhy, w, h);
            if (kk == 1 && hit) {
                bool later;
                WriteHit1x(*hit, s, us, true, &later);
            }
            // Without its game pixels the copy still takes art; only going back to them is not possible.
            if (!o->orig.empty()) {
                g_liveBytes += o->orig.size();
                o->counted = o->orig.size();
            } else
                HdNote("texture cannot go back to its game pixels while the game runs:", "memory limit for remembered textures", w, h);
            ID3D12Resource* drop = nullptr;
            bool lost = false;
            {
                Excl lk(&g_lock);
                if (g_devGen.load() != t_gen) {
                    lost = true;
                    drop = UnstageLocked(wr);
                } else {
                    ListLocked(o, tag);
                    wr.own = o;
                    wr.shown = hit && !artLater ? hit->id : 0;
                    drop = QueueLocked(std::move(wr));
                    if (artLater)
                        ListWaitLocked(o, kListArt);
                }
            }
            if (drop)
                drop->Release();
            if (lost)
                return;
            if (artLater)
                WantArt(*hit, o->w, o->h);
            if (kk > 1) {
                g_promoted++;
                if (hit) {
                    hit->hits++;
                    hit->lastFormat = s.f;
                }
                if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
                    Log("texswap: promoted %ux%u fmt=%d %s=%016llx to %ux%u with '%s' (id %u, dx12, hash us=%lld)", w, h, (int)s.f,
                        hit && hit->key.match == AlphaMask ? "mask" : "exact", (unsigned long long)(hit ? hit->key.hash : exact),
                        o->w, o->h, o->name.c_str(), hit ? hit->id : 0, us);
            }
            return;
        }
    }
    if (k > 1)
        HdNote(hit ? "HD art not used; shown at the texture's size:" : "HD copy not made; texture stays as uploaded:", why, w, h);
    bool later;
    const uint32_t shown = hit && WriteHit1x(*hit, s, us, false, &later) ? hit->id : 0;
    HdNote("texture cannot change while the game runs:", why, w, h);
    if (!tag)
        return;
    try {
        o = std::make_shared<Own>();
    } catch (...) {
        return;
    }
    o->w = w;
    o->h = h;
    o->vkf = s.f;
    o->content = o->exact = exact;
    o->mask = mask;
    o->game = gameRes;
    o->failed = o->noHd = true;
    o->shown = o->target = shown;
    Excl lk(&g_lock);
    if (!tag->own && g_devGen.load() == t_gen)
        ListLocked(o, tag);
}

// Called with g_regLock held, t_copy holding the game's pixels. A copy at k times that shows the game's pixels until
// SyncLive writes the pack's art. False when the texture stays as the game drew it.
bool HoldStream(ID3D12Resource* gameRes, Tag* tag, const D3D12_RESOURCE_DESC& dd, DXGI_FORMAT copyFmt, uint32_t k, Entry* pack,
                uint64_t exact, uint64_t mask, const Staged& s, long long us, bool viewed, bool dropped)
{
    const uint32_t w = s.w, h = s.h;
    const size_t bytes = size_t(w) * h * 4;
    const char* why = viewed ? "a view of the image existed before the upload"
                      : dropped ? "image was promoted before"
                      : !Plain(dd) ? "image is not a plain sampled texture"
                      : !tag ? "too many textures tracked"
                      : k < kMinScale || w * k > kMaxSide || h * k > kMaxSide ? "HD size is over the device's image limit"
                      : !StreamLiveReserve(bytes) ? "memory limit for texture pack textures"
                      : nullptr;
    std::shared_ptr<Own> o;
    if (!why) {
        try {
            o = std::make_shared<Own>();
        } catch (...) {
            StreamLiveRelease(bytes);
            why = "out of memory";
        }
    }
    Write wr;
    if (o) {
        o->stream = true;
        o->counted = bytes;
        try {
            o->name = pack->name;
            o->orig.assign(t_copy.begin(), t_copy.begin() + bytes);
        } catch (...) {
            why = "out of memory";
        }
        o->w = w * k;
        o->h = h * k;
        o->k = k;
        o->vkf = s.f;
        o->copyFmt = copyFmt;
        o->content = o->exact = exact;
        o->mask = mask;
        o->game = gameRes;
        if (!why)
            why = CreateCopy(dd, *o);
        if (!why)
            why = StageWrite(*o, t_copy.data(), w, h, false, UpscaleReady(), &wr);
    }
    if (why) {
        HdNote("texture pack art not used; texture stays as uploaded:", why, w, h);
        return false;
    }
    ID3D12Resource* drop = nullptr;
    {
        Excl lk(&g_lock);
        if (g_devGen.load() != t_gen) {
            drop = UnstageLocked(wr);
            o.reset();
        } else {
            ListLocked(o, tag);
            wr.own = o;
            drop = QueueLocked(std::move(wr));
            ListWaitLocked(o, kListArt);
        }
    }
    if (drop)
        drop->Release();
    if (!o)
        return true;
    g_promoted++;
    WantArt(*pack, o->w, o->h);
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: promoted %ux%u fmt=%d exact=%016llx to %ux%u with '%s', art follows once loaded (id %u, dx12, hash us=%lld)", w,
            h, (int)s.f, (unsigned long long)exact, o->w, o->h, o->name.c_str(), pack->id, us);
    return true;
}

// A re-upload into a texture with a copy; t_copy holds the new pixels. Same content: the copy already shows what the
// registry asks for. Other content after the view exists refreshes it with matching art, else a nearest upscale.
void OwnUpload(const std::shared_ptr<Own>& o, Tag* tag, uint64_t exact, uint64_t mask, const Staged& s, long long us)
{
    const uint32_t w = s.w, h = s.h;
    bool hasRes;
    {
        Excl lk(&g_lock);
        hasRes = o->res != nullptr && !o->inPlace;
    }
    if (!hasRes) {
        if (exact == o->exact) {
            RegLock rl;
            Entry* want = Desired(w, h, s.f, exact, mask);
            bool later;
            const uint32_t shown = want && !IsStream(*want) && WriteHit1x(*want, s, us, false, &later) ? want->id : 0;
            Excl lk(&g_lock);
            o->shown = o->target = shown;
        } else {
            Excl lk(&g_lock);
            DropLocked(o, tag);
        }
        return;
    }
    bool same, viewBuilt, dropped = false;
    uint32_t reuploads;
    {
        Excl lk(&g_lock);
        same = exact == o->content;
        viewBuilt = o->viewBuilt;
        reuploads = o->reuploads;
        if (!same && !viewBuilt) {
            dropped = o->active;
            DropLocked(o, tag);
        }
    }
    if (same) {
        if (o->k == 1) {
            RegLock rl;
            if (Entry* want = Desired(w, h, s.f, exact, mask); want && !IsStream(*want)) {
                bool later;
                WriteHit1x(*want, s, us, true, &later);
            }
        }
        return;
    }
    if (!viewBuilt) {
        if (dropped)
            HdNote("HD promotion dropped, texture stays vanilla:", "uploaded again with other content before its view", w, h);
        return;
    }
    if (reuploads >= kMaxReuploads)
        return Unreadable(o, tag, "re-upload limit reached", w, h);
    RegLock rl;
    Entry* hit = Desired(w, h, s.f, exact, mask);
    // Pack art, and art that only an area average or a shrink fits to the copy, come through SyncLive once the pack
    // worker has them; until then the copy shows the game's pixels.
    Entry* later = hit && (IsStream(*hit) || !CheapScale(o->w, o->h, hit->artW, hit->artH)) ? hit : nullptr;
    if (later && IsStream(*later) && o->k < kMinScale)
        later = nullptr;
    if (hit && (later || IsStream(*hit)))
        hit = nullptr;
    Write wr;
    const char* why = hit ? StageWrite(*o, hit->rgba->data(), hit->artW, hit->artH, IsBgra8(s.f), false, &wr)
                          : StageWrite(*o, t_copy.data(), w, h, false, o->k > 1 && UpscaleReady(), &wr);
    if (why)
        return Unreadable(o, tag, why, w, h);
    ID3D12Resource* drop = nullptr;
    {
        Excl lk(&g_lock);
        o->content = o->exact = exact;
        o->mask = mask;
        o->reuploads++;
        if (o->orig.size() == size_t(w) * h * 4)
            memcpy(o->orig.data(), t_copy.data(), o->orig.size());
        wr.own = o;
        wr.shown = hit ? hit->id : 0;
        drop = QueueLocked(std::move(wr));
        if (later)
            ListWaitLocked(o, kListArt);
    }
    if (drop)
        drop->Release();
    if (later)
        WantArt(*later, o->w, o->h);
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: copy of %p refreshed after a re-upload (exact=%016llx, %s)", o->game, (unsigned long long)exact,
            hit ? hit->name.c_str() : later ? "upscaled game pixels, art follows" : "upscaled game pixels");
}

// ---------------------------------------------------------------- text pages

uint64_t AlignUp(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

// Called with g_resLock held.
void FreeBlockAt(size_t i)
{
    PoolBlock* b = g_blocks[i].get();
    b->heap->Release();
    g_poolBytes -= b->slot * b->slots;
    g_hdBytes = g_poolBytes;
    g_blocks.erase(g_blocks.begin() + i);
    g_tc.blockFrees++;
}

// Called with g_resLock held. Frees empty blocks, all of them or those idle since before `before`.
void FreeEmptyBlocks(ULONGLONG before)
{
    for (size_t i = g_blocks.size(); i-- > 0;)
        if (!g_blocks[i]->used && g_blocks[i]->emptySince <= before)
            FreeBlockAt(i);
}

// Called with g_resLock held. Empty blocks do not count against kPoolMaxBytes: they are freed to make room.
const char* PoolAlloc(ID3D12Device* dev, uint64_t slot, PoolSlot* out, ID3D12Heap** heap, uint64_t* off)
{
    if (!slot)
        return "no memory size for an HD text image";
    PoolBlock* b = nullptr;
    for (auto& x : g_blocks)
        if (x->slot == slot && !x->free.empty()) {
            b = x.get();
            break;
        }
    if (!b) {
        const uint32_t slots = slot >= kPoolBlockTarget ? 1u : (uint32_t)std::min<uint64_t>(64, std::max<uint64_t>(2, kPoolBlockTarget / slot));
        const uint64_t bytes = slot * slots;
        if (g_poolBytes + bytes > kPoolMaxBytes)
            FreeEmptyBlocks(~0ull);
        if (g_poolBytes + bytes > kPoolMaxBytes)
            return "HD text memory limit reached";
        std::unique_ptr<PoolBlock> nb;
        try {
            nb = std::make_unique<PoolBlock>();
            nb->free.reserve(slots);
            g_blocks.reserve(g_blocks.size() + 1);
        } catch (...) {
            return "out of memory";
        }
        D3D12_HEAP_DESC hd = {};
        hd.SizeInBytes = bytes;
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        const int64_t t0 = perf::Now();
        if (FAILED(dev->CreateHeap(&hd, IID_PPV_ARGS(&nb->heap))) || !nb->heap)
            return "HD text memory allocation failed";
        perf::Max(g_tc.allocUs, perf::Since(t0));
        nb->slot = slot;
        nb->slots = slots;
        for (uint32_t i = slots; i-- > 0;)
            nb->free.push_back(i);
        g_poolBytes += bytes;
        g_hdBytes = g_poolBytes;
        b = nb.get();
        g_blocks.push_back(std::move(nb));
        g_tc.blockAllocs++;
    }
    out->block = b;
    out->gen = g_poolGen;
    out->index = b->free.back();
    b->free.pop_back();
    b->used++;
    *heap = b->heap;
    *off = slot * out->index;
    return nullptr;
}

// Called with g_resLock held. A block that empties is kept for reuse until it has been idle IdleMs, or freed at once
// when another empty block of its size is kept.
void PoolFree(PoolSlot& s)
{
    PoolBlock* b = s.block;
    if (!b)
        return;
    s.block = nullptr;
    if (s.gen != g_poolGen)
        return;
    b->free.push_back(s.index);
    b->used--;
    if (b->used)
        return;
    b->emptySince = GetTickCount64();
    g_textIdleWork.store(true, std::memory_order_relaxed);
    size_t self = g_blocks.size();
    bool other = false;
    for (size_t i = 0; i < g_blocks.size(); ++i) {
        const PoolBlock* x = g_blocks[i].get();
        if (x == b)
            self = i;
        else if (x->slot == b->slot && x->used == 0)
            other = true;
    }
    if (other && self < g_blocks.size())
        FreeBlockAt(self);
}

Page::~Page()
{
    if (res)
        res->Release();
    // After a fault the slot stays used; the heap is kept for the session.
    if (slot.block && Take(&g_resLock)) {
        PoolFree(slot);
        ReleaseSRWLockExclusive(&g_resLock);
    }
    if (listed)
        g_tc.freed++;
}

Ring* RingAt(uint32_t idx) { return idx < kMaxRings ? &g_rings[idx] : idx == kLiveRing ? &g_liveRing : nullptr; }

// ---------------------------------------------------------------- helper thread

// An UPLOAD buffer of `size`, mapped. Returns null on success, else the reason.
const char* MakeUpload(ID3D12Device* dev, uint64_t size, ID3D12Resource** out, uint8_t** map)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buf = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&buf))) ||
        !buf)
        return "staging ring creation failed";
    void* m = nullptr;
    const D3D12_RANGE none = {0, 0};
    if (FAILED(buf->Map(0, &none, &m)) || !m) {
        buf->Release();
        return "staging ring map failed";
    }
    *out = buf;
    *map = static_cast<uint8_t*>(m);
    return nullptr;
}

// Scales the game's pixels up into a copy: rows of the copy are written to `scratch` band by band and copied from there.
struct Upscale {
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12Resource* scratch = nullptr;
    bool asked = false, failed = false;
};
// g_resLock.
Upscale& g_up = *new Upscale;
constexpr uint64_t kScratchBytes = uint64_t(4) << 20;

// Root parameters: 0 the constants, 1 the 1x rows, 2 the scratch rows.
const char kUpscaleHlsl[] = R"hlsl(
cbuffer Args : register(b0) { uint srcPitch; uint dstPitch; uint width; uint k; uint row0; uint rows; };
ByteAddressBuffer src : register(t0);
RWByteAddressBuffer dst : register(u0);
[RootSignature("RootConstants(num32BitConstants=6, b0), SRV(t0), UAV(u0)")]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= rows)
        return;
    dst.Store(id.y * dstPitch + id.x * 4, src.Load(((row0 + id.y) / k) * srcPitch + (id.x / k) * 4));
}
)hlsl";

struct HelperJob {
    // Referenced by the job.
    ID3D12Device* dev = nullptr;
    uint32_t gen = 0;
    bool ring = false, upscale = false;
};

// Releases staging and makes the live ring and the upscale pipeline away from the game's threads; each costs 0.1-2 ms
// in the driver. Its mutex is taken last.
struct Helper {
    std::mutex m;
    std::condition_variable cv;
    std::vector<IUnknown*> release;
    std::vector<HelperJob> jobs;
    bool started = false, failed = false;
};
Helper& g_helper = *new Helper;

void MakeLiveRing(ID3D12Device* dev, uint32_t gen)
{
    ID3D12Resource* buf = nullptr;
    uint8_t* map = nullptr;
    const char* why = MakeUpload(dev, kLiveRingBytes, &buf, &map);
    {
        Excl r(&g_resLock);
        Ring& ring = g_liveRing;
        if (Device() == dev && g_devGen.load() == gen && ring.asked && !ring.map) {
            if (why) {
                ring.failed = true;
            } else {
                ring.buf = buf;
                ring.map = map;
                ring.size = kLiveRingBytes;
                ring.head = 0;
                ring.failed = false;
                ring.emptySince = GetTickCount64();
                buf = nullptr;
            }
        }
    }
    if (buf)
        buf->Release();
    if (why)
        Log("texswap: live write staging ring not made (%s); live writes use buffers of their own", why);
}

void MakeUpscale(ID3D12Device* dev, uint32_t gen)
{
    const char* why = nullptr;
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12Resource* scratch = nullptr;
    if (FAILED(cg_D3DCompile(kUpscaleHlsl, sizeof kUpscaleHlsl - 1, "upscale", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code,
                             &errors)) ||
        !code)
        why = "shader compile failed";
    if (Device() != dev || g_devGen.load() != gen) {
        if (code)
            code->Release();
        if (errors)
            errors->Release();
        return;
    }
    if (!why && (FAILED(dev->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&rs))) || !rs))
        why = "root signature creation failed";
    if (!why) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rs;
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))) || !pso)
            why = "pipeline creation failed";
    }
    if (!why) {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = kScratchBytes;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&scratch))) ||
            !scratch)
            why = "scratch buffer creation failed";
    }
    if (code)
        code->Release();
    if (errors)
        errors->Release();
    {
        Excl r(&g_resLock);
        if (Device() == dev && g_devGen.load() == gen && g_up.asked && !g_up.pso) {
            if (why) {
                g_up.failed = true;
            } else {
                g_up.rs = rs;
                g_up.pso = pso;
                g_up.scratch = scratch;
                rs = nullptr;
                pso = nullptr;
                scratch = nullptr;
            }
        }
    }
    for (IUnknown* u : {static_cast<IUnknown*>(rs), static_cast<IUnknown*>(pso), static_cast<IUnknown*>(scratch)})
        if (u)
            u->Release();
    if (why)
        Log("texswap: HD copies of game pixels are made on the CPU (%s)", why);
    else
        Log("texswap: HD copies of game pixels are made on the GPU");
}

void HelperMain()
{
    for (;;) {
        std::vector<IUnknown*> release;
        std::vector<HelperJob> jobs;
        {
            std::unique_lock<std::mutex> lk(g_helper.m);
            g_helper.cv.wait(lk, [] { return !g_helper.release.empty() || !g_helper.jobs.empty(); });
            release.swap(g_helper.release);
            jobs.swap(g_helper.jobs);
        }
        for (IUnknown* u : release)
            u->Release();
        for (const HelperJob& j : jobs) {
            // A job for a dropped device would hold it through the shader compile.
            if (Device() == j.dev && g_devGen.load() == j.gen)
                Run("texture helper", [&] {
                    if (j.ring)
                        MakeLiveRing(j.dev, j.gen);
                    if (j.upscale)
                        MakeUpscale(j.dev, j.gen);
                });
            j.dev->Release();
        }
    }
}

// Called with g_helper.m held.
bool HelperRunning()
{
    if (!g_helper.started && !g_helper.failed) {
        try {
            std::thread(HelperMain).detach();
            g_helper.started = true;
        } catch (...) {
            g_helper.failed = true;
        }
    }
    return g_helper.started;
}

// Releases the buffers on the helper thread, or here when it cannot take them.
void ReleaseLater(std::vector<ID3D12Resource*>& v)
{
    if (v.empty())
        return;
    bool moved = false;
    {
        std::lock_guard<std::mutex> lk(g_helper.m);
        if (HelperRunning()) {
            try {
                g_helper.release.insert(g_helper.release.end(), v.begin(), v.end());
                moved = true;
            } catch (...) {
            }
        }
    }
    if (moved)
        g_helper.cv.notify_one();
    else
        for (ID3D12Resource* r : v)
            r->Release();
    v.clear();
}

// Called with g_resLock held. False when the helper thread cannot take the job.
bool AskHelperLocked(bool ring, bool upscale)
{
    ID3D12Device* dev = Device();
    if (!dev)
        return false;
    dev->AddRef();
    bool queued = false;
    {
        std::lock_guard<std::mutex> lk(g_helper.m);
        if (HelperRunning()) {
            try {
                g_helper.jobs.push_back(HelperJob{dev, g_devGen.load(), ring, upscale});
                queued = true;
            } catch (...) {
            }
        }
    }
    if (queued)
        g_helper.cv.notify_one();
    else
        dev->Release();
    return queued;
}

const char* RingCreate(Ring& r, uint64_t size);
bool RingAllocIn(Ring& r, uint64_t len, RingSpan* out);

// Called with g_resLock held. Null when the live ring is mapped or being made, else why it is not.
const char* LiveRingLocked()
{
    Ring& r = g_liveRing;
    if (r.map)
        return nullptr;
    if (r.failed)
        return "staging ring unavailable";
    if (!r.asked) {
        r.asked = true;
        if (!AskHelperLocked(true, false))
            return RingCreate(r, kLiveRingBytes);
    }
    return nullptr;
}

// True when copies of game pixels can be scaled up on the GPU; the first call asks for the pipeline.
bool UpscaleReady()
{
#ifdef CG_TEST
    if (GpuCopyOff()) {
        if (FirstSighting(Fnv(kFnvOffset, "dx12-cpu-copy", 13)))
            Log("texswap: HD copies of game pixels are made on the CPU (GPU copy off for the test)");
        return false;
    }
#endif
    Excl r(&g_resLock);
    if (g_up.pso)
        return true;
    if (!g_up.asked && !g_up.failed) {
        g_up.asked = true;
        const bool ring = !g_liveRing.asked && !g_liveRing.map && !g_liveRing.failed;
        if (AskHelperLocked(ring, true)) {
            if (ring)
                g_liveRing.asked = true;
        } else {
            g_up.failed = true;
            Log("texswap: HD copies of game pixels are made on the CPU (no helper thread)");
        }
    }
    return false;
}

// Called without g_lock. Staging for a write into o: the live ring when it has room, else a buffer of its own. gpuUp:
// src is the game's pixels at 1x, scaled up on the GPU when they go to the ring.
const char* StageWrite(const Own& o, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb, bool gpuUp, Write* w)
{
    const uint32_t up = gpuUp ? o.k : 1;
    const uint32_t rw = o.w / up, rh = o.h / up;
    const UINT pitch = up > 1 ? rw * 4 : Align256(o.w * 4);
    const uint64_t bytes = uint64_t(pitch) * rh;
    {
        ResUse use;
        RingSpan span;
        uint8_t* map = nullptr;
        {
            Excl r(&g_resLock);
            if (!LiveRingLocked() && g_liveRing.map &&
                RingAllocIn(g_liveRing, AlignUp(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT), &span)) {
                span.ring = kLiveRing;
                g_liveRing.live.back().first.ring = kLiveRing;
                map = g_liveRing.map + span.off;
                g_resUsers++;
                use.on = true;
            }
        }
        if (map) {
            if (!FillRows(map, pitch, rw, rh, src, sw, sh, swapRb)) {
                ReleaseSpan(span);
                return "art could not be scaled to the image";
            }
            w->staging = span.buf;
            w->span = span;
            w->pitch = pitch;
            w->up = up;
            return nullptr;
        }
    }
    w->up = 1;
    return MakeStaging(o.w, o.h, src, sw, sh, swapRb, &w->staging, &w->pitch);
}

// Called with g_lock held, for a write that never went out.
ID3D12Resource* UnstageLocked(Write& w)
{
    if (w.span.len) {
        ReleaseSpan(w.span);
        return nullptr;
    }
    return w.staging;
}

// Called with g_resLock held.
const char* RingCreate(Ring& r, uint64_t size)
{
    if (r.map)
        return nullptr;
    if (r.failed)
        return "staging ring unavailable";
    ID3D12Device* dev = Device();
    if (!dev)
        return "no device";
    r.failed = true;
    if (const char* why = MakeUpload(dev, size, &r.buf, &r.map)) {
        r.buf = nullptr;
        r.map = nullptr;
        return why;
    }
    r.size = size;
    r.failed = false;
    r.emptySince = GetTickCount64();
    return nullptr;
}

// Called with g_resLock held.
const char* RingInit(uint32_t idx)
{
    Ring& r = g_rings[idx];
    if (r.map)
        return nullptr;
    const int64_t t0 = perf::Now();
    if (const char* why = RingCreate(r, RingBytes()))
        return why;
    g_textIdleWork.store(true, std::memory_order_relaxed);
    g_tc.ringInits++;
    perf::Max(g_tc.allocUs, perf::Since(t0));
    return nullptr;
}

// Called with g_resLock held; no span of r is live.
void RingDestroy(Ring& r)
{
    if (r.buf) {
        r.buf->Unmap(0, nullptr);
        r.buf->Release();
    }
    // Span ids stay unique across rings made again, so a late release of an old span frees nothing.
    const uint64_t next = r.nextId;
    r = Ring{};
    r.nextId = next;
}

// Called with g_resLock held. Spans are handed out in order and released in any order; space is reused oldest first.
bool RingAllocIn(Ring& r, uint64_t len, RingSpan* out)
{
    if (!r.map || !len || len > r.size)
        return false;
    uint64_t off;
    if (r.live.empty()) {
        off = 0;
    } else {
        const uint64_t tail = r.live.front().first.off;
        if (r.head > tail)
            off = r.head + len <= r.size ? r.head : (len < tail ? 0 : r.size);
        else
            off = r.head + len < tail ? r.head : r.size;
        if (off == r.size)
            return false;
    }
    const RingSpan s{r.buf, off, len, r.nextId, 0};
    try {
        r.live.emplace_back(s, false);
    } catch (...) {
        return false;
    }
    g_tc.ringBytes += len;
    *out = s;
    r.nextId++;
    r.head = off + len;
    return true;
}

// Called with g_resLock held. Tries the rings in order and adds one while under kMaxRings. Copy sources are 512-aligned.
const char* RingAlloc(uint64_t len, RingSpan* out)
{
    len = AlignUp(len, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    for (uint32_t i = 0; i < kMaxRings; ++i) {
        Ring& r = g_rings[i];
        if (!r.map) {
            if (const char* why = RingInit(i))
                return i == 0 ? why : "staging ring full";
        }
        if (RingAllocIn(r, len, out)) {
            out->ring = i;
            r.live.back().first.ring = i;
            return nullptr;
        }
    }
    return "staging ring full";
}

// Called with g_resLock held.
void RingRelease(const RingSpan& s)
{
    Ring* rp = RingAt(s.ring);
    if (!s.len || !rp || s.buf != rp->buf)
        return;
    Ring& r = *rp;
    for (auto& e : r.live)
        if (e.first.id == s.id) {
            e.second = true;
            break;
        }
    while (!r.live.empty() && r.live.front().second)
        r.live.pop_front();
    if (r.live.empty()) {
        r.head = 0;
        r.emptySince = GetTickCount64();
        if (s.ring != kLiveRing)
            g_textIdleWork.store(true, std::memory_order_relaxed);
    }
}

void ReleaseSpan(const RingSpan& s)
{
    if (!s.len)
        return;
    Excl r(&g_resLock);
    RingRelease(s);
}

// Called with g_resLock held. Releases idle empty blocks and idle extra rings.
void TrimTextResLocked()
{
    const ULONGLONG now = GetTickCount64();
    if (now < g_textTrimAt)
        return;
    g_textTrimAt = now + TrimEveryMs();
    if (now > IdleMs())
        FreeEmptyBlocks(now - IdleMs());
    for (uint32_t i = 1; i < kMaxRings; ++i) {
        Ring& r = g_rings[i];
        if (r.map && r.live.empty() && now - r.emptySince >= IdleMs())
            RingDestroy(r);
    }
    bool left = false;
    for (const auto& b : g_blocks)
        left = left || !b->used;
    for (uint32_t i = 1; i < kMaxRings && !left; ++i)
        left = g_rings[i].map != nullptr;
    g_textIdleWork.store(left, std::memory_order_relaxed);
}

// Called with g_resLock held. The list is closed, so every use starts with a reset.
bool AddTextSlotLocked(ID3D12Device* dev)
{
    const int64_t t0 = perf::Now();
    TextSlot t;
    try {
        g_textSlots.reserve(g_textSlots.size() + 1);
    } catch (...) {
        return false;
    }
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&t.alloc))) || !t.alloc ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, t.alloc, nullptr, IID_PPV_ARGS(&t.list))) || !t.list ||
        FAILED(t.list->Close())) {
        if (t.list)
            t.list->Release();
        if (t.alloc)
            t.alloc->Release();
        return false;
    }
    g_textSlots.push_back(t);
    g_tc.slotAdds++;
    perf::Max(g_tc.allocUs, perf::Since(t0));
    return true;
}

// A new page needs a text slot to exist, so its first write never waits on an allocation.
bool ReserveTextSlot()
{
    ID3D12Device* dev = Device();
    if (!dev)
        return false;
    Excl r(&g_resLock);
    return !g_textSlots.empty() || AddTextSlotLocked(dev);
}

// Requirements of an HD page the size of the client's text pages, for a pool block made ahead of them.
uint64_t PageSlotBytes(ID3D12Device* dev, const D3D12_RESOURCE_DESC& d)
{
    const D3D12_RESOURCE_ALLOCATION_INFO ai = dev->GetResourceAllocationInfo(0, 1, &d);
    if (ai.SizeInBytes == UINT64_MAX || !ai.SizeInBytes)
        return 0;
    return AlignUp(ai.SizeInBytes, ai.Alignment ? ai.Alignment : 1);
}

D3D12_RESOURCE_DESC PageDesc(const D3D12_RESOURCE_DESC& game, uint32_t w, uint32_t h)
{
    D3D12_RESOURCE_DESC d = game;
    d.Alignment = 0;
    d.Width = w;
    d.Height = h;
    return d;
}

// Returns null on success, else the reason; leaves partial objects in p for its destructor.
const char* CreatePage(const D3D12_RESOURCE_DESC& game, Page& p)
{
    ID3D12Device* dev = Device();
    if (!dev)
        return "no device";
    const D3D12_RESOURCE_DESC d = PageDesc(game, textpage::kPageW * p.k, p.h * p.k);
    const uint64_t slot = PageSlotBytes(dev, d);
    ID3D12Heap* heap = nullptr;
    uint64_t off = 0;
    ResUse use;
    {
        Excl r(&g_resLock);
        if (const char* why = PoolAlloc(dev, slot, &p.slot, &heap, &off))
            return why;
        g_resUsers++;
        use.on = true;
    }
    if (FAILED(dev->CreatePlacedResource(heap, off, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&p.res))) || !p.res) {
        p.res = nullptr;
        return "HD text image creation failed";
    }
    return nullptr;
}

// Makes the staging ring, a text slot and pool blocks for 128x128 and 128x512 pages before the first page, so no page
// pays for them. Unused blocks go with the idle trim.
void PrewarmText(uint32_t k)
{
    Excl ex(&g_execLock);
    ID3D12Device* dev = Device();
    if (!dev)
        return;
    g_lastK = k;
    const int64_t t0 = perf::Now();
    {
        Excl r(&g_resLock);
        if (!g_rings[0].map && !g_rings[0].failed)
            RingInit(0);
    }
    ReserveTextSlot();
    D3D12_RESOURCE_DESC game = {};
    game.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    game.DepthOrArraySize = 1;
    game.MipLevels = 1;
    game.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    game.SampleDesc.Count = 1;
    for (const uint32_t h : {128u, textpage::kMaxPageH}) {
        const uint64_t slot = PageSlotBytes(dev, PageDesc(game, textpage::kPageW * k, h * k));
        Excl r(&g_resLock);
        PoolSlot ps;
        ID3D12Heap* heap = nullptr;
        uint64_t off = 0;
        if (!PoolAlloc(dev, slot, &ps, &heap, &off))
            PoolFree(ps);
    }
    Log("texswap: text resources ready at %ux in %llu us (dx12)", k, (unsigned long long)perf::Since(t0));
}

// Called with g_lock held, when no game texture uses p any more. Queued writes of p are dropped at the next pump.
void UnlistPageLocked(const std::shared_ptr<Page>& p)
{
    p->dead.store(true);
    g_pages.erase(p.get());
    if (p->key) {
        auto it = g_byContent.find(p->key);
        if (it != g_byContent.end() && it->second == p.get())
            g_byContent.erase(it);
        p->key = 0;
    }
    g_levelBytes -= std::min(g_levelBytes, p->levels.size());
    g_pageCount = (uint32_t)g_pages.size();
}

// Called with g_lock held; p is unlisted. Kept for the session when it cannot be queued for freeing.
void BuryPageLocked(const std::shared_ptr<Page>& p)
{
    try {
        g_textDead.push_back(p);
    } catch (...) {
        new (std::nothrow) std::shared_ptr<Page>(p);
    }
    g_textDeadCount = (uint32_t)g_textDead.size();
}

int64_t TextSpent(const LARGE_INTEGER& t0)
{
    const int64_t us = MicrosSince(t0);
    g_textFrameUs += us;
    int64_t prev = g_tc.slowestUs.load(std::memory_order_relaxed);
    while (us > prev && !g_tc.slowestUs.compare_exchange_weak(prev, us)) {
    }
    perf::Max(g_tc.minuteSlowestUs, us > 0 ? (uint64_t)us : 0);
    return us;
}

// A composed page waiting for the next text list. first: the page has never been written; blank: the span ends with
// one line block of the background, copied to every empty line.
struct TextWrite {
    std::shared_ptr<Page> page;
    RingSpan span;
    uint32_t lines[textpage::kMaxLines];
    uint32_t blocks = 0;
    uint64_t look = 0;
    bool first = false, blank = false;
};

// Text ops in flight: spans and pages a submitted text list uses. Under g_execLock.
struct TextOp {
    uint64_t value = 0;
    std::vector<RingSpan> spans;
    std::vector<std::shared_ptr<Page>> pages;
};
auto& g_textOps = *new std::vector<TextOp>;
std::atomic<uint32_t> g_textOpCount{0};
// Under g_lock.
auto& g_textQueue = *new std::vector<TextWrite>;

// Called with g_execLock held.
void RetireText(uint64_t done)
{
    for (size_t i = 0; i < g_textOps.size();) {
        if (g_textOps[i].value > done) {
            ++i;
            continue;
        }
        {
            Excl r(&g_resLock);
            for (auto& s : g_textOps[i].spans)
                RingRelease(s);
        }
        g_textOps.erase(g_textOps.begin() + i);
    }
    g_textOpCount = (uint32_t)g_textOps.size();
}

void TryRetireText()
{
    if (!TryAcquireSRWLockExclusive(&g_execLock))
        return;
    if (g_fence)
        RetireText(g_fence->GetCompletedValue());
    ReleaseSRWLockExclusive(&g_execLock);
}

// Composes p with cfg into a new ring span. False when the rings are full. canPoll: the caller holds no lock, so
// finished text lists may be retired (without waiting) to free ring space.
bool ComposeWrite(const TextCfg* cfg, const std::shared_ptr<Page>& p, bool first, TextWrite* w, bool canPoll,
                  textpage::Counts* counts = nullptr, bool quick = false)
{
    const uint32_t used = textpage::UsedLines(p->levels.data(), p->h);
    const bool blank = first && used < p->h / textpage::kCellH;
    const uint64_t block = textpage::LineBytes(p->k);
    const uint64_t len = uint64_t((used ? used : 1) + (blank ? 1 : 0)) * block;
    uint8_t* map = nullptr;
    ResUse use;
    for (int attempt = 0; attempt < 2 && !map; ++attempt) {
        {
            Excl r(&g_resLock);
            if (!RingAlloc(len, &w->span)) {
                map = g_rings[w->span.ring].map;
                g_resUsers++;
                use.on = true;
            }
        }
        if (map || !canPoll || attempt)
            break;
        TryRetireText();
    }
    if (!map) {
        g_tc.ringFull++;
        return false;
    }
    const bool bgra = IsBgra8(p->vkf);
    const textpage::Font* font = cfg ? cfg->font.get() : nullptr;
    const textpage::Glyphs* glyphs = !quick && cfg && cfg->mode == TextGlyphs ? cfg->glyphs.get() : nullptr;
    uint8_t* dst = map + w->span.off;
    w->blocks = textpage::Compose(p->pal, font, glyphs, p->levels.data(), p->h, p->k, bgra, dst, w->lines, counts);
    if (blank) {
        // A row built in cached memory, then copied: the ring is write-combined.
        const uint32_t rowTexels = textpage::kPageW * p->k;
        uint32_t row[textpage::kPageW * textpage::kMaxScale];
        const uint32_t bg = bgra ? textpage::SwapRb(p->pal[0]) : p->pal[0];
        for (uint32_t x = 0; x < rowTexels; ++x)
            row[x] = bg;
        uint8_t* out = dst + uint64_t(w->blocks) * block;
        for (uint32_t y = 0; y < textpage::kCellH * p->k; ++y)
            memcpy(out + size_t(y) * rowTexels * 4, row, size_t(rowTexels) * 4);
    }
    w->page = p;
    w->first = first;
    w->blank = blank;
    // Look 0 matches no published look, so the sweep recomposes a quick write.
    w->look = cfg && !quick ? cfg->look : 0;
    return true;
}

enum class TextResult { NotText, Done };

thread_local std::vector<uint8_t> t_levels;

// A 128-wide upload while text pages are on, or a re-upload of a texture shown through a page. Called with no lock held;
// t_copy is free to use. Pages are read rows-first: a texture that is not text costs about 4 KB of reads.
TextResult InspectText(ID3D12Resource* gameRes, Tag* tag, const D3D12_RESOURCE_DESC& dd, DXGI_FORMAT copyFmt, const Staged& s,
                       const std::shared_ptr<Page>& existing, bool viewed)
{
    using namespace textpage;
    const auto cfg = TextSnapshot();
    const bool bgra = IsBgra8(s.f);
    const size_t rowBytes = size_t(kPageW) * 4, bytes = rowBytes * s.h;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    try {
        if (t_copy.size() < bytes)
            t_copy.resize(bytes);
        if (t_levels.size() < size_t(kPageW) * s.h)
            t_levels.resize(size_t(kPageW) * kMaxPageH);
    } catch (...) {
        return TextResult::NotText;
    }

    if (existing) {
        // The client never re-uploads a cached page; this only keeps a stale HD page from showing other text.
        bool same = existing->h == s.h && safemem::CopyRows(t_copy.data(), s.map->px, s.h, rowBytes, rowBytes, s.pitch);
        for (size_t i = 0; same && i < size_t(kPageW) * s.h; ++i) {
            uint32_t v;
            memcpy(&v, t_copy.data() + i * 4, 4);
            const uint32_t want = existing->pal[existing->levels[i]];
            same = v == (bgra ? SwapRb(want) : want);
        }
        TextSpent(t0);
        if (same)
            return TextResult::Done;
        bool kept = false;
        {
            Excl lk(&g_lock);
            if (tag->page == existing) {
                if (viewed) {
                    kept = true;
                } else {
                    if (existing->games)
                        existing->games--;
                    if (!existing->games && !existing->dead) {
                        UnlistPageLocked(existing);
                        BuryPageLocked(existing);
                    }
                    tag->page.reset();
                }
            }
        }
        if (kept && FirstSighting(Fnv(kFnvOffset, "text-reupload", 13)))
            Log("texswap: a text page was uploaded again after its view; its HD image keeps the earlier text");
        return TextResult::Done;
    }

    if (!cfg || !cfg->font || cfg->mode == TextOff)
        return TextResult::NotText;
    const Font& font = *cfg->font;
    g_tc.seen++;
    const int64_t spent = g_textFrameUs.load(std::memory_order_relaxed);
    if (spent >= kTextFrameCapUs) {
        g_tc.budget++;
        g_tc.vanilla++;
        return TextResult::NotText;
    }
    const bool quick = spent >= TextBudgetUs() && cfg->mode == TextGlyphs;
    const uint32_t probe = std::min<uint32_t>(8, s.h);
    uint8_t* levels = t_levels.data();
    if (!safemem::CopyRows(t_copy.data(), s.map->px, probe, rowBytes, rowBytes, s.pitch) ||
        !ToLevels(font, t_copy.data(), probe, bgra, levels) ||
        (s.h > probe && (!safemem::CopyRows(t_copy.data() + probe * rowBytes, s.map->px + probe * s.pitch, s.h - probe, rowBytes,
                                            rowBytes, s.pitch) ||
                         !ToLevels(font, t_copy.data() + probe * rowBytes, s.h - probe, bgra, levels + size_t(probe) * kPageW)))) {
        g_tc.notText++;
        TextSpent(t0);
        return TextResult::NotText;
    }
    g_tc.text++;
    perf::Max(g_tc.readUs, (uint64_t)MicrosSince(t0));
    const uint32_t used = UsedLines(levels, s.h);
    if (!used) {
        // A blank page looks the same either way.
        g_tc.blank++;
        TextSpent(t0);
        return TextResult::Done;
    }
    if (cfg->mode == TextCount) {
        const Counts c = Decode(font, levels, s.h);
        g_tc.glyphs += c.glyphs;
        g_tc.unknown += c.unknown;
        TextSpent(t0);
        return TextResult::Done;
    }

    const uint32_t k = cfg->k;
    auto vanilla = [&](const char* why) {
        TextNote(why);
        g_tc.vanilla++;
        TextSpent(t0);
        return TextResult::Done;
    };
    if (!tag)
        return vanilla("too many textures tracked");
    if (viewed)
        return vanilla("a view of the image existed before the upload");
    if (s.f != kFmtRgba8 && s.f != kFmtBgra8)
        return vanilla("format is not 8-bit UNORM RGBA or BGRA");
    if (!Plain(dd))
        return vanilla("image is not a plain sampled texture");
    if (kPageW * k > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || s.h * k > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return vanilla("HD size is over the device's image limit");

    const size_t levelBytes = size_t(kPageW) * s.h;
    const uint32_t descFmt = (uint32_t)dd.Format, descFlags = (uint32_t)dd.Flags;
    uint64_t key = Fnv(kFnvOffset, levels, levelBytes);
    key = Fnv(key, &s.h, 4);
    key = Fnv(key, &k, 4);
    key = Fnv(key, &s.f, 4);
    key = Fnv(key, &descFmt, 4);
    key = Fnv(key, &descFlags, 4);
    key = Fnv(key, font.pal, sizeof font.pal);
    bool shared = false;
    {
        Excl lk(&g_lock);
        auto it = g_byContent.find(key);
        auto pi = it != g_byContent.end() ? g_pages.find(it->second) : g_pages.end();
        if (pi != g_pages.end()) {
            const std::shared_ptr<Page>& p = pi->second;
            if (!p->dead && p->k == k && p->h == s.h && p->vkf == s.f && p->descFmt == dd.Format && p->descFlags == dd.Flags &&
                memcmp(p->pal, font.pal, sizeof p->pal) == 0 && memcmp(p->levels.data(), levels, levelBytes) == 0 && !tag->viewed &&
                !tag->page) {
                tag->page = p;
                p->games++;
                shared = true;
            }
        }
    }
    if (shared) {
        g_tc.shared++;
        TextSpent(t0);
        return TextResult::Done;
    }

    std::shared_ptr<Page> p;
    try {
        p = std::make_shared<Page>();
        p->levels.assign(levels, levels + levelBytes);
    } catch (...) {
        return vanilla("out of memory");
    }
    p->h = s.h;
    p->k = k;
    p->vkf = s.f;
    p->copyFmt = copyFmt;
    p->descFmt = dd.Format;
    p->descFlags = dd.Flags;
    memcpy(p->pal, font.pal, sizeof p->pal);
    {
        Excl lk(&g_lock);
        if (g_levelBytes + levelBytes > kTextLevelBytes)
            return vanilla("memory limit for text pages reached");
    }
    // The view made next is built on the page, so its first write must be able to go out at the next submit.
    int64_t phase = perf::Now();
    if (!ReserveTextSlot())
        return vanilla("no layer command list for text writes yet");
    perf::Max(g_tc.slotUs, perf::Since(phase));
    TextWrite w;
    Counts c;
    phase = perf::Now();
    if (!ComposeWrite(cfg.get(), p, true, &w, true, &c, quick))
        return vanilla("staging ring full");
    perf::Max(g_tc.composeUs, perf::Since(phase));
    phase = perf::Now();
    const char* why = CreatePage(dd, *p);
    perf::Max(g_tc.imageUs, perf::Since(phase));
    if (!why) {
        Excl lk(&g_lock);
        if (tag->viewed || tag->page)
            why = "the image changed while its HD copy was made";
        else if (g_devGen.load() != t_gen)
            why = "the game's device changed while its HD copy was made";
        else
            try {
                g_textQueue.push_back(w);
                try {
                    g_pages.emplace(p.get(), p);
                } catch (...) {
                    g_textQueue.pop_back();
                    throw;
                }
            } catch (...) {
                why = "out of memory";
            }
        if (!why) {
            tag->page = p;
            p->listed = true;
            p->games = 1;
            p->queued = true;
            try {
                if (g_byContent.emplace(key, p.get()).second)
                    p->key = key;
            } catch (...) {
            }
            g_levelBytes += levelBytes;
            g_pageCount = (uint32_t)g_pages.size();
            g_textQueued = (uint32_t)g_textQueue.size();
        }
    }
    if (why) {
        ReleaseSpan(w.span);
        return vanilla(why);
    }
    g_tc.glyphs += c.glyphs;
    g_tc.unknown += c.unknown;
    g_tc.promoted++;
    if (quick) {
        g_tc.quick++;
        g_textRetry = true;
    }
    TextSpent(t0);
    return TextResult::Done;
}

// Runs after the game's copy is recorded: wgpu has filled the staging buffer and unmapped it, and the GPU reads it only
// at the later ExecuteCommandLists.
void Inspect(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src,
             const D3D12_BOX* box)
{
    const bool log = g_cfg.log;
    const bool swap = g_cfg.enabled && (g_regCount.load(std::memory_order_relaxed) > 0 || !g_cfg.promote.empty() || HasStreamPacks());
    const bool known = g_cfg.enabled && g_ownCount.load(std::memory_order_relaxed) > 0;
    const bool text = g_cfg.enabled && g_textActive.load(std::memory_order_relaxed);
    const bool textKnown = g_cfg.enabled && g_pageCount.load(std::memory_order_relaxed) > 0;
    if (!log && !swap && !known && !text && !textKnown)
        return;
    if (!dst || !src || !dst->pResource || !src->pResource || dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        src->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        return;
    ID3D12Resource* gameRes = dst->pResource;
    const D3D12_RESOURCE_DESC dd = gameRes->GetDesc();
#ifdef CG_TEST
    // CHAOSGATE_TEXSWAP_TEST_FAULT: a 32x32 upload faults with every lock taken.
    if (g_cfg.fault && dd.Width == 32 && dd.Height == 32) {
        AcquireSRWLockExclusive(&g_lock);
        AcquireSRWLockExclusive(&g_resLock);
        g_regLock.lock();
        *static_cast<volatile int*>(nullptr) = 0;
    }
#endif
    if (dd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return;
    ID3D12Device* rd = nullptr;
    if (FAILED(gameRes->GetDevice(IID_PPV_ARGS(&rd))) || !rd)
        return;
    const bool game = GameDevice(rd);
    t_gen = g_devGen.load();
    const bool still = Device() == rd;
    rd->Release();
    if (!game || !still)
        return;
    g_uploads++;

    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = src->PlacedFootprint;
    const uint32_t f = VkFormatOf(fp.Footprint.Format);
    const uint32_t w = (uint32_t)dd.Width, h = dd.Height;
    TagRef tag;
    tag.t = FindTag(gameRes);
    std::shared_ptr<Own> own;
    std::shared_ptr<Page> page;
    uint32_t uploads = 1, misses = 0;
    bool viewed = false, dropped = false;
    if (tag.t) {
        Excl lk(&g_lock);
        if (tag.t->own && tag.t->own->active)
            own = tag.t->own;
        if (textKnown && tag.t->page && !tag.t->page->dead)
            page = tag.t->page;
        uploads = ++tag.t->uploads;
        misses = tag.t->misses;
        viewed = tag.t->viewed;
        dropped = tag.t->dropped;
    }
    auto fail = [&](const char* why) {
        if (own)
            Unreadable(own, tag.t, why, w, h);
        Skip(why, w, h, f, 1);
    };
    if (dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.SampleDesc.Count != 1)
        return fail("not a plain 2D image");
    if (dd.MipLevels != 1 || dd.DepthOrArraySize != 1)
        return fail("mipmapped or layered");
    if (dst->SubresourceIndex != 0 || x || y || z || fp.Footprint.Width != w || fp.Footprint.Height != h || fp.Footprint.Depth != 1 ||
        (box && (box->left || box->top || box->front || box->right != w || box->bottom != h || box->back != 1)))
        return fail("partial update");
    const uint32_t bpp = f ? BytesPerTexel(f) : 0;
    if (!bpp)
        return fail("format not hashed");
    D3D12_HEAP_PROPERTIES hp = {};
    D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE;
    if (FAILED(src->pResource->GetHeapProperties(&hp, &hf)) || !CpuReadable(hp))
        return fail("source not host-mapped");
    if (w == 0 || h == 0 || w > 16384 || h > 16384)
        return fail("bad extent");
    const size_t rowBytes = size_t(w) * bpp, pitch = fp.Footprint.RowPitch;
    if (pitch < rowBytes)
        return fail("bad row length");
    const uint64_t span = uint64_t(pitch) * (h - 1) + rowBytes;
    const D3D12_RESOURCE_DESC sd = src->pResource->GetDesc();
    if (sd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || fp.Offset > sd.Width || span > sd.Width - fp.Offset)
        return fail("copy outside the buffer");
    if (own && bpp != 4)
        return fail("format not hashed");

    Mapped map;
    if (page || (text && !own && w == textpage::kPageW && h % textpage::kCellH == 0 && h >= textpage::kCellH &&
                 h <= textpage::kMaxPageH && bpp == 4 && (IsRgba8(f) || IsBgra8(f)))) {
        if (!tag.t) {
            tag.t = AttachTag(gameRes);
            if (tag.t) {
                Excl lk(&g_lock);
                tag.t->uploads = 1;
            }
        }
        if (!MapSource(src->pResource, fp.Offset, span, &map))
            return fail("source not mappable");
        const Staged staged{&map, pitch, w, h, f};
        if (InspectText(gameRes, tag.t, dd, fp.Footprint.Format, staged, page, viewed) == TextResult::Done)
            return;
    }

    const size_t prefixBytes = PrefixBytes(rowBytes, h);
    Wants wants;
    if (swap && !own) {
        RegLock rl;
        CollectWants(w, h, f, prefixBytes, &wants);
    }
    if ((wants.exact || wants.mask) && misses >= kMaxMisses)
        wants.exact = wants.mask = false;
    if (!tag.t && (log || wants.exact || wants.mask)) {
        tag.t = AttachTag(gameRes);
        if (tag.t) {
            Excl lk(&g_lock);
            tag.t->uploads = 1;
        }
    }
    const bool logThis = !own && log && uploads <= kStreamedAfter && !g_logFull.load(std::memory_order_relaxed) && w <= kMaxLogSide &&
                         h <= kMaxLogSide && rowBytes * h <= kMaxHashBytes && WidthOpen(w);
    if (!own && log && uploads == kStreamedAfter + 1 && FirstSighting(Fnv(kFnvOffset, &gameRes, sizeof(gameRes))))
        Log("texswap: image %p (%ux%u fmt=%d) is uploaded often; no longer hashed for the log", (void*)gameRes, w, h, (int)f);
    if (!logThis && !wants.exact && !wants.mask && !own)
        return;

    const size_t bytes = rowBytes * h;
    if (bytes > kMaxHashBytes)
        return fail("too large to hash");
    const int64_t t0 = perf::Now();
    try {
        if (t_copy.size() < bytes)
            t_copy.resize(bytes);
    } catch (...) {
        return fail("out of memory");
    }
    if (!map.px && !MapSource(src->pResource, fp.Offset, span, &map))
        return fail("source not mappable");
    auto countMiss = [&] {
        bool last = false;
        if (tag.t) {
            Excl lk(&g_lock);
            last = ++tag.t->misses == kMaxMisses;
        }
        if (last && log)
            Log("texswap: image %p (%ux%u) matched no key %u times; no longer checked", (void*)gameRes, w, h, kMaxMisses);
    };
    const bool exactOnly = wants.exact && !wants.mask && !logThis && !own;
    if (exactOnly && wants.prefixKnown && (wants.prefixCount || wants.streamPrefix)) {
        const uint32_t rows = (uint32_t)(prefixBytes / rowBytes);
        if (safemem::CopyRows(t_copy.data(), map.px, rows, rowBytes, rowBytes, pitch)) {
            const uint64_t state = Fnv(kFnvOffset, t_copy.data(), prefixBytes);
            bool possible = false;
            for (size_t i = 0; i < wants.prefixCount && !possible; ++i)
                possible = wants.prefixStates[i] == state;
            if (!possible && wants.streamPrefix) {
                RegLock rl;
                possible = StreamPrefixPossible(w, h, state);
            }
            if (!possible) {
                perf::prefixRejects.fetch_add(1, std::memory_order_relaxed);
                if (FirstSighting(Fnv(kFnvOffset, "prefix", 6)))
                    Log("texswap: an upload of %ux%u was ruled out by its first rows; matches still get the full hash", w, h);
                countMiss();
                return;
            }
        }
    }
    if (!safemem::CopyRows(t_copy.data(), map.px, h, rowBytes, rowBytes, pitch))
        return fail("staging memory unreadable");
    const int64_t t1 = perf::Now();
    uint64_t exact = 0, mask = 0, prefixState = 0;
    const bool maskNow = bpp == 4 && (wants.mask || logThis || own);
    const bool maskDone = maskNow || bpp != 4;
    HashCopy(t_copy.data(), bytes, prefixBytes, maskNow, &exact, &mask, &prefixState);
    const int64_t t2 = perf::Now();
    perf::hashCopy.Add(perf::Us(t0, t1));
    perf::hashFnv.Add(perf::Us(t1, t2));
    const long long us = (long long)perf::Us(t0, t2);
    const Staged staged{&map, pitch, w, h, f};

    if (own)
        return OwnUpload(own, tag.t, exact, mask, staged, us);
    if (logThis)
        LogUpload(w, h, f, exact, mask, pitch, (uint32_t)hp.Type | ((uint32_t)hp.CPUPageProperty << 4), us, (void*)gameRes, uploads,
                  bytes, bpp);
    if (!wants.exact && !wants.mask)
        return;

    RegLock rl;
    const MatchResult m = MatchLocked(w, h, f, exact, &mask, maskDone, bytes, prefixBytes, prefixState);
    if (!m.matched) {
        countMiss();
        return;
    }
    if (bpp != 4)
        return;
    const uint32_t k = HdScale(m.promoteScale, m.hit);
    if (m.hit && IsStream(*m.hit)) {
        if (!HoldStream(gameRes, tag.t, dd, fp.Footprint.Format, k, m.hit, exact, mask, staged, us, viewed, dropped))
            countMiss();
        return;
    }
    Hold(gameRes, tag.t, dd, fp.Footprint.Format, k, m.hit, exact, mask, staged, us, viewed, dropped);
}

// fmt: the format the layer writes the copy in.
bool ViewFits(const D3D12_SHADER_RESOURCE_VIEW_DESC* vd, DXGI_FORMAT fmt)
{
    return !vd || (vd->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && vd->Format == fmt && vd->Texture2D.MostDetailedMip == 0 &&
                   (vd->Texture2D.MipLevels == 1 || vd->Texture2D.MipLevels == UINT(-1)) && vd->Texture2D.PlaneSlice == 0 &&
                   vd->Texture2D.ResourceMinLODClamp == 0.0f);
}

// The resource a view of res is built on: the layer's copy, with a reference the caller releases, when it has one; else res
// itself. The reference keeps the copy alive if the device is lost before the view is made.
ID3D12Resource* ViewTarget(ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* vd)
{
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    if (!Plain(d))
        return res;
    TagRef tag;
    tag.t = FindTag(res);
    if (!tag.t) {
        tag.t = AttachTag(res);
        if (tag.t) {
            Excl lk(&g_lock);
            tag.t->viewed = true;
        }
        return res;
    }
    const char* why = nullptr;
    {
        Excl lk(&g_lock);
        const std::shared_ptr<Page>& p = tag.t->page;
        if (p && !p->dead && p->res) {
            tag.t->viewed = true;
            if (p->stuck && !p->uploaded) {
                why = "the copy's first write could not be sent";
            } else if (ViewFits(vd, p->copyFmt)) {
                p->viewBuilt = true;
                p->res->AddRef();
                return p->res;
            } else {
                why = "view is not a plain 2D view of mip 0 in the copy's format";
            }
        }
        const std::shared_ptr<Own>& o = tag.t->own;
        if (o && o->active && o->res && !o->inPlace) {
            if (o->stuck && !o->written) {
                why = "the copy's first write could not be sent";
            } else if (ViewFits(vd, o->copyFmt)) {
                o->viewBuilt = true;
                o->res->AddRef();
                return o->res;
            } else {
                why = "view is not a plain 2D view of mip 0 in the copy's format";
            }
        }
        tag.t->viewed = true;
    }
    if (why)
        HdNote("view not built on the copy; this view shows the game's texture:", why, (uint32_t)d.Width, d.Height);
    return res;
}

// ---------------------------------------------------------------- layer command lists

void Retire(uint64_t done)
{
    std::vector<ID3D12Resource*> release;
    for (size_t i = 0; i < g_inflight.size();) {
        if (g_inflight[i].first <= done) {
            try {
                release.push_back(g_inflight[i].second);
            } catch (...) {
                g_inflight[i].second->Release();
            }
            g_inflight[i] = g_inflight.back();
            g_inflight.pop_back();
        } else {
            ++i;
        }
    }
    ReleaseLater(release);
    if (!g_liveSpans.empty()) {
        Excl r(&g_resLock);
        for (size_t i = 0; i < g_liveSpans.size();) {
            if (g_liveSpans[i].first <= done) {
                RingRelease(g_liveSpans[i].second);
                g_liveSpans[i] = g_liveSpans.back();
                g_liveSpans.pop_back();
            } else {
                ++i;
            }
        }
    }
    g_inflightCount = (uint32_t)(g_inflight.size() + g_liveSpans.size());
    if (!g_graveCount.load(std::memory_order_relaxed))
        return;
    std::vector<std::shared_ptr<Own>> freed;
    {
        Excl lk(&g_lock);
        for (size_t i = 0; i < g_grave.size();) {
            if (g_grave[i]->lastUse <= done) {
                try {
                    freed.push_back(std::move(g_grave[i]));
                } catch (...) {
                    ++i;
                    continue;
                }
                g_grave[i] = std::move(g_grave.back());
                g_grave.pop_back();
            } else {
                ++i;
            }
        }
        g_graveCount = (uint32_t)g_grave.size();
    }
    for (auto& o : freed) {
        if (o.use_count() != 1 || !o->res)
            continue;
        try {
            release.push_back(o->res);
            o->res = nullptr;
        } catch (...) {
        }
        const uint64_t n = ++g_hdFreed;
        if (n <= 16 || (n & (n - 1)) == 0)
            Log("texswap: copy of %p (%ux%u) freed with its texture (%llu so far)", o->game, o->w, o->h, (unsigned long long)n);
    }
    ReleaseLater(release);
}

template <class T>
void SafeRelease(T*& p);

// An UPLOAD buffer of `bytes`, mapped until it is released. Returns null on success, else the reason.
const char* MakeOwnStaging(uint64_t bytes, ID3D12Resource** out, uint8_t** map)
{
    ID3D12Device* dev = Device();
    if (!dev)
        return "no device";
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buf = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&buf))) ||
        !buf)
        return "staging buffer creation failed";
    void* p = nullptr;
    const D3D12_RANGE none = {0, 0};
    if (FAILED(buf->Map(0, &none, &p)) || !p) {
        buf->Release();
        return "staging buffer map failed";
    }
    *out = buf;
    *map = static_cast<uint8_t*>(p);
    return nullptr;
}

// Called with g_execLock held. Gives back what f staged; nothing of it reached the GPU.
void DropFill(Fill& f)
{
    ReleaseSpan(f.span);
    SafeRelease(f.buf);
    f.span = RingSpan{};
    f.own->filling = false;
}

// Submits a full ring may wait before a write takes a buffer of its own.
constexpr uint32_t kMaxRingWaits = 8;

// Called with g_execLock held. Brings the copies in line with the registry: a registry change walks every copy, otherwise
// only those waiting for pack worker art (once it moved) or for the next execute. Writes are staged up to
// kStreamBytesPerSubmit an execute and queued once complete.
void SyncLive()
{
    const uint64_t gen = g_regGen.load(), ready = StreamReadyGen();
    const bool full = gen != g_seenGen.load() || g_syncRetry.load();
    const bool artMoved = ready != g_seenReady.load();
    if (!full && !(artMoved && g_waitArtCount.load()) && !g_waitSubmitCount.load() && g_fills.empty())
        return;
    g_seenGen = gen;
    g_seenReady = ready;
    g_syncRetry = false;
    RegLock rl;
    std::vector<std::shared_ptr<Own>> owns;
    {
        Excl lk(&g_lock);
        auto take = [&](std::vector<std::shared_ptr<Own>>& v, uint8_t bit, std::atomic<uint32_t>& count) {
            for (auto& o : v)
                o->listed &= uint8_t(~bit);
            if (!full)
                owns.insert(owns.end(), v.begin(), v.end());
            v.clear();
            count = 0;
        };
        try {
            if (full)
                owns = g_owns;
            take(g_waitSubmit, kListSubmit, g_waitSubmitCount);
            if (full || artMoved)
                take(g_waitArt, kListArt, g_waitArtCount);
        } catch (...) {
            g_syncRetry = true;
            return;
        }
    }
    auto desired = [](const Own& o) {
        Entry* want = Desired(o.w / o.k, o.h / o.k, o.vkf, o.exact, o.mask);
        return want && IsStream(*want) && o.k < kMinScale ? nullptr : want;
    };
    for (auto& o : owns) {
        if (!o->res || o->filling)
            continue;
        Entry* want = desired(*o);
        // A copy without its game pixels can only take art.
        if (!want && o->orig.empty()) {
            bool note;
            {
                Excl lk(&g_lock);
                note = o->active && o->target && !o->keptArtNoted;
                o->keptArtNoted = o->keptArtNoted || note;
            }
            if (note)
                HdNote("art removed, texture keeps it as its game pixels were not kept:", "memory limit for remembered textures",
                       o->w / o->k, o->h / o->k);
            continue;
        }
        const uint32_t target = want ? want->id : 0;
        {
            Excl lk(&g_lock);
            if (!o->active || o->failed || o->target == target)
                continue;
        }
        const uint32_t gw = o->w / o->k, gh = o->h / o->k;
        Fill f;
        f.own = o;
        f.target = target;
        f.exact = o->exact;
        f.pitch = Align256(o->w * 4);
        if (want) {
            ArtSrc src;
            const ArtState st = LiveArt(*want, o->w, o->h, &src);
            if (st == ArtState::Waiting) {
                Excl lk(&g_lock);
                ListWaitLocked(o, kListArt);
                continue;
            }
            if (st == ArtState::Failed) {
                HdNote("live change not applied; texture keeps its current look:", "art could not be scaled to the image", gw, gh);
                Excl lk(&g_lock);
                o->failed = true;
                continue;
            }
            f.px = std::move(src.px);
            f.sw = src.w;
            f.sh = src.h;
        } else {
            f.sw = gw;
            f.sh = gh;
        }
        try {
            g_fills.push_back(std::move(f));
        } catch (...) {
            g_syncRetry = true;
            continue;
        }
        o->filling = true;
    }

    // Oldest fill first; one that cannot get ring space holds back the ones after it, so small writes cannot starve it.
    size_t budget = kStreamBytesPerSubmit;
    bool ringBlocked = false;
    for (Fill& f : g_fills) {
        Own& o = *f.own;
        const uint32_t gw = o.w / o.k, gh = o.h / o.k;
        bool alive;
        {
            Excl lk(&g_lock);
            alive = o.active && !o.failed && o.res;
        }
        bool keep = alive && o.exact == f.exact;
        if (keep) {
            Entry* want = desired(o);
            keep = (want ? want->id : 0) == f.target;
        }
        if (!keep) {
            DropFill(f);
            if (alive) {
                Excl lk(&g_lock);
                ListWaitLocked(f.own, kListSubmit);
            }
            f.own.reset();
            continue;
        }
        const size_t rowBytes = size_t(o.w) * 4;
        const uint64_t bytes = uint64_t(f.pitch) * o.h;
        if (!f.span.len && !f.buf) {
            // A write larger than the ring goes to its own buffer at once.
            const bool fits = AlignUp(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) <= kLiveRingBytes;
            if (fits && ringBlocked)
                continue;
            const char* why = nullptr;
            if (fits) {
                Excl r(&g_resLock);
                why = LiveRingLocked();
                if (!why && RingAllocIn(g_liveRing, AlignUp(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT), &f.span)) {
                    f.span.ring = kLiveRing;
                    g_liveRing.live.back().first.ring = kLiveRing;
                }
            }
            if (!f.span.len) {
                if (fits && !why && ++f.ringWaits < kMaxRingWaits) {
                    ringBlocked = true;
                    continue;
                }
                if (const char* own = MakeOwnStaging(bytes, &f.buf, &f.map)) {
                    HdNote("live change not applied; texture keeps its current look:", own, gw, gh);
                    DropFill(f);
                    Excl lk(&g_lock);
                    o.failed = true;
                    f.own.reset();
                    continue;
                }
            }
        }
        if (f.rows < o.h && budget >= rowBytes) {
            const uint32_t n = uint32_t(std::min<size_t>(o.h - f.rows, budget / rowBytes));
            uint8_t* base = f.span.len ? g_liveRing.map + f.span.off : f.map;
            const uint8_t* src = f.px ? f.px->data() : o.orig.data();
            FillBand(base + size_t(f.rows) * f.pitch, f.pitch, o.w, src, f.sw, f.px && IsBgra8(o.vkf), f.rows, f.rows + n);
            f.rows += n;
            budget -= size_t(n) * rowBytes;
        }
        if (f.rows < o.h)
            continue;
        Entry* want = desired(o);
        if (want) {
            want->hits++;
            want->lastFormat = o.vkf;
        }
        ID3D12Resource* drop = nullptr;
        {
            Excl lk(&g_lock);
            drop = QueueLocked(Write{f.own, f.span.len ? f.span.buf : f.buf, f.pitch, f.target, f.span});
        }
        if (drop)
            drop->Release();
        o.filling = false;
        if (g_swapLogs.fetch_add(1) < kMaxSwapLogs) {
            if (f.target)
                Log("texswap: live change of %p (%ux%u): shows id %u at %ux", o.game, gw, gh, f.target, o.k);
            else
                Log("texswap: live change of %p (%ux%u): shows the game's pixels at %ux", o.game, gw, gh, o.k);
        }
        f.span = RingSpan{};
        f.buf = nullptr;
        f.own.reset();
    }
    g_fills.erase(std::remove_if(g_fills.begin(), g_fills.end(), [](const Fill& f) { return !f.own; }), g_fills.end());
    g_fillCount = (uint32_t)g_fills.size();
}

bool EnsureFence(ID3D12Device* dev)
{
    if (g_fence)
        return true;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) || !g_fence) {
        g_fence = nullptr;
        return false;
    }
    return true;
}

Cmd* FreeCmd(ID3D12Device* dev, uint64_t done)
{
    for (Cmd& c : g_cmds)
        if (c.value <= done) {
            if (FAILED(c.alloc->Reset()) || FAILED(c.list->Reset(c.alloc, nullptr)))
                return nullptr;
            return &c;
        }
    if (g_cmds.size() >= 16)
        return nullptr;
    Cmd c;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&c.alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c.alloc, nullptr, IID_PPV_ARGS(&c.list)))) {
        if (c.alloc)
            c.alloc->Release();
        return nullptr;
    }
    try {
        g_cmds.push_back(c);
    } catch (...) {
        c.list->Release();
        c.alloc->Release();
        return nullptr;
    }
    return &g_cmds.back();
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    list->ResourceBarrier(1, &b);
}

// ---------------------------------------------------------------- text page writes

bool TextBusy()
{
    return g_textQueued.load(std::memory_order_relaxed) || g_textDeadCount.load(std::memory_order_relaxed) ||
           g_textRetry.load(std::memory_order_relaxed) ||
           (g_pageCount.load(std::memory_order_relaxed) &&
            g_textSeenLook.load(std::memory_order_relaxed) != g_textLook.load(std::memory_order_relaxed));
}

bool WaitFence(uint64_t value, DWORD ms)
{
    static HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_fence->GetCompletedValue() >= value)
        return true;
    if (!ev || FAILED(g_fence->SetEventOnCompletion(value, ev)))
        return false;
    return WaitForSingleObject(ev, ms) == WAIT_OBJECT_0;
}

constexpr int kSlotsBusy = -2;

// Called with g_execLock held. A free text slot, reset for recording; when all are in flight it waits for the oldest only
// if `wait`, else returns kSlotsBusy. -1 when there is none and none can be made.
int AcquireTextSlot(ID3D12Device* dev, bool wait)
{
    for (int round = 0; round < 3; ++round) {
        const uint64_t done = g_fence->GetCompletedValue();
        uint64_t oldest = 0;
        {
            Excl r(&g_resLock);
            for (size_t i = 0; i < g_textSlots.size(); ++i) {
                TextSlot& t = g_textSlots[i];
                if (t.value <= done) {
                    if (FAILED(t.alloc->Reset()) || FAILED(t.list->Reset(t.alloc, nullptr)))
                        return -1;
                    return int(i);
                }
                if (!oldest || t.value < oldest)
                    oldest = t.value;
            }
            if (g_textSlots.size() < MaxTextSlots() && AddTextSlotLocked(dev)) {
                TextSlot& t = g_textSlots.back();
                if (FAILED(t.alloc->Reset()) || FAILED(t.list->Reset(t.alloc, nullptr)))
                    return -1;
                return int(g_textSlots.size() - 1);
            }
            if (g_textSlots.empty())
                return -1;
        }
        if (!wait)
            return kSlotsBusy;
        // Every slot is in flight from an earlier submit, so this wait is short.
        g_tc.slotWaits++;
        WaitFence(oldest, 2000);
        RetireText(g_fence->GetCompletedValue());
    }
    return -1;
}

void RecordText(ID3D12GraphicsCommandList* list, const std::vector<TextWrite>& work, std::vector<D3D12_RESOURCE_BARRIER>& bars)
{
    using namespace textpage;
    D3D12_RESOURCE_STATES before = kShaderRead;
#ifdef CG_TEST
    // CHAOSGATE_TEXSWAP_TEST_HAZARD: a wrong before-state, the positive control for the debug-layer pass.
    if (g_cfg.textHazard)
        before = D3D12_RESOURCE_STATE_COMMON;
#endif
    bars.clear();
    for (const TextWrite& w : work)
        if (w.page->recorded)
            bars.push_back(Transition(w.page->res, before, D3D12_RESOURCE_STATE_COPY_DEST));
    if (!bars.empty())
        list->ResourceBarrier((UINT)bars.size(), bars.data());
    const CopyTexFn copy = (CopyTexFn)g_copy.orig;
    for (const TextWrite& w : work) {
        const Page& p = *w.page;
        const uint64_t block = LineBytes(p.k);
        D3D12_TEXTURE_COPY_LOCATION to = {};
        to.pResource = p.res;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION from = {};
        from.pResource = w.span.buf;
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Footprint = {p.copyFmt, kPageW * p.k, kCellH * p.k, 1, kPageW * p.k * 4};
        // Page lines are stored bottom-up.
        auto put = [&](uint64_t off, uint32_t line) {
            from.PlacedFootprint.Offset = off;
            copy(list, &to, 0, (p.h - kCellH * (line + 1)) * p.k, 0, &from, nullptr);
        };
        if (w.blank) {
            bool has[kMaxLines] = {};
            for (uint32_t i = 0; i < w.blocks; ++i)
                has[w.lines[i]] = true;
            for (uint32_t line = 0; line < p.h / kCellH; ++line)
                if (!has[line])
                    put(w.span.off + block * w.blocks, line);
        }
        for (uint32_t i = 0; i < w.blocks; ++i)
            put(w.span.off + block * i, w.lines[i]);
    }
    bars.clear();
    for (const TextWrite& w : work)
        bars.push_back(Transition(w.page->res, D3D12_RESOURCE_STATE_COPY_DEST, kShaderRead));
    list->ResourceBarrier((UINT)bars.size(), bars.data());
}

// Called with g_execLock held, before the game's lists. First writes of new pages all go out here, since the game's lists
// may sample them; rewrites after a look change share the frame budget and wait when it is spent.
void PumpText(ID3D12CommandQueue* q, ExecuteFn orig, ID3D12Device* dev, uint64_t done)
{
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    RetireText(done);
    const auto cfg = TextSnapshot();
    const uint64_t look = cfg ? cfg->look : 0;
    auto overBudget = [&] { return g_textFrameUs.load(std::memory_order_relaxed) + MicrosSince(t0) >= TextBudgetUs(); };
    std::vector<TextWrite> queued, work;
    std::vector<std::shared_ptr<Page>> stale, freed;
    bool retry = false;
    {
        Excl lk(&g_lock);
        for (size_t i = 0; i < g_textDead.size();) {
            if (g_textDead[i]->lastUse <= done) {
                try {
                    freed.push_back(std::move(g_textDead[i]));
                } catch (...) {
                    ++i;
                    continue;
                }
                g_textDead[i] = std::move(g_textDead.back());
                g_textDead.pop_back();
            } else {
                ++i;
            }
        }
        g_textDeadCount = (uint32_t)g_textDead.size();
        queued.swap(g_textQueue);
        g_textQueued = 0;
        const bool sweep = g_textSeenLook.load() != look || g_textRetry.load();
        g_textRetry = false;
        if (sweep) {
            try {
                stale.reserve(g_pages.size());
                for (auto& kv : g_pages)
                    if (kv.second->uploaded && !kv.second->queued && kv.second->look != look)
                        stale.push_back(kv.second);
            } catch (...) {
                stale.clear();
                retry = true;
            }
        }
    }
    // Pages go here or with their last text op, never while a list may use them.
    freed.clear();
    {
        Excl r(&g_resLock);
        TrimTextResLocked();
    }
    try {
        work.reserve(queued.size() + std::min<size_t>(stale.size(), kMaxRewritesPerSubmit));
    } catch (...) {
        Excl lk(&g_lock);
        for (auto& w : queued)
            g_textQueue.push_back(w);
        g_textQueued = (uint32_t)g_textQueue.size();
        g_textRetry = true;
        return;
    }
    for (auto& w : queued) {
        if (w.page->dead.load()) {
            ReleaseSpan(w.span);
            continue;
        }
        // A first write composed with an older look goes out as it is when there is no time or room to redo it; the
        // sweep rewrites the page later.
        if (w.look != look) {
            TextWrite nw;
            if (!overBudget() && ComposeWrite(cfg.get(), w.page, true, &nw, false)) {
                ReleaseSpan(w.span);
                w = nw;
            } else {
                g_tc.deferred++;
                retry = true;
            }
        }
        work.push_back(w);
    }
    const size_t firsts = work.size();
    size_t taken = 0;
    for (auto& p : stale) {
        if (work.size() - firsts == kMaxRewritesPerSubmit || overBudget()) {
            g_tc.deferred += stale.size() - taken;
            retry = true;
            break;
        }
        taken++;
        TextWrite w;
        if (p->dead.load())
            continue;
        if (!ComposeWrite(cfg.get(), p, false, &w, false)) {
            retry = true;
            break;
        }
        work.push_back(w);
    }
    auto finish = [&] {
        const int64_t us = MicrosSince(t0);
        g_textFrameUs += us;
        perf::Max(g_tc.pumpUs, us > 0 ? (uint64_t)us : 0);
        if (retry)
            g_textRetry = true;
        else
            g_textSeenLook = look;
    };
    if (work.empty()) {
        finish();
        return;
    }

    TextOp op;
    const char* why = nullptr;
    std::vector<D3D12_RESOURCE_BARRIER> bars;
    try {
        bars.reserve(work.size());
        op.spans.reserve(work.size());
        op.pages.reserve(work.size());
        g_textOps.reserve(g_textOps.size() + 1);
    } catch (...) {
        why = "out of memory";
    }
    // Rewrites alone never wait for a slot: the pages already show text, the sweep retries next submit.
    const int slot = why ? -1 : AcquireTextSlot(dev, firsts > 0);
    if (slot == kSlotsBusy) {
        for (auto& w : work)
            ReleaseSpan(w.span);
        g_tc.deferred += work.size();
        retry = true;
        finish();
        return;
    }
    if (!why && slot < 0)
        why = "no layer command list for text writes";
    ID3D12GraphicsCommandList* list = nullptr;
    if (!why) {
        Excl r(&g_resLock);
        list = g_textSlots[slot].list;
    }
    if (!why) {
        RecordText(list, work, bars);
        if (FAILED(list->Close())) {
            Log("texswap: layer command list could not be closed; texture copies stop");
            MarkFailed();
            return;
        }
        const uint64_t v = ++g_fenceValue;
        ID3D12CommandList* lists[] = {list};
        orig(q, 1, lists);
        q->Signal(g_fence, v);
        {
            Excl r(&g_resLock);
            g_textSlots[slot].value = v;
        }
        op.value = v;
    }
    if (why) {
        // First writes stay queued: the pages exist and must be written before they are sampled.
        {
            Excl lk(&g_lock);
            for (size_t i = 0; i < firsts; ++i) {
                // Views made from now on stay on the game's texture until the first write is out.
                work[i].page->stuck = true;
                try {
                    g_textQueue.push_back(work[i]);
                } catch (...) {
                }
            }
            g_textQueued = (uint32_t)g_textQueue.size();
        }
        for (size_t i = firsts; i < work.size(); ++i)
            ReleaseSpan(work[i].span);
        retry = true;
        finish();
        TextNote(why);
        return;
    }
    {
        Excl lk(&g_lock);
        for (auto& w : work) {
            w.page->recorded = true;
            w.page->lastUse = op.value;
            w.page->look = w.look;
            if (w.first) {
                w.page->uploaded = true;
                w.page->queued = false;
            }
            op.spans.push_back(w.span);
            op.pages.push_back(w.page);
        }
    }
    g_tc.rewrites += work.size() - firsts;
    g_textOps.push_back(std::move(op));
    g_textOpCount = (uint32_t)g_textOps.size();
    finish();
}

// Called with g_execLock held. Each submit starts a new text frame budget and writes queued pages ahead of the game's lists.
void TextWork(ID3D12CommandQueue* q, ExecuteFn orig, ID3D12Device* dev, uint64_t done)
{
    if (TextBusy()) {
        PumpText(q, orig, dev, done);
    } else {
        RetireText(done);
        if (g_textIdleWork.load(std::memory_order_relaxed)) {
            Excl r(&g_resLock);
            TrimTextResLocked();
        }
    }
    TextLogTick();
}

void WriteOwns(ID3D12CommandQueue* q, ExecuteFn orig, ID3D12Device* dev, uint64_t done);
void DropDeviceLocked(DWORD waitMs);

// ---------------------------------------------------------------- late search

// A finished read-back being hashed on its own thread; the read-back buffer stays mapped until done is set.
struct LateJob {
    struct Span {
        uint64_t off;
        uint32_t w, h, pitch;
        bool ok = false;
        uint64_t exact = 0, mask = 0;
        long long us = 0;
        size_t at = 0;
    };
    std::vector<Span> spans;
    const uint8_t* map = nullptr;
    std::vector<uint8_t> px;
    std::atomic<bool> done{false};
};

struct LateWant {
    ID3D12Resource* res;
    uint64_t serial;
    uint64_t bytes;
    uint32_t waits;
};

struct LateRead {
    ID3D12Resource* res;
    uint64_t serial;
    uint32_t w, h, vkf, writes, pitch;
    DXGI_FORMAT fmt;
    D3D12_RESOURCE_STATES state;
    uint64_t off;
};

// Under g_execLock. g_lateValue: fence value of the read in flight or being hashed, else 0.
auto& g_lateQueue = *new std::vector<LateWant>;
auto& g_lateReads = *new std::vector<LateRead>;
auto& g_lateJob = *new std::shared_ptr<LateJob>;
ID3D12Resource* g_lateBuf = nullptr;
uint8_t* g_lateMap = nullptr;
uint64_t g_lateBufBytes = 0, g_lateValue = 0;
std::atomic<uint64_t> g_lateGen{0};
std::atomic<bool> g_lateBusy{false};

void LateNote(const char* why, uint32_t w, uint32_t h) { HdNote("late swap search skipped a texture:", why, w, h); }

// Called with g_execLock held, with no read or hash job using the buffer.
void LateDropBuffer()
{
    if (!g_lateBuf)
        return;
    const D3D12_RANGE none = {0, 0};
    g_lateBuf->Unmap(0, &none);
    std::vector<ID3D12Resource*> v;
    try {
        v.push_back(g_lateBuf);
        ReleaseLater(v);
    } catch (...) {
        g_lateBuf->Release();
    }
    g_lateBuf = nullptr;
    g_lateMap = nullptr;
    g_lateBufBytes = 0;
}

// A READBACK buffer made and mapped on its own thread: creation costs about half a millisecond.
struct LateBufJob {
    ID3D12Device* dev = nullptr;
    uint64_t bytes = 0;
    ID3D12Resource* buf = nullptr;
    uint8_t* map = nullptr;
    const char* why = nullptr;
    std::atomic<bool> done{false};
};
auto& g_lateMake = *new std::shared_ptr<LateBufJob>;

void MakeLateBuffer(LateBufJob* j)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = j->bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* p = nullptr;
    if (FAILED(j->dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&j->buf))) ||
        !j->buf) {
        j->buf = nullptr;
        j->why = "read-back buffer creation failed";
    } else if (FAILED(j->buf->Map(0, nullptr, &p)) || !p) {
        j->buf->Release();
        j->buf = nullptr;
        j->why = "read-back buffer map failed";
    } else {
        j->map = static_cast<uint8_t*>(p);
    }
    j->dev->Release();
    j->done.store(true, std::memory_order_release);
}

// Called with g_execLock held. A finished buffer job's buffer, unused.
void LateDropMade()
{
    LateBufJob& j = *g_lateMake;
    if (j.buf) {
        const D3D12_RANGE none = {0, 0};
        j.buf->Unmap(0, &none);
        std::vector<ID3D12Resource*> v;
        try {
            v.push_back(j.buf);
            ReleaseLater(v);
        } catch (...) {
            j.buf->Release();
        }
    }
    g_lateMake.reset();
}

// Called with g_execLock held. True once a mapped buffer of at least `bytes` is kept; until then one is made on its own
// thread. A failure is noted and leaves the search for this registry change.
bool LateBufferReady(ID3D12Device* dev, uint64_t bytes)
{
    if (g_lateBuf && g_lateBufBytes >= bytes)
        return true;
    if (g_lateMake) {
        if (!g_lateMake->done.load(std::memory_order_acquire))
            return false;
        if (const char* why = g_lateMake->why) {
            g_lateMake.reset();
            g_lateQueue.clear();
            LateNote(why, 0, 0);
            return false;
        }
        if (g_lateMake->bytes >= bytes) {
            LateDropBuffer();
            g_lateBuf = g_lateMake->buf;
            g_lateMap = g_lateMake->map;
            g_lateBufBytes = g_lateMake->bytes;
            g_lateMake->buf = nullptr;
            g_lateMake.reset();
            return true;
        }
        LateDropMade();
    }
    std::shared_ptr<LateBufJob> j;
    try {
        j = std::make_shared<LateBufJob>();
    } catch (...) {
        return false;
    }
    j->dev = dev;
    j->bytes = std::max<uint64_t>(bytes, kLateBytesPerPass);
    dev->AddRef();
    try {
        std::thread([j] { MakeLateBuffer(j.get()); }).detach();
    } catch (...) {
        MakeLateBuffer(j.get());
    }
    g_lateMake = std::move(j);
    return false;
}

uint64_t LateBytes(uint32_t w, uint32_t h) { return AlignUp(uint64_t(Align256(w * 4)) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT); }

// Called with g_execLock held. Textures of the sizes of enabled keys that no copy matches yet. A texture whose hashes
// were read back since its last upload is listed only when a key matches them.
void LatePlan()
{
    std::vector<Key> keys;
    {
        RegLock rl;
        LateKeys(&keys);
    }
    g_lateQueue.clear();
    Excl lk(&g_lock);
    keys.erase(std::remove_if(keys.begin(), keys.end(),
                              [](const Key& k) {
                                  for (auto& o : g_owns)
                                      if (o->active && KeyMatches(k, o->w / o->k, o->h / o->k, o->vkf, o->exact, o->mask))
                                          return true;
                                  return false;
                              }),
               keys.end());
    if (keys.empty())
        return;
    Excl cl(&g_candLock);
    for (auto& kv : g_cands) {
        const Cand& c = kv.second;
        if (c.reading || (c.tag->own && c.tag->own->active) || (c.tag->page && !c.tag->page->dead))
            continue;
        const bool known = c.readAt == c.writes;
        bool sized = false, hit = false;
        for (const Key& k : keys)
            if (k.width == c.w && k.height == c.h && FormatAccepts(k.format, c.vkf)) {
                sized = true;
                hit = hit || (known && KeyMatches(k, c.w, c.h, c.vkf, c.readExact, c.readMask));
            }
        if (!sized || (known && !hit))
            continue;
        g_lateQueue.push_back(LateWant{kv.first, c.serial, LateBytes(c.w, c.h), 0});
        if (g_lateQueue.size() >= 4096)
            break;
    }
}

// Called with g_execLock held, before the game's lists. Copies up to kLateBytesPerPass of queued textures whose state on
// this queue is known into the read-back buffer; each goes back to that state in the same list.
void LateRecord(ID3D12CommandQueue* q, ExecuteFn orig, ID3D12Device* dev, uint64_t done)
{
    uint64_t need = kLateBytesPerPass;
    for (const LateWant& want : g_lateQueue)
        need = std::max(need, want.bytes);
    if (!LateBufferReady(dev, need))
        return;
    std::vector<LateRead> picks;
    uint64_t total = 0;
    const uint64_t v = g_fenceValue + 1;
    {
        MarkScope mark;
        Excl rl(&g_relLock);
        Excl cl(&g_candLock);
        for (size_t n = 0; n < g_lateQueue.size();) {
            LateWant& want = g_lateQueue[n];
            auto it = g_cands.find(want.res);
            if (it == g_cands.end() || it->second.serial != want.serial || it->second.reading) {
                g_lateQueue.erase(g_lateQueue.begin() + n);
                continue;
            }
            Cand& c = it->second;
            if (!c.known || c.mixed || c.queue != q || c.pending || c.evicted || g_heapsEvicted.load(std::memory_order_relaxed) ||
                std::find(g_releasing.begin(), g_releasing.end(), want.res) != g_releasing.end()) {
                if (++want.waits >= kMaxLateWaits)
                    g_lateQueue.erase(g_lateQueue.begin() + n);
                else
                    ++n;
                continue;
            }
            const UINT pitch = Align256(c.w * 4);
            const uint64_t b = LateBytes(c.w, c.h);
            if (!picks.empty() && total + b > kLateBytesPerPass) {
                ++n;
                continue;
            }
            picks.push_back(LateRead{want.res, c.serial, c.w, c.h, c.vkf, c.writes, pitch, c.fmt, c.state, total});
            g_busy.emplace_back(want.res, v);
            c.reading = true;
            total += b;
            g_lateQueue.erase(g_lateQueue.begin() + n);
        }
        g_busyCount = (uint32_t)g_busy.size();
    }
    if (picks.empty())
        return;
    const char* why = total > g_lateBufBytes ? "read-back buffer too small" : nullptr;
    Cmd* c = why ? nullptr : FreeCmd(dev, done);
    if (!why && !c)
        why = "no free command list";
    if (!why) {
        std::vector<D3D12_RESOURCE_BARRIER> to, back;
        to.reserve(picks.size());
        back.reserve(picks.size());
        for (const LateRead& p : picks)
            if (p.state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                to.push_back(Transition(p.res, p.state, D3D12_RESOURCE_STATE_COPY_SOURCE));
                back.push_back(Transition(p.res, D3D12_RESOURCE_STATE_COPY_SOURCE, p.state));
            }
        if (!to.empty())
            c->list->ResourceBarrier((UINT)to.size(), to.data());
        const CopyTexFn copy = (CopyTexFn)g_copy.orig;
        for (const LateRead& p : picks) {
            D3D12_TEXTURE_COPY_LOCATION from = {};
            from.pResource = p.res;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION into = {};
            into.pResource = g_lateBuf;
            into.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            into.PlacedFootprint.Offset = p.off;
            into.PlacedFootprint.Footprint = {p.fmt, p.w, p.h, 1, p.pitch};
            copy(c->list, &into, 0, 0, 0, &from, nullptr);
        }
        if (!back.empty())
            c->list->ResourceBarrier((UINT)back.size(), back.data());
        if (FAILED(c->list->Close())) {
            Log("texswap: layer command list could not be closed; texture copies stop");
            MarkFailed();
            return;
        }
        ID3D12CommandList* lists[] = {c->list};
        orig(q, 1, lists);
    }
    // Signalled on every path: a release may be waiting for v.
    g_fenceValue = v;
    q->Signal(g_fence, v);
    if (c)
        c->value = v;
    if (why) {
        Excl cl(&g_candLock);
        for (const LateRead& p : picks) {
            auto it = g_cands.find(p.res);
            if (it != g_cands.end() && it->second.serial == p.serial)
                it->second.reading = false;
        }
        LateNote(why, picks[0].w, picks[0].h);
        return;
    }
    g_lateReads.swap(picks);
    g_lateValue = v;
}

// Copies the read rows out of the mapped buffer and hashes them, off the game's threads.
void LateHash(LateJob* j)
{
    try {
        size_t total = 0;
        for (const LateJob::Span& s : j->spans)
            total += size_t(s.w) * s.h * 4;
        j->px.resize(total);
        size_t at = 0;
        for (LateJob::Span& s : j->spans) {
            const size_t rowBytes = size_t(s.w) * 4, bytes = rowBytes * s.h;
            const int64_t t0 = perf::Now();
            s.ok = safemem::CopyRows(j->px.data() + at, j->map + s.off, s.h, rowBytes, rowBytes, s.pitch);
            if (s.ok) {
                uint64_t prefix = 0;
                HashCopy(j->px.data() + at, bytes, 0, true, &s.exact, &s.mask, &prefix);
            }
            s.us = (long long)perf::Us(t0, perf::Now());
            s.at = at;
            at += bytes;
        }
    } catch (...) {
        j->px.clear();
        for (LateJob::Span& s : j->spans)
            s.ok = false;
    }
    j->done.store(true, std::memory_order_release);
}

// Called with g_execLock held, once the read's fence value is reached.
void LateStartHash()
{
    {
        Excl cl(&g_candLock);
        for (const LateRead& r : g_lateReads) {
            auto it = g_cands.find(r.res);
            if (it != g_cands.end() && it->second.serial == r.serial)
                it->second.reading = false;
        }
    }
    std::shared_ptr<LateJob> j;
    try {
        j = std::make_shared<LateJob>();
        j->map = g_lateMap;
        for (const LateRead& r : g_lateReads)
            j->spans.push_back(LateJob::Span{r.off, r.w, r.h, r.pitch});
    } catch (...) {
        j.reset();
    }
    if (!j) {
        LateNote("out of memory", 0, 0);
        return;
    }
    try {
        std::thread([j] { LateHash(j.get()); }).detach();
    } catch (...) {
        LateHash(j.get());
    }
    g_lateJob = std::move(j);
}

// Called with g_regLock held, px holding the texture's pixels as read back. The texture becomes live in place: SyncLive
// writes the art into it.
bool MakeInPlace(const LateRead& r, uint64_t exact, uint64_t mask, const uint8_t* px, const Entry& want)
{
    std::shared_ptr<Own> o;
    const size_t bytes = size_t(r.w) * r.h * 4;
    try {
        o = std::make_shared<Own>();
        o->name = want.name;
        if (g_liveBytes.load() + bytes <= MaxLiveBytes())
            o->orig.assign(px, px + bytes);
    } catch (...) {
        return false;
    }
    o->w = r.w;
    o->h = r.h;
    o->vkf = r.vkf;
    o->copyFmt = r.fmt;
    o->content = o->exact = exact;
    o->mask = mask;
    o->game = r.res;
    o->res = r.res;
    o->inPlace = true;
    o->candSerial = r.serial;
    o->counted = o->orig.size();
    bool listed = false;
    {
        Excl lk(&g_lock);
        Tag* tag = nullptr;
        {
            Excl cl(&g_candLock);
            auto it = g_cands.find(r.res);
            if (it != g_cands.end() && it->second.serial == r.serial && it->second.writes == r.writes)
                tag = it->second.tag;
        }
        if (tag && !(tag->own && tag->own->active) && !(tag->page && !tag->page->dead)) {
            ListLocked(o, tag);
            listed = tag->own == o;
        }
        if (listed)
            g_liveBytes += o->counted;
        else
            o->counted = 0;
    }
    if (!listed)
        return false;
    if (o->orig.empty())
        HdNote("texture cannot go back to its game pixels while the game runs:", "memory limit for remembered textures", r.w, r.h);
    g_syncRetry = true;
    return true;
}

// Called with g_execLock held, after the hash job is done.
void LateApply()
{
    LateJob& j = *g_lateJob;
    for (size_t n = 0; n < g_lateReads.size() && n < j.spans.size(); ++n) {
        const LateRead& r = g_lateReads[n];
        const LateJob::Span& s = j.spans[n];
        if (!s.ok)
            continue;
        {
            Excl cl(&g_candLock);
            auto it = g_cands.find(r.res);
            if (it == g_cands.end() || it->second.serial != r.serial || it->second.writes != r.writes)
                continue;
            it->second.readAt = r.writes;
            it->second.readExact = s.exact;
            it->second.readMask = s.mask;
        }
        RegLock rl;
        Entry* want = Desired(r.w, r.h, r.vkf, s.exact, s.mask);
        if (!want || IsStream(*want))
            continue;
        if (MakeInPlace(r, s.exact, s.mask, j.px.data() + s.at, *want))
            NoteLateFound(r.w, r.h, r.vkf, *want, (void*)r.res, s.us);
    }
}

void LateFree()
{
    g_lateReads.clear();
    g_lateJob.reset();
    g_lateValue = 0;
}

// Called with g_execLock held, before the game's lists and before their records are applied: a read starts from the
// states the earlier executes left.
void Late(ID3D12CommandQueue* q, ExecuteFn orig, ID3D12Device* dev, uint64_t done)
{
    if (g_lateRefused.load())
        g_lateQueue.clear();
    if (g_lateValue && !g_lateJob && done >= g_lateValue) {
        LateStartHash();
        if (!g_lateJob)
            LateFree();
    }
    if (g_lateJob && g_lateJob->done.load(std::memory_order_acquire)) {
        LateApply();
        LateFree();
    }
    if (!g_lateValue) {
        const uint64_t gen = g_regGen.load();
        if (g_lateGen.load() != gen) {
            g_lateGen = gen;
            if (!g_lateRefused.load())
                LatePlan();
        }
        if (!g_lateQueue.empty())
            LateRecord(q, orig, dev, done);
    }
    if (!g_lateValue && g_lateQueue.empty()) {
        LateDropBuffer();
        if (g_lateMake && g_lateMake->done.load(std::memory_order_acquire))
            LateDropMade();
    }
    g_lateBusy = g_lateValue || !g_lateQueue.empty() || g_lateMake;
}

// Called with g_execLock held, at device loss. A hash job still reading the mapped buffer keeps it.
void LateDropDevice()
{
    for (int n = 0; g_lateJob && !g_lateJob->done.load(std::memory_order_acquire) && n < 2000; ++n)
        Sleep(1);
    if (g_lateJob && !g_lateJob->done.load(std::memory_order_acquire)) {
        Log("texswap: a late swap search was still hashing at device loss; its read-back buffer is not freed");
        g_lateBuf = nullptr;
        g_lateMap = nullptr;
        g_lateBufBytes = 0;
    }
    LateFree();
    LateDropBuffer();
    for (int n = 0; g_lateMake && !g_lateMake->done.load(std::memory_order_acquire) && n < 2000; ++n)
        Sleep(1);
    if (g_lateMake && g_lateMake->done.load(std::memory_order_acquire))
        LateDropMade();
    g_lateMake.reset();
    g_lateQueue.clear();
    g_lateBusy = false;
    {
        Excl rl(&g_relLock);
        g_busy.clear();
        g_busyCount = 0;
    }
    Excl rl(&g_recLock);
    Excl cl(&g_candLock);
    g_recs.clear();
    g_recListCount = 0;
    g_cands.clear();
    g_evictedHeaps.clear();
    g_heapsEvicted = 0;
    g_candCount = 0;
}

void ExecuteWork(ID3D12CommandQueue* q, ExecuteFn orig)
{
    if (q->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return;
    ID3D12Device* dev = Device();
    if (!dev)
        return;
    // Layer writes go on the queue the game draws on: its present queue once known, before that the first direct queue
    // of its device.
    const ID3D12CommandQueue* gq = cg::dx12::GameQueue();
    const ID3D12CommandQueue* ok = g_okQueue.load(std::memory_order_relaxed);
    if (gq ? q != gq : ok && q != ok)
        return;
    if (q != ok) {
        ID3D12Device* qd = nullptr;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&qd))) || !qd)
            return;
        const bool same = qd == dev;
        qd->Release();
        if (!same)
            return;
        g_okQueue = q;
    }
    Excl ex(&g_execLock);
    if (g_retiredCount.load() && !g_resUsers.load()) {
        Excl r(&g_resLock);
        FreeRetiredLocked();
    }
    if (Device() != dev || !EnsureFence(dev))
        return;
    const uint64_t done = g_fence->GetCompletedValue();
    // A removed device reports every fence value as reached.
    if (done == UINT64_MAX && dev->GetDeviceRemovedReason() != S_OK) {
        DropDeviceLocked(0);
        return;
    }
    if (g_queueRef != q) {
        q->AddRef();
        if (g_queueRef)
            g_queueRef->Release();
        g_queueRef = q;
    }
    struct LayerScope {
        LayerScope() { t_layer = true; }
        ~LayerScope() { t_layer = false; }
    } layer;
    Retire(done);
    if (g_busyCount.load(std::memory_order_relaxed)) {
        Excl rl(&g_relLock);
        g_busy.erase(std::remove_if(g_busy.begin(), g_busy.end(), [done](const auto& b) { return b.second <= done; }), g_busy.end());
        g_busyCount = (uint32_t)g_busy.size();
    }
    SyncLive();
    WriteOwns(q, orig, dev, done);
    if (g_lateOk.load(std::memory_order_relaxed) && !g_failed.load())
        Late(q, orig, dev, done);
    if (!g_failed.load())
        TextWork(q, orig, dev, done);
}

// The copy (in COPY_DEST) gets the 1x rows of w scaled up w.up times: the shader writes a band of rows to the scratch
// buffer, which is copied into the copy before the next band.
void RecordUpscale(ID3D12GraphicsCommandList* list, CopyTexFn copy, const Upscale& up, const Write& w, const Own& o,
                   const D3D12_TEXTURE_COPY_LOCATION& to)
{
    const UINT hdPitch = Align256(o.w * 4);
    const uint32_t band = std::max<uint32_t>(1, uint32_t(kScratchBytes / hdPitch));
#ifdef CG_TEST
    if (FirstSighting(Fnv(kFnvOffset, "dx12-gpu-upscale", 16)))
        Log("texswap: test: a copy scaled up on the GPU (%ux%u, x%u)", o.w, o.h, w.up);
#endif
    list->SetComputeRootSignature(up.rs);
    list->SetPipelineState(up.pso);
    list->SetComputeRootShaderResourceView(1, w.staging->GetGPUVirtualAddress() + w.span.off);
    list->SetComputeRootUnorderedAccessView(2, up.scratch->GetGPUVirtualAddress());
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = up.scratch;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    for (uint32_t row0 = 0; row0 < o.h; row0 += band) {
        const uint32_t rows = std::min(band, o.h - row0);
        Barrier(list, up.scratch, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const uint32_t args[6] = {w.pitch, hdPitch, o.w, w.up, row0, rows};
        list->SetComputeRoot32BitConstants(0, 6, args, 0);
        list->Dispatch((o.w + 63) / 64, rows, 1);
        Barrier(list, up.scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        from.PlacedFootprint.Footprint = {o.copyFmt, o.w, rows, 1, hdPitch};
        copy(list, &to, 0, row0, 0, &from, nullptr);
        Barrier(list, up.scratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
}

// Called with g_execLock held. Writes into game textures go out once their state on q is known, marked busy until the
// next fence value; the others wait in g_pending, and are dropped once their texture is gone.
void PlaceWrites(ID3D12CommandQueue* q, std::vector<Write>& work, std::vector<ID3D12Resource*>& drop)
{
    bool any = false;
    {
        Excl lk(&g_lock);
        for (auto& w : work)
            if (w.staging && w.own->inPlace) {
                any = true;
                w.game = w.own->active ? w.own->res : nullptr;
            }
    }
    if (!any)
        return;
    const uint64_t next = g_fenceValue + 1;
    // 0: goes out now; 1: waits for its state; 2: its texture is gone.
    std::vector<uint8_t> fate(work.size(), 0);
    {
        MarkScope mark;
        Excl rl(&g_relLock);
        Excl cl(&g_candLock);
        for (size_t i = 0; i < work.size(); ++i) {
            Write& w = work[i];
            if (!w.staging || !w.own->inPlace)
                continue;
            auto it = w.game ? g_cands.find(w.game) : g_cands.end();
            if (it == g_cands.end() || it->second.serial != w.own->candSerial) {
                fate[i] = 2;
                continue;
            }
            const Cand& c = it->second;
            if (!c.known || c.mixed || c.pending || c.evicted || c.queue != q || g_heapsEvicted.load(std::memory_order_relaxed) ||
                g_lateRefused.load(std::memory_order_relaxed) ||
                std::find(g_releasing.begin(), g_releasing.end(), w.game) != g_releasing.end()) {
                fate[i] = 1;
                continue;
            }
            w.state = c.state;
            g_busy.emplace_back(w.game, next);
        }
        g_busyCount = (uint32_t)g_busy.size();
    }
    std::vector<uint32_t> stale;
    {
        Excl lk(&g_lock);
        for (size_t i = 0; i < work.size(); ++i) {
            Write& w = work[i];
            if (!fate[i])
                continue;
            if (fate[i] == 1 && ++w.own->stateWaits < kMaxLateWaits) {
                try {
                    g_pending.push_back(std::move(w));
                    w.staging = nullptr;
                    w.span = RingSpan{};
                    continue;
                } catch (...) {
                }
            }
            if (fate[i] == 1) {
                w.own->failed = true;
                try {
                    stale.push_back(w.own->w);
                    stale.push_back(w.own->h);
                } catch (...) {
                }
            }
            if (w.span.len)
                ReleaseSpan(w.span);
            else if (drop.size() < drop.capacity())
                drop.push_back(w.staging);
            w.staging = nullptr;
            w.span = RingSpan{};
        }
        g_pendingCount = (uint32_t)g_pending.size();
    }
    for (size_t i = 0; i + 1 < stale.size(); i += 2)
        HdNote("live change not applied; texture keeps its current look:", "its GPU state is not known", stale[i], stale[i + 1]);
}

// Called with g_execLock held.
void WriteOwns(ID3D12CommandQueue* q, ExecuteFn orig, ID3D12Device* dev, uint64_t done)
{
    std::vector<Write> work;
    std::vector<ID3D12Resource*> drop;
    {
        Excl lk(&g_lock);
        work.swap(g_pending);
        g_pendingCount = 0;
        try {
            drop.reserve(work.size());
        } catch (...) {
        }
        for (auto& w : work)
            if (!w.own->active || !w.own->res) {
                if (w.span.len)
                    ReleaseSpan(w.span);
                else if (drop.size() < drop.capacity())
                    drop.push_back(w.staging);
                w.staging = nullptr;
            }
    }
    ReleaseAll(drop);
    if (work.empty())
        return;
    Cmd* c = FreeCmd(dev, done);
    if (!c) {
        {
            Excl lk(&g_lock);
            for (auto& w : work) {
                if (!w.staging)
                    continue;
                // A first write that cannot go out: views made from now on stay on the game's texture.
                if (!w.own->recorded)
                    w.own->stuck = true;
                try {
                    g_pending.push_back(std::move(w));
                } catch (...) {
                    if (w.span.len)
                        ReleaseSpan(w.span);
                    else if (drop.size() < drop.capacity())
                        drop.push_back(w.staging);
                }
            }
            g_pendingCount = (uint32_t)g_pending.size();
        }
        ReleaseAll(drop);
        return;
    }
    PlaceWrites(q, work, drop);
    const CopyTexFn copy = (CopyTexFn)g_copy.orig;
    Upscale up;
    {
        Excl r(&g_resLock);
        up = g_up;
    }
    uint32_t recorded = 0;
    for (auto& w : work) {
        if (!w.staging)
            continue;
        Own& o = *w.own;
        // Only queued once the pipeline exists, which goes only with the device. up = 0 marks the write as not sent.
        if (w.up > 1 && !up.pso) {
            if (w.span.len)
                ReleaseSpan(w.span);
            else if (drop.size() < drop.capacity())
                drop.push_back(w.staging);
            w.staging = nullptr;
            w.up = 0;
            continue;
        }
        D3D12_RESOURCE_STATES before = kShaderRead;
#ifdef CG_TEST
        // CHAOSGATE_TEXSWAP_TEST_HAZARD: a wrong before-state, the positive control for the debug-layer pass.
        if (g_cfg.textHazard)
            before = D3D12_RESOURCE_STATE_COMMON;
#endif
        ID3D12Resource* dst = o.inPlace ? w.game : o.res;
        if (o.inPlace) {
            D3D12_RESOURCE_STATES from = w.state;
#ifdef CG_TEST
            if (g_cfg.textHazard)
                from = from == D3D12_RESOURCE_STATE_COMMON ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COMMON;
#endif
            if (w.state != D3D12_RESOURCE_STATE_COPY_DEST)
                Barrier(c->list, dst, from, D3D12_RESOURCE_STATE_COPY_DEST);
        } else if (o.recorded) {
            Barrier(c->list, dst, before, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        D3D12_TEXTURE_COPY_LOCATION to = {};
        to.pResource = dst;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION from = {};
        from.pResource = w.staging;
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        if (w.up > 1) {
            RecordUpscale(c->list, copy, up, w, o, to);
        } else {
            from.PlacedFootprint.Offset = w.span.len ? w.span.off : 0;
            from.PlacedFootprint.Footprint = {o.copyFmt, o.w, o.h, 1, w.pitch};
            copy(c->list, &to, 0, 0, 0, &from, nullptr);
        }
        if (!o.inPlace)
            Barrier(c->list, dst, D3D12_RESOURCE_STATE_COPY_DEST, kShaderRead);
        else if (w.state != D3D12_RESOURCE_STATE_COPY_DEST)
            Barrier(c->list, dst, D3D12_RESOURCE_STATE_COPY_DEST, w.state);
        if (o.recorded || o.inPlace)
            g_liveWrites++;
        o.recorded = true;
        recorded++;
    }
    ReleaseAll(drop);
    if (FAILED(c->list->Close())) {
        Log("texswap: layer command list could not be closed; texture copies stop");
        MarkFailed();
        return;
    }
    const uint64_t v = ++g_fenceValue;
    if (recorded) {
        ID3D12CommandList* lists[] = {c->list};
        orig(q, 1, lists);
    }
    q->Signal(g_fence, v);
    c->value = v;
    Excl lk(&g_lock);
    for (auto& w : work) {
        if (!w.staging) {
            if (!w.up) {
                w.own->failed = true;
                if (!w.own->recorded)
                    w.own->stuck = true;
            }
            continue;
        }
        w.own->lastUse = v;
        w.own->shown = w.shown;
        w.own->written = true;
        try {
            if (w.span.len)
                g_liveSpans.emplace_back(v, w.span);
            else
                g_inflight.emplace_back(v, w.staging);
        } catch (...) {
            // Leaked rather than freed under the GPU.
        }
    }
    g_inflightCount = (uint32_t)(g_inflight.size() + g_liveSpans.size());
}

// ---------------------------------------------------------------- device loss

// Called with g_lock held.
void DetachPageLocked(Page& p)
{
    p.dead.store(true);
    if (p.res) {
        p.res->Release();
        p.res = nullptr;
    }
    p.key = 0;
}

template <class T>
void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

// Fence value the old device's queue must pass before the layer lets go of that device; 0 when none is signalled.
uint64_t g_dropAt = 0;

// Called with g_execLock held. A fence signalled on the queue the layer writes on passes only after every list queued
// there before it, the game's lists that read layer copies and pages included. Only the call that first signals waits up to
// ms; later calls only look, so uploads on the new device are not held up. False while that work is still running.
bool DrainQueueLocked(DWORD ms)
{
    if (!g_fence)
        return true;
    if (g_dropAt)
        ms = 0;
    // Layer work queued after the last signal needs a new one.
    if (g_queueRef && (!g_dropAt || g_fenceValue > g_dropAt)) {
        if (FAILED(g_queueRef->Signal(g_fence, g_fenceValue + 1)))
            return g_fence->GetCompletedValue() == UINT64_MAX;
        g_dropAt = ++g_fenceValue;
    } else if (!g_dropAt) {
        g_dropAt = g_fenceValue;
    }
    const uint64_t v = g_dropAt;
    const ULONGLONG end = GetTickCount64() + ms;
    for (;;) {
        if (g_fence->GetCompletedValue() >= v)
            return true;
        const ULONGLONG now = GetTickCount64();
        if (now >= end)
            return false;
        // The shared event may still be set from an earlier timed-out wait; only the fence value counts.
        if (!WaitFence(v, (DWORD)(end - now)))
            Sleep(1);
    }
}

// Called with g_execLock held. D3D12CreateDevice hands back a removed device while any reference to it lives, so every
// layer object on it goes. Game textures of the old device keep their tags; those find no copy or page any more.
// A device that is not removed may still run queued work for waitMs; past that the layer keeps it, swaps nothing, and
// lets go at a later call once that work is done.
void DropDeviceLocked(DWORD waitMs)
{
    ID3D12Device* dev = Device();
    if (!dev)
        return;
#ifdef CG_TEST
    if (g_cfg.keepDevice) {
        if (FirstSighting(Fnv(kFnvOffset, "dx12-keep-device", 16)))
            Log("texswap: test: layer objects kept on the lost device");
        return;
    }
#endif
    const bool removed = dev->GetDeviceRemovedReason() != S_OK;
    if (!removed && !DrainQueueLocked(waitMs)) {
        if (FirstSighting(Fnv(kFnvOffset, "dx12-drop-busy", 14) + g_devGen.load()))
            Log("texswap: the old DX12 device's queue is still busy; its layer objects go once that work is done");
        return;
    }
    g_dropAt = 0;
    LateDropDevice();
    for (auto& f : g_inflight)
        SafeRelease(f.second);
    g_inflight.clear();
    g_liveSpans.clear();
    g_inflightCount = 0;
    for (auto& f : g_fills) {
        SafeRelease(f.buf);
        f.own->filling = false;
    }
    g_fills.clear();
    g_fillCount = 0;
    for (Cmd& c : g_cmds) {
        SafeRelease(c.list);
        SafeRelease(c.alloc);
    }
    g_cmds.clear();
    uint32_t copies = 0, pages = 0;
    {
        Excl lk(&g_lock);
        // Pages only a text op still holds would otherwise be released by their destructor.
        for (auto& op : g_textOps)
            for (auto& p : op.pages)
                DetachPageLocked(*p);
        g_textOps.clear();
        g_textOpCount = 0;
        for (auto& w : g_pending)
            if (w.staging && !w.span.len)
                w.staging->Release();
        g_pending.clear();
        g_pendingCount = 0;
        for (auto* v : {&g_waitArt, &g_waitSubmit}) {
            for (auto& o : *v)
                o->listed = 0;
            v->clear();
        }
        g_waitArtCount = g_waitSubmitCount = 0;
        for (auto* v : {&g_owns, &g_grave})
            for (auto& o : *v) {
                o->active = false;
                if (o->inPlace)
                    o->res = nullptr;
                else if (o->res) {
                    SafeRelease(o->res);
                    copies++;
                }
            }
        g_owns.clear();
        g_grave.clear();
        g_ownCount = g_graveCount = 0;
        for (auto& kv : g_pages) {
            pages += kv.second->res != nullptr;
            DetachPageLocked(*kv.second);
        }
        for (auto& p : g_textDead)
            DetachPageLocked(*p);
        for (auto& w : g_textQueue)
            DetachPageLocked(*w.page);
        g_textQueue.clear();
        g_textDead.clear();
        g_byContent.clear();
        g_pages.clear();
        g_levelBytes = 0;
        g_pageCount = g_textDeadCount = g_textQueued = 0;
        g_devGen++;
    }
    {
        Excl r(&g_resLock);
        auto retire = [](Ring& ring) {
            if (ring.buf)
                RetireLocked(ring.buf);
            const uint64_t next = ring.nextId;
            ring = Ring{};
            ring.nextId = next;
        };
        for (Ring& ring : g_rings)
            retire(ring);
        retire(g_liveRing);
        for (IUnknown* u : {static_cast<IUnknown*>(g_up.rs), static_cast<IUnknown*>(g_up.pso), static_cast<IUnknown*>(g_up.scratch)})
            if (u)
                RetireLocked(u);
        g_up = Upscale{};
        for (auto& b : g_blocks)
            RetireLocked(b->heap);
        g_blocks.clear();
        FreeRetiredLocked();
        g_poolGen++;
        g_poolBytes = 0;
        g_hdBytes = 0;
        for (TextSlot& t : g_textSlots) {
            SafeRelease(t.list);
            SafeRelease(t.alloc);
        }
        g_textSlots.clear();
        g_textIdleWork = false;
    }
    SafeRelease(g_fence);
    g_fenceValue = 0;
    SafeRelease(g_queueRef);
    g_okQueue = nullptr;
    g_textSeenLook = 0;
    g_textRetry = false;
    g_prewarmK = g_lastK.load();
    g_dev = nullptr;
    dev->Release();
    Log("texswap: the game's DX12 device %s; %u copies and %u text pages released, swaps start again on its next device",
        removed ? "was removed" : "was replaced", copies, pages);
}

void DropDevice(DWORD waitMs)
{
    Excl ex(&g_execLock);
    DropDeviceLocked(waitMs);
}

// ---------------------------------------------------------------- late search tracking

using BarrierFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using CreateListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                                 ID3D12PipelineState*, REFIID, void**);
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
constexpr int kVtReset = 10;          // ID3D12GraphicsCommandList::Reset
constexpr int kVtBarrier = 26;        // ID3D12GraphicsCommandList::ResourceBarrier
constexpr int kVtCopyResource = 17;   // ID3D12GraphicsCommandList::CopyResource
constexpr int kVtMakeResident = 34;   // ID3D12Device::MakeResident
constexpr int kVtEvict = 35;          // ID3D12Device::Evict
constexpr int kVtCreateList = 12;     // ID3D12Device::CreateCommandList
constexpr int kVtRelease = 2;         // IUnknown::Release
VSlot g_bar, g_reset, g_mkList, g_copyRes, g_resident, g_evict, g_bar7;
constexpr int kVtBarrier7 = 80;       // ID3D12GraphicsCommandList7::Barrier
using ResidencyFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, ID3D12Pageable* const*);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*);

// Resource vtables whose Release goes through HkRelease, patched at the first candidate of each.
struct RelSlot {
    std::atomic<void**> vt{nullptr};
    void* orig = nullptr;
    // The patch of this vtable did not go in: its textures are never candidates.
    std::atomic<bool> failed{false};
};
RelSlot g_relSlots[4];
thread_local bool t_inRelease = false;
#ifdef CG_TEST
thread_local int64_t t_relOrigTicks = 0;
#endif
SRWLOCK g_relPatchLock = SRWLOCK_INIT;

ReleaseFn ReleaseOrig(void** vt)
{
    ReleaseFn any = nullptr;
    for (RelSlot& s : g_relSlots) {
        void** cur = s.vt.load(std::memory_order_acquire);
        if (cur == vt)
            return (ReleaseFn)s.orig;
        if (cur && !any)
            any = (ReleaseFn)s.orig;
    }
    // A vtable that copied a patched Release pointer: every D3D12 resource class shares one Release.
    if (FirstSighting(Fnv(kFnvOffset, "dx12-late-relvt", 15)))
        Log("texswap: a resource Release came through an unlisted vtable; passed to the first patched class's Release");
    return any;
}

#ifdef CG_TEST
// Cost of the Release hook: calls, calls past the lock-free check, and time outside the game's Release.
std::atomic<uint64_t> g_relCalls{0}, g_relSlow{0}, g_relOwnTicks{0};
ULONG HkReleaseBody(IUnknown* u);
ULONG STDMETHODCALLTYPE HkRelease(IUnknown* u)
{
    const int64_t t0 = perf::Now();
    t_relOrigTicks = 0;
    const ULONG n = HkReleaseBody(u);
    g_relOwnTicks += (uint64_t)(perf::Now() - t0 - t_relOrigTicks);
    if ((++g_relCalls & 0x3FFF) == 0)
        Log("texswap: test: Release hook %llu calls, %llu past the lock-free check, own time %llu us",
            (unsigned long long)g_relCalls.load(), (unsigned long long)g_relSlow.load(),
            (unsigned long long)perf::Us(0, (int64_t)g_relOwnTicks.load()));
    return n;
}
#define CG_REL_ORIG(x) ([&] { const int64_t o0 = perf::Now(); const ULONG r_ = (x); t_relOrigTicks += perf::Now() - o0; return r_; }())
ULONG HkReleaseBody(IUnknown* u)
#else
#define CG_REL_ORIG(x) (x)
ULONG STDMETHODCALLTYPE HkRelease(IUnknown* u)
#endif
{
    void** vt = *reinterpret_cast<void***>(u);
    const ReleaseFn orig = ReleaseOrig(vt);
    if (!orig)
        return 0;
    // A Release made from inside one (a resource freeing another) goes straight through.
    if (t_inRelease)
        return CG_REL_ORIG(orig(u));
    struct Inside {
        Inside() { t_inRelease = true; }
        ~Inside() { t_inRelease = false; }
    } inside;
    g_relFast.fetch_add(1);
    if (!g_marking.load() && !g_busyCount.load()) {
        const ULONG n = CG_REL_ORIG(orig(u));
        g_relFast.fetch_sub(1);
        return n;
    }
    g_relFast.fetch_sub(1);
#ifdef CG_TEST
    g_relSlow++;
#endif
    // Also after a fault: layer reads and writes already submitted still need their wait.
    if (!Take(&g_relLock))
        return CG_REL_ORIG(orig(u));
    auto* res = static_cast<ID3D12Resource*>(u);
    uint64_t wait = 0;
    for (const auto& b : g_busy)
        if (b.first == res)
            wait = std::max(wait, b.second);
    // g_fence lives while g_busy lists work: the device drop clears g_busy under g_relLock first.
    ID3D12Fence* f = wait && g_fence && g_fence->GetCompletedValue() < wait ? g_fence : nullptr;
    if (f) {
        // Only the last reference waits. Under g_relLock, so two releases of a busy texture cannot both see another
        // reference left: AddRef, then the caller's Release tells how many others hold it.
        u->AddRef();
        if (CG_REL_ORIG(orig(u)) > 1) {
            const ULONG left = CG_REL_ORIG(orig(u));
            ReleaseSRWLockExclusive(&g_relLock);
            return left;
        }
        f->AddRef();
    }
    bool listed = true;
    try {
        g_releasing.push_back(res);
    } catch (...) {
        listed = false;
    }
    ReleaseSRWLockExclusive(&g_relLock);
    bool keep = false;
    if (f) {
        keep = !cg::WaitFence(f, wait, 2000);
        f->Release();
    }
    // A last reference whose wait timed out is leaked rather than freed under the GPU.
    const ULONG n = keep ? 0 : CG_REL_ORIG(orig(u));
    if (keep && FirstSighting(Fnv(kFnvOffset, "dx12-late-keep", 14)))
        Log("texswap: a texture the layer was still writing or reading was released; it is kept for the session");
    if (listed && Take(&g_relLock)) {
        auto it = std::find(g_releasing.begin(), g_releasing.end(), res);
        if (it != g_releasing.end()) {
            *it = g_releasing.back();
            g_releasing.pop_back();
        }
        ReleaseSRWLockExclusive(&g_relLock);
    }
    return n;
}

// res is alive: the game is recording a copy into it.
bool WatchRelease(ID3D12Resource* res)
{
    void** vt = *reinterpret_cast<void***>(res);
    for (RelSlot& s : g_relSlots)
        if (s.vt.load(std::memory_order_acquire) == vt)
            return !s.failed.load(std::memory_order_acquire);
    Excl lk(&g_relPatchLock);
    RelSlot* slot = nullptr;
    for (RelSlot& s : g_relSlots) {
        void** cur = s.vt.load(std::memory_order_acquire);
        if (cur == vt)
            return !s.failed.load(std::memory_order_acquire);
        if (!cur && !slot)
            slot = &s;
    }
    if (!slot || vt[kVtRelease] == (void*)&HkRelease)
        return false;
    DWORD old = 0;
    if (!VirtualProtect(&vt[kVtRelease], sizeof(void*), PAGE_READWRITE, &old))
        return false;
    // Listed before the hook is visible, so every call through it finds its original.
    slot->orig = vt[kVtRelease];
    slot->vt.store(vt, std::memory_order_release);
    void* prev = InterlockedCompareExchangePointer(&vt[kVtRelease], (void*)&HkRelease, slot->orig);
    DWORD tmp = 0;
    VirtualProtect(&vt[kVtRelease], sizeof(void*), old, &tmp);
    if (prev != slot->orig) {
        // The slot keeps its vtable so later lookups refuse it; orig stays valid for a call that already found it.
        slot->failed.store(true, std::memory_order_release);
        return false;
    }
    return true;
}

void PushRecs(ID3D12GraphicsCommandList* list, const Rec* recs, size_t n)
{
    Excl rl(&g_recLock);
    auto& v = g_recs[list];
    v.insert(v.end(), recs, recs + n);
    g_recListCount = (uint32_t)g_recs.size();
}

// After the game's copy into a texture: a plain full upload makes it a candidate; any copy into a candidate is recorded.
void NoteCopy(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
              const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box)
{
    if (!dst || !dst->pResource || dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        return;
    ID3D12Resource* res = dst->pResource;
    uint64_t serial = 0;
    {
        Shared cl(&g_candLock);
        auto it = g_cands.find(res);
        if (it != g_cands.end())
            serial = it->second.serial;
    }
    if (!serial) {
        if (!src || src->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT || dst->SubresourceIndex || x || y || z)
            return;
        const D3D12_RESOURCE_DESC d = res->GetDesc();
        const D3D12_SUBRESOURCE_FOOTPRINT& fp = src->PlacedFootprint.Footprint;
        const uint32_t f = VkFormatOf(fp.Format);
        if (!Plain(d) || !(IsRgba8(f) || IsBgra8(f)) || fp.Width != d.Width || fp.Height != d.Height || fp.Depth != 1 ||
            (box && (box->left || box->top || box->front || box->right != d.Width || box->bottom != d.Height || box->back != 1)))
            return;
        ID3D12Device* rd = nullptr;
        if (FAILED(res->GetDevice(IID_PPV_ARGS(&rd))) || !rd)
            return;
        const bool same = rd == Device();
        rd->Release();
        if (!same)
            return;
        if (!WatchRelease(res)) {
            if (FirstSighting(Fnv(kFnvOffset, "dx12-late-unwatched", 19)))
                Log("texswap: the late swap search cannot watch the release of a %llux%u texture; textures of its kind are skipped",
                    (unsigned long long)d.Width, d.Height);
            return;
        }
        TagRef tag;
        tag.t = FindTag(res);
        if (!tag.t) {
            tag.t = AttachTag(res);
            if (!tag.t)
                return;
            Excl lk(&g_lock);
            tag.t->uploads = 1;
        }
        Excl cl(&g_candLock);
        auto [it, fresh] = g_cands.try_emplace(res);
        if (fresh) {
            Cand& c = it->second;
            c.serial = ++g_candSerial;
            c.tag = tag.t;
            c.w = (uint32_t)d.Width;
            c.h = d.Height;
            c.vkf = f;
            c.fmt = fp.Format;
            tag.t->candRes = res;
            tag.t->candSerial = c.serial;
            g_candCount = (uint32_t)g_cands.size();
        }
        serial = it->second.serial;
    }
    {
        Excl cl(&g_candLock);
        auto it = g_cands.find(res);
        if (it == g_cands.end() || it->second.serial != serial)
            return;
        it->second.writes++;
        it->second.pending++;
    }
    const Rec r{res, serial, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST, kRecCopy, false};
    PushRecs(list, &r, 1);
}

void NoteBarriers(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    Rec recs[16];
    std::vector<Rec> more;
    size_t k = 0;
    {
        Shared cl(&g_candLock);
        for (UINT i = 0; i < n; ++i) {
            ID3D12Resource* r = nullptr;
            uint8_t kind = kRecUnknown;
            D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_COMMON, after = D3D12_RESOURCE_STATE_COMMON;
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                const D3D12_RESOURCE_TRANSITION_BARRIER& t = b[i].Transition;
                r = t.pResource;
                before = t.StateBefore;
                after = t.StateAfter;
                // Subresource 0 is the whole of a one-mip, one-layer, one-plane texture.
                if (b[i].Flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
                    (t.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || t.Subresource == 0))
                    kind = kRecTransition;
            } else if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                r = b[i].Aliasing.pResourceAfter;
            }
            if (!r)
                continue;
            auto it = g_cands.find(r);
            if (it == g_cands.end())
                continue;
            const Rec x{r, it->second.serial, before, after, kind, false};
            if (k < 16)
                recs[k++] = x;
            else
                more.push_back(x);
        }
    }
    if (k)
        PushRecs(list, recs, k);
    if (!more.empty())
        PushRecs(list, more.data(), more.size());
}

// A reset or new list starts with no records. Records never applied went to a queue whose executes are not seen, or
// nowhere: their textures' states are no longer known, and their copies are no longer pending.
void DropRecs(ID3D12GraphicsCommandList* list)
{
    std::vector<Rec> old;
    Excl rl(&g_recLock);
    auto it = g_recs.find(list);
    if (it == g_recs.end())
        return;
    old.swap(it->second);
    g_recs.erase(it);
    g_recListCount = (uint32_t)g_recs.size();
    Excl cl(&g_candLock);
    for (const Rec& r : old) {
        if (r.applied)
            continue;
        auto ci = g_cands.find(r.res);
        if (ci == g_cands.end() || ci->second.serial != r.serial)
            continue;
        ci->second.known = false;
        if ((r.kind == kRecCopy || r.kind == kRecWrite) && ci->second.pending)
            ci->second.pending--;
    }
}

// Before the lists execute on q, after the layer's work ahead of them. A copy leaves its texture in COPY_DEST, whether
// by a barrier or by promotion from COMMON, which does not decay for a write on a direct queue.
void ApplyRecs(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    Excl rl(&g_recLock);
    Excl cl(&g_candLock);
    for (UINT i = 0; i < n; ++i) {
        if (!lists[i])
            continue;
        auto li = g_recs.find(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
        if (li == g_recs.end())
            continue;
        for (Rec& r : li->second) {
            auto ci = g_cands.find(r.res);
            if (ci == g_cands.end() || ci->second.serial != r.serial)
                continue;
            Cand& c = ci->second;
            if (c.queue && c.queue != q)
                c.mixed = true;
            c.queue = q;
            if (r.kind == kRecTransition) {
                if (c.known && c.state != r.before && FirstSighting(Fnv(kFnvOffset, "dx12-late-state", 15)))
                    Log("texswap: a %ux%u texture's barrier did not start from its tracked state; the game's barrier is followed", c.w,
                        c.h);
                c.state = r.after;
                c.known = true;
            } else if (r.kind == kRecCopy) {
                c.state = D3D12_RESOURCE_STATE_COPY_DEST;
                c.known = true;
                if (!r.applied && c.pending)
                    c.pending--;
            } else {
                c.known = false;
                if (r.kind == kRecWrite && !r.applied && c.pending)
                    c.pending--;
            }
            r.applied = true;
        }
    }
}

// CopyResource into or out of a candidate: its state is no longer known, and a copy into it is new content.
void NoteCopyResource(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src)
{
    Rec recs[2];
    size_t k = 0;
    {
        Excl cl(&g_candLock);
        for (ID3D12Resource* r : {dst, src}) {
            auto it = r ? g_cands.find(r) : g_cands.end();
            if (it == g_cands.end())
                continue;
            uint8_t kind = kRecUnknown;
            if (r == dst) {
                it->second.writes++;
                it->second.pending++;
                kind = kRecWrite;
            }
            recs[k++] = Rec{r, it->second.serial, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON, kind, false};
        }
    }
    if (k)
        PushRecs(list, recs, k);
}

void STDMETHODCALLTYPE HkCopyResource(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src)
{
    ((CopyResourceFn)g_copyRes.orig)(list, dst, src);
    if (t_layer || !g_candCount.load(std::memory_order_relaxed) || g_failed.load(std::memory_order_relaxed))
        return;
    Run("CopyResource", [&] { NoteCopyResource(list, dst, src); });
}

// Evict and MakeResident of candidates, and of heaps, whose placed textures are not known.
constexpr GUID kHeapTagGuid = {0x3f6a91c2, 0x7d58, 0x4e0b, {0x9c, 0x21, 0x5a, 0x84, 0xe3, 0x1f, 0x60, 0xd7}};

// Private data of an evicted heap: its destruction takes the heap off the evicted list.
struct HeapTag final : IUnknown {
    std::atomic<ULONG> refs{1};
    ID3D12Pageable* heap = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out)
            return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown))) {
            AddRef();
            *out = static_cast<IUnknown*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = --refs;
        if (n)
            return n;
        {
            Excl cl(&g_candLock);
            auto h = std::find(g_evictedHeaps.begin(), g_evictedHeaps.end(), heap);
            if (h != g_evictedHeaps.end()) {
                *h = g_evictedHeaps.back();
                g_evictedHeaps.pop_back();
                g_heapsEvicted = (uint32_t)g_evictedHeaps.size();
            }
        }
        delete this;
        return 0;
    }
};

// Evict and MakeResident of candidates, and of heaps, whose placed textures are not known. Returns whether a heap or a
// candidate was named.
bool NoteResidency(UINT n, ID3D12Pageable* const* objs, bool evict, bool* anyHeap)
{
    bool named = false;
    for (UINT i = 0; i < n; ++i) {
        ID3D12Pageable* o = objs[i];
        if (!o)
            continue;
        {
            Excl cl(&g_candLock);
            auto it = g_cands.find(reinterpret_cast<ID3D12Resource*>(o));
            if (it != g_cands.end()) {
                it->second.evicted = evict;
                if (evict)
                    it->second.known = false;
                named = true;
                continue;
            }
        }
        ID3D12Heap* heap = nullptr;
        if (FAILED(o->QueryInterface(IID_PPV_ARGS(&heap))) || !heap)
            continue;
        heap->Release();
        named = true;
        *anyHeap = true;
        // Tagged once; outside g_candLock, as a replaced tag's release takes it.
        UINT size = 0;
        if (evict && o->GetPrivateData(kHeapTagGuid, &size, nullptr) != S_OK) {
            HeapTag* t = new (std::nothrow) HeapTag();
            if (t) {
                t->heap = o;
                o->SetPrivateDataInterface(kHeapTagGuid, t);
                t->Release();
            }
        }
        Excl cl(&g_candLock);
        auto h = std::find(g_evictedHeaps.begin(), g_evictedHeaps.end(), o);
        if (evict && h == g_evictedHeaps.end()) {
            try {
                g_evictedHeaps.push_back(o);
            } catch (...) {
            }
            for (auto& kv : g_cands)
                kv.second.known = false;
        } else if (!evict && h != g_evictedHeaps.end()) {
            *h = g_evictedHeaps.back();
            g_evictedHeaps.pop_back();
        }
        g_heapsEvicted = (uint32_t)g_evictedHeaps.size();
    }
    return named;
}

// Before an Evict: layer work already submitted on the named textures, or on any texture when a heap is named, finishes
// first (2 s at most).
void WaitEvicted(UINT n, ID3D12Pageable* const* objs, bool anyHeap)
{
    if (!g_busyCount.load() || !Take(&g_relLock))
        return;
    uint64_t wait = 0;
    for (const auto& b : g_busy) {
        bool named = anyHeap;
        for (UINT i = 0; i < n && !named; ++i)
            named = objs[i] == static_cast<ID3D12Pageable*>(b.first);
        if (named)
            wait = std::max(wait, b.second);
    }
    ID3D12Fence* f = wait && g_fence && g_fence->GetCompletedValue() < wait ? g_fence : nullptr;
    if (f)
        f->AddRef();
    ReleaseSRWLockExclusive(&g_relLock);
    if (!f)
        return;
    cg::WaitFence(f, wait, 2000);
    f->Release();
}

void RefuseLate(const char* why);

using Barrier7Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT32, const D3D12_BARRIER_GROUP*);

void STDMETHODCALLTYPE HkBarrier7(ID3D12GraphicsCommandList7* list, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    ((Barrier7Fn)g_bar7.orig)(list, n, g);
    if (n && !t_layer)
        RefuseLate("enhanced barriers");
}

HRESULT STDMETHODCALLTYPE HkMakeResident(ID3D12Device* dev, UINT n, ID3D12Pageable* const* objs)
{
    const HRESULT hr = ((ResidencyFn)g_resident.orig)(dev, n, objs);
    if (SUCCEEDED(hr) && n && objs && (g_candCount.load(std::memory_order_relaxed) || g_heapsEvicted.load(std::memory_order_relaxed)))
        Run("MakeResident", [&] {
            bool heap = false;
            NoteResidency(n, objs, false, &heap);
        });
    return hr;
}

// Recorded before the call: once Evict returns the GPU may no longer touch them.
HRESULT STDMETHODCALLTYPE HkEvict(ID3D12Device* dev, UINT n, ID3D12Pageable* const* objs)
{
    if (n && objs && g_candCount.load(std::memory_order_relaxed))
        Run("Evict", [&] {
            bool heap = false;
            if (NoteResidency(n, objs, true, &heap))
                WaitEvicted(n, objs, heap);
        });
    return ((ResidencyFn)g_evict.orig)(dev, n, objs);
}

void STDMETHODCALLTYPE HkBarrier(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    ((BarrierFn)g_bar.orig)(list, n, b);
    if (!n || !b || t_layer || g_failed.load(std::memory_order_relaxed))
        return;
    // Aliased memory can change a texture's content and state without a barrier on it.
    if (!g_lateRefused.load(std::memory_order_relaxed))
        for (UINT i = 0; i < n; ++i)
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                RefuseLate("aliasing barriers");
                break;
            }
    if (!g_candCount.load(std::memory_order_relaxed))
        return;
    Run("ResourceBarrier", [&] { NoteBarriers(list, n, b); });
}

HRESULT STDMETHODCALLTYPE HkReset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* a, ID3D12PipelineState* pso)
{
    const HRESULT hr = ((ResetFn)g_reset.orig)(list, a, pso);
    if (!t_layer && g_recListCount.load(std::memory_order_relaxed) && !g_failed.load(std::memory_order_relaxed))
        Run("Reset", [&] { DropRecs(list); });
    return hr;
}

HRESULT STDMETHODCALLTYPE HkCreateList(ID3D12Device* dev, UINT mask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* a,
                                       ID3D12PipelineState* pso, REFIID riid, void** out)
{
    const HRESULT hr = ((CreateListFn)g_mkList.orig)(dev, mask, type, a, pso, riid, out);
    // A new list may have the address of one released before it was reset.
    if (SUCCEEDED(hr) && out && *out && g_recListCount.load(std::memory_order_relaxed) && !g_failed.load(std::memory_order_relaxed))
        Run("CreateCommandList", [&] { DropRecs(static_cast<ID3D12GraphicsCommandList*>(*out)); });
    return hr;
}

// ---------------------------------------------------------------- hooks

void STDMETHODCALLTYPE HkCopy(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                              const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box)
{
    ((CopyTexFn)g_copy.orig)(list, dst, x, y, z, src, box);
    if (g_failed.load(std::memory_order_relaxed) || cg::dx12::InOverlayFrame())
        return;
    Run("CopyTextureRegion", [&] {
        Inspect(dst, x, y, z, src, box);
        if (g_lateOk.load(std::memory_order_relaxed) && !g_lateRefused.load(std::memory_order_relaxed) && !t_layer)
            NoteCopy(list, dst, x, y, z, src, box);
    });
}

void STDMETHODCALLTYPE HkSrv(ID3D12Device* dev, ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* vd,
                             D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    ID3D12Resource* use = res;
    if (res && g_cfg.enabled && !g_failed.load(std::memory_order_relaxed) && !cg::dx12::InOverlayFrame())
        Run("CreateShaderResourceView", [&] {
            if (GameDevice(dev))
                use = ViewTarget(res, vd);
        });
    ((CreateSrvFn)g_srv.orig)(dev, use, vd, h);
    if (use != res)
        use->Release();
}

std::atomic<uint32_t> g_otherCreates[5];
constexpr const char* kCreateName[5] = {"CreateCommittedResource1", "CreateCommittedResource2", "CreatePlacedResource1",
                                        "CreateCommittedResource3", "CreatePlacedResource2"};

void RefuseLate(const char* why)
{
    if (g_lateOk.load() && !g_lateRefused.exchange(true))
        Log("texswap: the game uses %s; the late swap search is off for the session", why);
}

void NoteCreate(int which, D3D12_RESOURCE_DIMENSION dim, uint64_t w, uint32_t h, DXGI_FORMAT f, HRESULT hr)
{
    if (dim == D3D12_RESOURCE_DIMENSION_BUFFER || FAILED(hr))
        return;
    if (which == 3 || which == 4)
        RefuseLate("textures with enhanced barrier layouts");
    const uint32_t n = g_otherCreates[which].fetch_add(1, std::memory_order_relaxed);
    if (n < 4 || n == 64 || n == 1024)
        Log("texswap: texture %llux%u fmt=%d made through %s (%u so far); uploads into it are still checked at the copy",
            (unsigned long long)w, h, (int)f, kCreateName[which], n + 1);
}

HRESULT STDMETHODCALLTYPE HkCommitted1(ID3D12Device4* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                       const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv,
                                       ID3D12ProtectedResourceSession* ps, REFIID riid, void** out)
{
    const HRESULT hr = ((Committed1Fn)g_cc1.orig)(dev, hp, hf, d, st, cv, ps, riid, out);
    if (d)
        Run("CreateCommittedResource1", [&] { NoteCreate(0, d->Dimension, d->Width, d->Height, d->Format, hr); });
    return hr;
}

HRESULT STDMETHODCALLTYPE HkCommitted2(ID3D12Device8* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                       const D3D12_RESOURCE_DESC1* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv,
                                       ID3D12ProtectedResourceSession* ps, REFIID riid, void** out)
{
    const HRESULT hr = ((Committed2Fn)g_cc2.orig)(dev, hp, hf, d, st, cv, ps, riid, out);
    if (d)
        Run("CreateCommittedResource2", [&] { NoteCreate(1, d->Dimension, d->Width, d->Height, d->Format, hr); });
    return hr;
}

HRESULT STDMETHODCALLTYPE HkPlaced1(ID3D12Device8* dev, ID3D12Heap* heap, UINT64 off, const D3D12_RESOURCE_DESC1* d,
                                    D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out)
{
    const HRESULT hr = ((Placed1Fn)g_cp1.orig)(dev, heap, off, d, st, cv, riid, out);
    if (d)
        Run("CreatePlacedResource1", [&] { NoteCreate(2, d->Dimension, d->Width, d->Height, d->Format, hr); });
    return hr;
}

HRESULT STDMETHODCALLTYPE HkCommitted3(ID3D12Device10* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                       const D3D12_RESOURCE_DESC1* d, D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* cv,
                                       ID3D12ProtectedResourceSession* ps, UINT32 nf, DXGI_FORMAT* fs, REFIID riid, void** out)
{
    const HRESULT hr = ((Committed3Fn)g_cc3.orig)(dev, hp, hf, d, layout, cv, ps, nf, fs, riid, out);
    if (d)
        Run("CreateCommittedResource3", [&] { NoteCreate(3, d->Dimension, d->Width, d->Height, d->Format, hr); });
    return hr;
}

HRESULT STDMETHODCALLTYPE HkPlaced2(ID3D12Device10* dev, ID3D12Heap* heap, UINT64 off, const D3D12_RESOURCE_DESC1* d,
                                    D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* cv, UINT32 nf, DXGI_FORMAT* fs, REFIID riid,
                                    void** out)
{
    const HRESULT hr = ((Placed2Fn)g_cp2.orig)(dev, heap, off, d, layout, cv, nf, fs, riid, out);
    if (d)
        Run("CreatePlacedResource2", [&] { NoteCreate(4, d->Dimension, d->Width, d->Height, d->Format, hr); });
    return hr;
}

// orig is set before the hook is visible to other threads. Never restored: the module is pinned.
bool Patch(VSlot& s, void** slot, void* hook)
{
    s.slot = slot;
    void* cur = *slot;
    if (cur == hook)
        return false;
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    s.orig = cur;
    void* prev = InterlockedCompareExchangePointer(slot, hook, cur);
    DWORD tmp = 0;
    VirtualProtect(slot, sizeof(void*), old, &tmp);
    if (prev != cur) {
        s.orig = nullptr;
        return false;
    }
    return true;
}

// Patches slot n of the vtable of dev's interface I, when the device has that interface.
template <class I>
const char* PatchVia(ID3D12Device* dev, VSlot& s, int n, void* hook)
{
    I* i = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(I), (void**)&i)) || !i)
        return "absent";
    void** vt = *reinterpret_cast<void***>(i);
    const bool ok = Patch(s, &vt[n], hook);
    i->Release();
    return ok ? "ok" : "FAILED";
}

bool InstallLocked(ID3D12Device* dev)
{
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    void** listVt = nullptr;
    void** list7Vt = nullptr;
    if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
        SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)))) {
        listVt = *reinterpret_cast<void***>(list);
        ID3D12GraphicsCommandList7* l7 = nullptr;
        if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l7))) && l7) {
            list7Vt = *reinterpret_cast<void***>(l7);
            l7->Release();
        }
    }
    if (list)
        list->Release();
    if (alloc)
        alloc->Release();
    if (!listVt) {
        Log("texswap: no command list for the DX12 hooks; texture swap unavailable");
        return false;
    }
    void** devVt = *reinterpret_cast<void***>(dev);
    const bool copy = Patch(g_copy, &listVt[kVtCopyTex], (void*)&HkCopy);
    const bool srv = Patch(g_srv, &devVt[kVtCreateSrv], (void*)&HkSrv);
    if (!copy || !srv) {
        Log("texswap: DX12 hooks failed (CopyTextureRegion %s, CreateShaderResourceView %s); texture swap unavailable",
            copy ? "ok" : "FAILED", srv ? "ok" : "FAILED");
        // A hook already in stays: with g_installed unset it only passes calls through.
        return false;
    }
    if (g_cfg.enabled && g_cfg.late) {
        const bool bar = Patch(g_bar, &listVt[kVtBarrier], (void*)&HkBarrier);
        const bool reset = Patch(g_reset, &listVt[kVtReset], (void*)&HkReset);
        const bool mk = Patch(g_mkList, &devVt[kVtCreateList], (void*)&HkCreateList);
        const bool cr = Patch(g_copyRes, &listVt[kVtCopyResource], (void*)&HkCopyResource);
        const bool res = Patch(g_resident, &devVt[kVtMakeResident], (void*)&HkMakeResident);
        const bool ev = Patch(g_evict, &devVt[kVtEvict], (void*)&HkEvict);
        // Without the interface the game cannot call Barrier.
        const bool b7 = !list7Vt || Patch(g_bar7, &list7Vt[kVtBarrier7], (void*)&HkBarrier7);
        g_lateOk = bar && reset && mk && cr && res && ev && b7;
        if (!g_lateOk)
            Log("texswap: late swap search off on DX12 (ResourceBarrier %s, Reset %s, CreateCommandList %s, CopyResource %s, "
                "MakeResident %s, Evict %s, Barrier %s)",
                bar ? "ok" : "FAILED", reset ? "ok" : "FAILED", mk ? "ok" : "FAILED", cr ? "ok" : "FAILED", res ? "ok" : "FAILED",
                ev ? "ok" : "FAILED", b7 ? "ok" : "FAILED");
    }
    const char* c1 = PatchVia<ID3D12Device4>(dev, g_cc1, kVtCreateCommitted1, (void*)&HkCommitted1);
    const char* c2 = PatchVia<ID3D12Device8>(dev, g_cc2, kVtCreateCommitted2, (void*)&HkCommitted2);
    const char* p1 = PatchVia<ID3D12Device8>(dev, g_cp1, kVtCreatePlaced1, (void*)&HkPlaced1);
    const char* c3 = PatchVia<ID3D12Device10>(dev, g_cc3, kVtCreateCommitted3, (void*)&HkCommitted3);
    const char* p2 = PatchVia<ID3D12Device10>(dev, g_cp2, kVtCreatePlaced2, (void*)&HkPlaced2);
    Log("texswap: DX12 resource-creation watch: CreateCommittedResource1 %s, CreateCommittedResource2 %s, CreatePlacedResource1 %s, "
        "CreateCommittedResource3 %s, CreatePlacedResource2 %s",
        c1, c2, p1, c3, p2);
    return true;
}

#ifdef CG_TEST
// Debug-layer messages of the game's device, written to the overlay log for the validation pass.
void DrainMessages()
{
    static std::atomic<bool> busy{false};
    ID3D12Device* dev = Device();
    if (!dev || busy.exchange(true))
        return;
    ID3D12InfoQueue* iq = nullptr;
    static std::atomic<bool> told{false};
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&iq))) || !iq) {
        if (!told.exchange(true))
            Log("texswap: test: no D3D12 debug layer on this device");
        busy = false;
        return;
    }
    if (!told.exchange(true))
        Log("texswap: test: D3D12 debug layer messages are read");
    const UINT64 n = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < n; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0 || len > 65536)
            continue;
        std::vector<uint8_t> buf(len);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        // 820: no clear value at creation; 1361: comparison func on a point sampler. Both are wgpu's and harmless.
        if (SUCCEEDED(iq->GetMessage(i, m, &len)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && m->ID != 820 && m->ID != 1361)
            Log("texswap: test: d3d12 %s #%d: %.*s", m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "ERROR" : "WARNING", (int)m->ID,
                (int)m->DescriptionByteLength, m->pDescription);
    }
    iq->ClearStoredMessages();
    iq->Release();
    busy = false;
}
#endif

} // namespace

bool Install(ID3D12Device* dev)
{
    if (!dev)
        return false;
    EnsureConfig();
    if (!g_cfg.enabled && !g_cfg.log) {
        g_cfgOff = true;
        Log("texswap: DX12 hooks not installed (overlay.ini [texswap] enabled=0)");
        return false;
    }
    g_backendGuarded = true;
    bool ok = false;
    unsigned long code = 0;
    void* addr = nullptr;
    struct Ctx {
        ID3D12Device* dev;
        bool* ok;
    } ctx{dev, &ok};
    if (!RunGuarded([](void* p) { auto* c = static_cast<Ctx*>(p); *c->ok = InstallLocked(c->dev); }, &ctx, &code, &addr)) {
        TurnOff("hook install", code);
        return false;
    }
    if (!ok)
        return false;
    g_state = g_cfg.enabled ? (g_cfg.log ? OnWithLog : On) : LogOnly;
    g_installed = true;
    Log("texswap: upload hooks on, DX12 (swap=%d log=%d dump=%u promote=%zu live=%d late=%d)", g_cfg.enabled, g_cfg.log,
        g_cfg.dump, g_cfg.promote.size(), g_cfg.enabled, g_cfg.late);
#ifdef CG_TEST
    if (g_cfg.enabled)
        LoadSeed();
#endif
    return true;
}

void BeforeExecute(ID3D12CommandQueue* q, ExecuteFn orig, UINT n, ID3D12CommandList* const* lists)
{
    if (!g_installed.load(std::memory_order_relaxed) || g_failed.load(std::memory_order_relaxed))
        return;
#ifdef CG_TEST
    Run("debug messages", [] { DrainMessages(); });
#endif
    g_textFrameUs.store(0, std::memory_order_relaxed);
    const bool live = g_fillCount.load(std::memory_order_relaxed) ||
                      (g_ownCount.load(std::memory_order_relaxed) &&
                       (g_seenGen.load(std::memory_order_relaxed) != g_regGen.load() || g_syncRetry.load(std::memory_order_relaxed) ||
                        g_waitSubmitCount.load(std::memory_order_relaxed) ||
                        (g_waitArtCount.load(std::memory_order_relaxed) &&
                         g_seenReady.load(std::memory_order_relaxed) != StreamReadyGen())));
    const bool text = g_textActive.load(std::memory_order_relaxed) || g_pageCount.load(std::memory_order_relaxed) ||
                      g_textDeadCount.load(std::memory_order_relaxed) || g_textOpCount.load(std::memory_order_relaxed) ||
                      g_textIdleWork.load(std::memory_order_relaxed);
    const bool late = g_lateOk.load(std::memory_order_relaxed) &&
                      (g_lateBusy.load(std::memory_order_relaxed) || g_busyCount.load(std::memory_order_relaxed) ||
                       (g_candCount.load(std::memory_order_relaxed) && g_lateGen.load(std::memory_order_relaxed) != g_regGen.load()));
    if (live || text || late || g_pendingCount.load(std::memory_order_relaxed) || g_graveCount.load(std::memory_order_relaxed) ||
        g_inflightCount.load(std::memory_order_relaxed))
        Run("ExecuteCommandLists", [&] { ExecuteWork(q, orig); });
    if (n && lists && g_recListCount.load(std::memory_order_relaxed) && !g_failed.load(std::memory_order_relaxed))
        Run("ExecuteCommandLists", [&] { ApplyRecs(q, n, lists); });
}

void DeviceLost(uint32_t waitMs)
{
    if (!g_installed.load() || g_failed.load())
        return;
    Run("device loss", [waitMs] { DropDevice(waitMs); });
}

void Presents(ID3D12Device* dev)
{
    if (!g_installed.load() || g_failed.load() || !Device() || Device() == dev)
        return;
    Log("texswap: the game presents with another DX12 device than the one it uploaded with first");
    Run("first present", [] { DropDevice(kDropWaitMs); });
}

#ifdef CG_TEST
bool TestRemoveDevice()
{
    bool done = false;
    Run("test device removal", [&] {
        Excl ex(&g_execLock);
        ID3D12Device5* d5 = nullptr;
        ID3D12Device* dev = Device();
        if (dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d5))) && d5) {
            d5->RemoveDevice();
            d5->Release();
            done = true;
        }
    });
    return done;
}

ID3D12Fence* g_testGate = nullptr;

bool TestBlockQueue()
{
    bool done = false;
    Run("test queue block", [&] {
        Excl ex(&g_execLock);
        ID3D12Device* dev = Device();
        if (!dev || !g_queueRef || g_testGate)
            return;
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_testGate))))
            return;
        done = SUCCEEDED(g_queueRef->Wait(g_testGate, 1));
    });
    return done;
}

bool TestUnblockQueue()
{
    if (!g_testGate)
        return false;
    const bool ok = SUCCEEDED(g_testGate->Signal(1));
    g_testGate->Release();
    g_testGate = nullptr;
    return ok;
}
#endif

int32_t ApiState()
{
    if (g_installed.load() && !g_failed.load())
        return Current();
    return g_cfgOff.load() ? int32_t(texswap::Off) : api::kTexSwapUnavailable;
}

} // namespace cg::texswap::d3d

namespace cg::texswap::core::dx {

void AddShown(const Entry& e, Shown* out)
{
    if (!d3d::g_installed.load() || d3d::g_failed.load() || !d3d::Take(&d3d::g_lock))
        return;
    for (auto& o : d3d::g_owns) {
        const uint32_t gw = o->w / o->k, gh = o->h / o->k;
        if (!KeyMatches(e.key, gw, gh, o->vkf, o->exact, o->mask))
            continue;
        out->loaded = 1;
        const Entry* want = Desired(gw, gh, o->vkf, o->exact, o->mask);
        if (o->shown == e.id)
            out->scale = std::max(out->scale, o->k);
        else if (!o->failed && want == &e)
            out->pending = 1;
        if (o->noHd)
            out->flags |= kShownNoHd;
        if (want && want != &e)
            out->flags |= kShownOther;
    }
    ReleaseSRWLockExclusive(&d3d::g_lock);
}

void TextTotals(uint32_t* alive, uint32_t* hdKb)
{
    if (d3d::g_failed.load())
        return;
    *alive += d3d::g_pageCount.load();
    *hdKb += (uint32_t)(d3d::g_hdBytes.load() >> 10);
}

void Prewarm(uint32_t k)
{
    if (!d3d::g_installed.load() || d3d::g_failed.load())
        return;
    if (!d3d::Device()) {
        d3d::g_prewarmK = k;
        return;
    }
    d3d::Run("text prewarm", [k] { d3d::PrewarmText(k); });
}

#ifdef CG_TEST
void TextInternals(uint64_t out[12])
{
    if (d3d::g_failed.load() || !d3d::Take(&d3d::g_resLock))
        return;
    for (auto& ring : d3d::g_rings)
        out[6] += ring.map ? 1 : 0;
    out[7] += d3d::g_textSlots.size();
    ReleaseSRWLockExclusive(&d3d::g_resLock);
}
#endif

} // namespace cg::texswap::core::dx
