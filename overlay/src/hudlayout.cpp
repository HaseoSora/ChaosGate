#include "hudlayout.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include "crt.h"
#include "log.h"
#include "renderer.h"
#include "ultrawide.h"

namespace cg::hudlayout {
namespace {

// p -> p * scale + (x, y), in HUD target units.
struct Transform {
    float scale = 1, x = 0, y = 0;
    bool hidden = false;
    bool Identity() const { return !hidden && scale == 1 && x == 0 && y == 0; }
    bool operator==(const Transform& o) const { return scale == o.scale && x == o.x && y == o.y && hidden == o.hidden; }
};

struct Layout {
    uint32_t count = 0;
    // Any group that is moved, scaled or hidden.
    bool active = false;
    bool interactive = false;
    Group groups[kMaxGroups];
    bool moved[kMaxGroups];
};

// On: plugins with API level 23 can move the HUD.
constexpr bool kAvailable = true;
// Readers take a snapshot pointer and use it for one call; a writer fills the next slot. A reader would have to stay
// inside one call across seven layout changes to see a slot rewritten.
constexpr uint32_t kSlots = 8;
Layout g_layouts[kSlots];
std::atomic<const Layout*> g_layout{&g_layouts[0]};
uint32_t g_nextSlot = 1;
std::mutex g_writeLock;

std::atomic<bool> g_hooks{false};

// GetTickCount64 of the last scissor each group matched, and the ultrawide side it was drawn on.
std::atomic<uint64_t> g_groupSeen[kMaxGroups];
std::atomic<int8_t> g_groupSide[kMaxGroups];

// Clip discovery runs while a plugin asked for the list in the last few seconds.
std::atomic<uint64_t> g_discoverUntil{0};

// Hook fast path. Bit 0: the layout has groups. Bit 1: clip discovery is on. Bit 2: a cleared layout is still put back
// in lists recorded before it. Bit 3: clip overrides are set. The rest counts each time all were off and one turned
// on, so older tracks are dropped.
constexpr uint32_t kGroupsLive = 1, kDiscoverLive = 2, kDrainLive = 4, kClipsLive = 8, kLiveBits = 15, kEpochStep = 16;

// Clip overrides, published like the layout: a writer fills the next slot.
struct Clips {
    uint32_t count = 0;
    ClipOverride items[kMaxClipOverrides];
};
Clips g_clipSets[kSlots];
std::atomic<const Clips*> g_clips{&g_clipSets[0]};
uint32_t g_nextClips = 1;
std::atomic<uint32_t> g_clipHits{0};
std::atomic<uint32_t> g_live{0};
std::atomic<uint64_t> g_drainUntil{0};
constexpr uint64_t kDrainMs = 500;
struct SeenEntry {
    Seen seen;
    uint64_t last;
};
std::mutex g_seenLock;
SeenEntry g_seen[kMaxSeen];
uint32_t g_seenCount = 0;

// Where ultrawide draws a group before it is moved: x * k, plus hudOffset for the centre and twice that for the right.
struct Wide {
    bool on = false;
    float k = 1;
    double hudOffset = 0;
};

float StockLeft(const Group& g, int side, const Wide& w)
{
    return w.on ? float(g.left * double(w.k) + w.hudOffset * (1 + side)) : float(g.left);
}
float StockRight(const Group& g, int side, const Wide& w)
{
    return w.on ? float(g.right * double(w.k) + w.hudOffset * (1 + side)) : float(g.right);
}

Transform MakeTransform(const Group& g, int side, const Wide& w)
{
    Transform t;
    t.hidden = (g.flags & kHidden) != 0;
    t.scale = g.scale;
    t.x = StockLeft(g, side, w) * (1 - g.scale) + g.offsetX;
    t.y = float(g.top) * (1 - g.scale) + g.offsetY;
    return t;
}

bool Matches(const Rule& r, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    return left >= r.minLeft && left <= r.maxLeft && top >= r.minTop && top <= r.maxTop && right >= r.minRight &&
           right <= r.maxRight && bottom >= r.minBottom && bottom <= r.maxBottom;
}

int FindGroup(const Layout& l, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    for (uint32_t i = 0; i < l.count; ++i) {
        const Group& g = l.groups[i];
        for (uint32_t r = 0; r < g.ruleCount; ++r)
            if (Matches(g.rules[r], left, top, right, bottom))
                return int(i);
    }
    return -1;
}

Viewport Apply(const Viewport& v, const Transform& t)
{
    return {v.x * t.scale + t.x, v.y * t.scale + t.y, v.width * t.scale, v.height * t.scale, v.minDepth, v.maxDepth};
}

// Vulkan's viewportBoundsRange and D3D12's viewport bounds both cover at least [-32768, 32767].
bool Fits(const Viewport& v)
{
    constexpr float kMin = -32767, kMax = 32767;
    const auto in = [](float a, float b) { return std::min(a, b) >= kMin && std::max(a, b) <= kMax; };
    return in(v.x, v.x + v.width) && in(v.y, v.y + v.height);
}

// Scissor edges stay within [0, kMaxEdge] so right - left fits a VkExtent2D and D3D12_RECT without overflow.
constexpr float kMaxEdge = 65536;

int32_t Edge(float v) { return v > 0 ? int32_t(std::min(v, kMaxEdge)) : 0; }

void ApplyRect(const Transform& t, float left, float top, float right, float bottom, ScissorOut& out)
{
    out.remap = true;
    if (t.hidden) {
        out.left = out.top = out.right = out.bottom = 0;
        return;
    }
    out.left = Edge(std::floor(left * t.scale + t.x));
    out.top = Edge(std::floor(top * t.scale + t.y));
    out.right = std::max(out.left, Edge(std::ceil(right * t.scale + t.x)));
    out.bottom = std::max(out.top, Edge(std::ceil(bottom * t.scale + t.y)));
}

struct Track {
    const void* list = nullptr;
    uint32_t epoch = 0;
    bool hud = false;
    // Target units per HUD unit.
    float unit = 1;
    bool haveGame = false;
    Viewport game{};
    // The transform the viewport set last was made with; Identity when it is the game's (or ultrawide's) own.
    Transform applied;
    // Ultrawide: the viewport X the applied transform was made from.
    float wideX = 0;
};
// A command buffer or list records on one thread at a time.
thread_local Track t_track[4];
thread_local unsigned t_next;

Track* FindTrack(const void* list, uint32_t live)
{
    const uint32_t epoch = live / kEpochStep;
    for (Track& t : t_track) {
        if (t.list != list)
            continue;
        if (t.epoch == epoch)
            return &t;
        t.list = nullptr;
        return nullptr;
    }
    return nullptr;
}

Track& TrackFor(const void* list, uint32_t live)
{
    if (Track* t = FindTrack(list, live))
        return *t;
    Track& t = t_track[t_next++ & 3];
    t = Track{};
    t.list = list;
    t.epoch = live / kEpochStep;
    return t;
}

bool Discovering() { return GetTickCount64() < g_discoverUntil.load(); }

void SetLive(uint32_t bit, bool on)
{
    uint32_t v = g_live.load();
    for (;;) {
        uint32_t next = on ? v | bit : v & ~bit;
        if (on && !(v & kLiveBits))
            next += kEpochStep;
        if (next == v || g_live.compare_exchange_weak(v, next))
            return;
    }
}

bool Draining() { return GetTickCount64() < g_drainUntil.load(); }

// Recording thread. Ends discovery and draining once their time is up; the setters renew the time before the bit.
uint32_t Live()
{
    const uint32_t v = g_live.load(std::memory_order_relaxed);
    if ((v & kDiscoverLive) && !Discovering()) {
        SetLive(kDiscoverLive, false);
        if (Discovering())
            SetLive(kDiscoverLive, true);
    }
    if ((v & kDrainLive) && !Draining()) {
        SetLive(kDrainLive, false);
        if (Draining())
            SetLive(kDrainLive, true);
    }
    return g_live.load(std::memory_order_relaxed);
}

// Puts the game's viewport back on a list a cleared or refused move left moved.
bool Restore(Track* t, const Viewport& base, ScissorOut& out)
{
    if (!t || t->applied.Identity())
        return false;
    t->applied = Transform{};
    out.setViewport = true;
    out.viewport = base;
    return true;
}

void Record(int32_t left, int32_t top, int32_t right, int32_t bottom, int group)
{
    const uint64_t now = GetTickCount64();
    std::lock_guard lock(g_seenLock);
    for (uint32_t i = 0; i < g_seenCount; ++i) {
        Seen& s = g_seen[i].seen;
        if (s.left == left && s.top == top && s.right == right && s.bottom == bottom) {
            ++s.hits;
            s.group = group;
            g_seen[i].last = now;
            return;
        }
    }
    uint32_t slot = g_seenCount;
    if (slot == kMaxSeen) {
        slot = 0;
        for (uint32_t i = 1; i < kMaxSeen; ++i)
            if (g_seen[i].last < g_seen[slot].last)
                slot = i;
    } else {
        ++g_seenCount;
    }
    g_seen[slot] = {{left, top, right, bottom, 1, group}, now};
}

bool InRange(int32_t v, int32_t size) { return v >= -size && v <= 2 * size; }

bool Valid(const Group& g)
{
    if (!(g.scale >= 0.25f && g.scale <= 4.0f) || !std::isfinite(g.offsetX) || !std::isfinite(g.offsetY) ||
        std::fabs(g.offsetX) > 2 * kHudWidth || std::fabs(g.offsetY) > 2 * kHudHeight)
        return false;
    if (g.ruleCount == 0 || g.ruleCount > kMaxRules || g.right <= g.left || g.bottom <= g.top)
        return false;
    return InRange(g.left, kHudWidth) && InRange(g.right, kHudWidth) && InRange(g.top, kHudHeight) &&
           InRange(g.bottom, kHudHeight);
}

ultrawide::Backend ActiveBackend() { return renderer::Active() == renderer::Dx12 ? ultrawide::Dx : ultrawide::Vk; }

Wide WideNow()
{
    Wide w;
    if (ultrawide::Enabled())
        w.on = ultrawide::HudGeometry(ActiveBackend(), w.k, w.hudOffset);
    return w;
}

// The HUD target's place in a window of this client size: the whole window under ultrawide, else the game's picture.
void Area(const Wide& w, float width, float height, float& x, float& y, float& aw, float& ah)
{
    if (w.on) {
        x = y = 0;
        aw = width;
        ah = height;
        return;
    }
    const crt::State c = crt::Get();
    crt::Picture(c.available ? c.aspect : 0xFF, width, height, &x, &y, &aw, &ah);
}

} // namespace

bool Enabled()
{
    static const bool enabled = [] {
        if (!kAvailable)
            return false;
        const std::wstring ini = HomeDir() + L"\\overlay.ini";
        const bool on = GetPrivateProfileIntW(L"hudlayout", L"enabled", 0, ini.c_str()) == 1;
        if (on)
            Log("hudlayout: on");
        return on;
    }();
    return enabled;
}

uint8_t State()
{
    if (!Enabled())
        return 0;
    return g_hooks.load(std::memory_order_relaxed) ? 1 : 3;
}

void HooksInstalled()
{
    if (!g_hooks.exchange(true))
        Log("hudlayout: HUD hooks installed");
}

bool Set(const Group* groups, uint32_t count)
{
    if (!Enabled() || count > kMaxGroups || (count && !groups))
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!Valid(groups[i]))
            return false;
    std::lock_guard lock(g_writeLock);
    Layout& l = g_layouts[g_nextSlot];
    g_nextSlot = (g_nextSlot + 1) % kSlots;
    l.count = count;
    l.active = false;
    l.interactive = false;
    for (uint32_t i = 0; i < count; ++i) {
        const Group& g = groups[i];
        l.groups[i] = g;
        l.moved[i] = (g.flags & kHidden) || g.scale != 1 || g.offsetX != 0 || g.offsetY != 0;
        l.active |= l.moved[i];
        l.interactive |= l.moved[i] && !(g.flags & kHidden) && (g.flags & kInteractive);
    }
    const Layout* old = g_layout.load(std::memory_order_relaxed);
    const bool wasActive = old->active;
    for (uint32_t i = 0; i < kMaxGroups; ++i) {
        const bool same = i < count && i < old->count && old->groups[i].ruleCount == l.groups[i].ruleCount &&
            !std::memcmp(old->groups[i].rules, l.groups[i].rules, sizeof(Rule) * l.groups[i].ruleCount);
        if (!same) {
            g_groupSeen[i].store(0, std::memory_order_relaxed);
            g_groupSide[i].store(0, std::memory_order_relaxed);
        }
    }
    g_layout.store(&l, std::memory_order_release);
    if (!count && wasActive) {
        g_drainUntil.store(GetTickCount64() + kDrainMs);
        SetLive(kDrainLive, true);
    }
    SetLive(kGroupsLive, count != 0);
    return true;
}

bool SetClipOverrides(const ClipOverride* items, uint32_t count)
{
    if (!Enabled() || count > kMaxClipOverrides || (count && !items))
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        const ClipOverride& c = items[i];
        if (c.right <= c.left || c.bottom <= c.top || !InRange(c.left, kHudWidth) || !InRange(c.right, kHudWidth) ||
            !InRange(c.top, kHudHeight) || !InRange(c.bottom, kHudHeight))
            return false;
    }
    std::lock_guard lock(g_writeLock);
    Clips& c = g_clipSets[g_nextClips];
    g_nextClips = (g_nextClips + 1) % kSlots;
    c.count = count;
    for (uint32_t i = 0; i < count; ++i)
        c.items[i] = items[i];
    g_clips.store(&c, std::memory_order_release);
    g_clipHits.store(0, std::memory_order_relaxed);
    SetLive(kClipsLive, count != 0);
    return true;
}

uint32_t ClipOverrideHits() { return g_clipHits.load(std::memory_order_relaxed); }

uint32_t SeenGroups()
{
    const uint64_t now = GetTickCount64();
    uint32_t bits = 0;
    for (uint32_t i = 0; i < kMaxGroups; ++i) {
        const uint64_t at = g_groupSeen[i].load(std::memory_order_relaxed);
        if (at && now - at < 500)
            bits |= 1u << i;
    }
    return bits;
}

uint32_t SeenClips(Seen* out, uint32_t max)
{
    const uint64_t now = GetTickCount64();
    g_discoverUntil.store(now + 3000);
    if (Enabled())
        SetLive(kDiscoverLive, true);
    SeenEntry copy[kMaxSeen];
    uint32_t n = 0;
    {
        std::lock_guard lock(g_seenLock);
        for (uint32_t i = 0; i < g_seenCount; ++i)
            if (now - g_seen[i].last < 1000)
                copy[n++] = g_seen[i];
    }
    std::sort(copy, copy + n, [](const SeenEntry& a, const SeenEntry& b) { return a.seen.hits > b.seen.hits; });
    n = std::min(n, max);
    for (uint32_t i = 0; i < n && out; ++i)
        out[i] = copy[i].seen;
    return out ? n : 0;
}

void Reset(const void* list)
{
    const uint32_t live = g_live.load(std::memory_order_relaxed);
    if (!(live & kLiveBits))
        return;
    if (Track* t = FindTrack(list, live))
        t->list = nullptr;
}

float HudUnit(const Viewport& v, bool flipped)
{
    if (v.x != 0 || v.minDepth != 0 || v.maxDepth != 1 || !(v.width >= 512))
        return 0;
    const float height = flipped ? -v.height : v.height;
    if (v.y != (flipped ? height : 0))
        return 0;
    const float k = v.width / 512;
    if (k != std::floor(k) || k > 8 || height != 448 * k)
        return 0;
    return k / 8;
}

bool OnViewport(const void* list, const Viewport& game, float hudUnit, Viewport& out)
{
    const bool hudViewport = hudUnit > 0;
    if (!(g_live.load(std::memory_order_relaxed) & kLiveBits))
        return false;
    const uint32_t live = Live();
    const Layout* l = g_layout.load(std::memory_order_acquire);
    Track& t = TrackFor(list, live);
    t.hud = hudViewport;
    t.unit = hudViewport ? hudUnit : 1;
    t.haveGame = true;
    t.game = game;
    // Nothing moved: the game's viewport stands, the track only keeps the unit for marking drawn groups.
    if (!l->active && !(live & kDiscoverLive)) {
        t.applied = Transform{};
        return false;
    }
    if (!hudViewport)
        t.applied = Transform{};
    if (t.applied.Identity())
        return false;
    out = Apply(game, t.applied);
    if (Fits(out))
        return true;
    t.applied = Transform{};
    return false;
}

bool OnScissor(const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom, ScissorOut& out)
{
    out = {};
    if (!(g_live.load(std::memory_order_relaxed) & kLiveBits))
        return false;
    const uint32_t live = Live();
    const Layout* l = g_layout.load(std::memory_order_acquire);
    const bool discovering = (live & kDiscoverLive) != 0;
    Track* t = FindTrack(list, live);
    const float unit = t && t->hud ? t->unit : 1;
    const auto hud = [unit](int32_t v) { return int32_t(std::lround(v / unit)); };
    const int32_t hl = hud(left), ht = hud(top), hr = hud(right), hb = hud(bottom);
    // A clip override: the game's viewport (put back if a group had moved it), the override's rect.
    if ((live & kClipsLive) && t && t->hud && t->haveGame) {
        const Clips* c = g_clips.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < c->count; ++i) {
            if (!Matches(c->items[i].match, hl, ht, hr, hb))
                continue;
            g_clipHits.fetch_add(1, std::memory_order_relaxed);
            if (live & kDiscoverLive)
                Record(hl, ht, hr, hb, -1);
            Restore(t, t->game, out);
            const ClipOverride& o = c->items[i];
            out.remap = true;
            out.left = Edge(std::floor(o.left * unit));
            out.top = Edge(std::floor(o.top * unit));
            out.right = std::max(out.left, Edge(std::ceil(o.right * unit)));
            out.bottom = std::max(out.top, Edge(std::ceil(o.bottom * unit)));
            return true;
        }
    }
    // With groups set but none moved, only which groups are drawn is noted, for the editor.
    if (!l->count && !discovering)
        return t && t->hud && t->haveGame && Restore(t, t->game, out);
    const int group = FindGroup(*l, hl, ht, hr, hb);
    if (group >= 0) {
        g_groupSeen[group].store(GetTickCount64(), std::memory_order_relaxed);
        g_groupSide[group].store(0, std::memory_order_relaxed);
    }
    if (discovering && t && t->hud)
        Record(hl, ht, hr, hb, group);
    if (!t || !t->hud || !t->haveGame)
        return false;
    Transform want = group >= 0 && l->moved[group] ? MakeTransform(l->groups[group], 0, Wide{}) : Transform{};
    want.x *= unit;
    want.y *= unit;
    if (!want.Identity() && !Fits(Apply(t->game, want)))
        want = Transform{};
    if (!(want == t->applied)) {
        out.setViewport = true;
        out.viewport = want.Identity() ? t->game : Apply(t->game, want);
        t->applied = want;
    }
    if (!want.Identity())
        ApplyRect(want, float(left), float(top), float(right), float(bottom), out);
    return out.setViewport || out.remap;
}

bool OnUltrawideScissor(int backend, const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom,
                        const UltrawideIn& uw, float baseY, float baseHeight, ScissorOut& out)
{
    out = {};
    if (!(g_live.load(std::memory_order_relaxed) & kLiveBits))
        return false;
    const uint32_t live = Live();
    const Layout* l = g_layout.load(std::memory_order_acquire);
    const bool discovering = (live & kDiscoverLive) != 0;
    if (live & kClipsLive) {
        const Clips* c = g_clips.load(std::memory_order_acquire);
        int clipSide = 0;
        Wide w;
        for (uint32_t i = 0; i < c->count; ++i) {
            const ClipOverride& o = c->items[i];
            if (!Matches(o.match, left, top, right, bottom))
                continue;
            w.on = ultrawide::HudSide(list, clipSide) && ultrawide::HudGeometry(ultrawide::Backend(backend), w.k, w.hudOffset);
            if (!w.on)
                break;
            g_clipHits.fetch_add(1, std::memory_order_relaxed);
            if (discovering)
                Record(left, top, right, bottom, -1);
            // ultrawide's own viewport for this side, or the one a moved group left behind.
            Track* t = FindTrack(list, live);
            if (uw.setViewport) {
                if (t)
                    t->applied = Transform{};
            } else {
                Restore(t, {float(clipSide * w.hudOffset), baseY, float(kHudWidth), baseHeight, 0, 1}, out);
            }
            const double base = w.hudOffset * (1 + clipSide);
            out.remap = true;
            out.left = Edge(std::floor(o.left * double(w.k) + base));
            out.top = Edge(float(o.top));
            out.right = std::max(out.left, Edge(std::ceil(o.right * double(w.k) + base)));
            out.bottom = std::max(out.top, Edge(float(o.bottom)));
            return true;
        }
    }
    if (!l->count && !discovering) {
        Track* t = FindTrack(list, live);
        if (uw.setViewport && t)
            t->applied = Transform{};
        return !uw.setViewport && t && Restore(t, {t->wideX, baseY, float(kHudWidth), baseHeight, 0, 1}, out);
    }
    int side = 0;
    if (!ultrawide::HudSide(list, side))
        return false;
    const int group = FindGroup(*l, left, top, right, bottom);
    if (group >= 0) {
        g_groupSeen[group].store(GetTickCount64(), std::memory_order_relaxed);
        g_groupSide[group].store(int8_t(side), std::memory_order_relaxed);
    }
    if (discovering)
        Record(left, top, right, bottom, group);
    Wide w;
    w.on = ultrawide::HudGeometry(ultrawide::Backend(backend), w.k, w.hudOffset);
    if (!w.on)
        return false;
    Track& t = TrackFor(list, live);
    const float wideX = float(side * w.hudOffset);
    const Viewport base{wideX, baseY, float(kHudWidth), baseHeight, 0, 1};
    Transform want = group >= 0 && l->moved[group] ? MakeTransform(l->groups[group], side, w) : Transform{};
    if (!want.Identity() && !Fits(Apply(base, want)))
        want = Transform{};
    // ultrawide sets its own viewport when the side changes; ours replaces it while a moved group is drawn.
    if (!(want == t.applied) || (!want.Identity() && (wideX != t.wideX || uw.setViewport))) {
        out.setViewport = true;
        out.viewport = want.Identity() ? base : Apply(base, want);
        t.applied = want;
        t.wideX = wideX;
    }
    if (!want.Identity()) {
        const float l0 = uw.remap ? float(uw.left) : float(left);
        const float r0 = uw.remap ? float(uw.right) : float(right);
        ApplyRect(want, l0, float(top), r0, float(bottom), out);
    }
    return out.setViewport || out.remap;
}

void UltrawideViewportSet(const void* list)
{
    // The game set its viewport: whatever this list had applied is gone.
    const uint32_t live = g_live.load(std::memory_order_relaxed);
    if (!(live & kLiveBits))
        return;
    if (Track* t = FindTrack(list, live)) {
        t->applied = Transform{};
        t->wideX = 0;
    }
}

void GetInfo(Info& out, float displayWidth, float displayHeight)
{
    out = {};
    const Wide w = WideNow();
    out.ultrawide = w.on;
    Area(w, displayWidth, displayHeight, out.areaX, out.areaY, out.areaWidth, out.areaHeight);
    const Layout* l = g_layout.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < l->count; ++i) {
        const Group& g = l->groups[i];
        const int side = g_groupSide[i].load(std::memory_order_relaxed);
        out.stock[i][0] = StockLeft(g, side, w);
        out.stock[i][1] = float(g.top);
        out.stock[i][2] = StockRight(g, side, w);
        out.stock[i][3] = float(g.bottom);
    }
}

bool RouteMouse(HWND window, UINT message, WPARAM wParam, LPARAM& position, LPARAM& moveTo)
{
    // Window thread only. A press inside a moved group keeps going to that group until every button is up.
    static bool dragging = false;
    static Transform drag;
    const bool wheel = message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
    const bool down = message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK || message == WM_RBUTTONDOWN ||
                      message == WM_RBUTTONDBLCLK || message == WM_MBUTTONDOWN || message == WM_MBUTTONDBLCLK;
    const bool up = message == WM_LBUTTONUP || message == WM_RBUTTONUP || message == WM_MBUTTONUP;
    if (!wheel && !down && !up && message != WM_MOUSEMOVE)
        return false;
    if (!Enabled())
        return false;
    const Layout* l = g_layout.load(std::memory_order_acquire);
    constexpr WPARAM kButtons = MK_LBUTTON | MK_RBUTTON | MK_MBUTTON;
    const WPARAM keys = wheel ? GET_KEYSTATE_WPARAM(wParam) : wParam;
    if (dragging && !(keys & kButtons) && !down)
        dragging = false;
    if (!l->interactive && !dragging)
        return false;
    RECT client{};
    if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
        return false;
    const Wide w = WideNow();
    float px, py, pw, ph;
    Area(w, float(client.right), float(client.bottom), px, py, pw, ph);
    if (pw <= 0 || ph <= 0)
        return false;
    POINT p{static_cast<short>(LOWORD(position)), static_cast<short>(HIWORD(position))};
    if (wheel && !ScreenToClient(window, &p))
        return false;
    const float hx = (float(p.x) - px) * kHudWidth / pw;
    const float hy = (float(p.y) - py) * kHudHeight / ph;
    Transform use;
    bool hit = false;
    if (dragging) {
        use = drag;
        hit = true;
    } else {
        for (uint32_t i = l->count; i-- > 0;) {
            const Group& g = l->groups[i];
            if (!(g.flags & kInteractive) || !l->moved[i] || (g.flags & kHidden))
                continue;
            const int side = g_groupSide[i].load(std::memory_order_relaxed);
            const Transform t = MakeTransform(g, side, w);
            const float left = StockLeft(g, side, w), right = StockRight(g, side, w);
            if (hx >= left * t.scale + t.x && hx < right * t.scale + t.x && hy >= g.top * t.scale + t.y &&
                hy < g.bottom * t.scale + t.y) {
                use = t;
                hit = true;
                break;
            }
        }
    }
    if (!hit)
        return false;
    if (down) {
        dragging = true;
        drag = use;
    }
    if (up && !((keys & kButtons) & ~(message == WM_LBUTTONUP ? MK_LBUTTON : message == WM_RBUTTONUP ? MK_RBUTTON : MK_MBUTTON)))
        dragging = false;
    const float ux = (hx - use.x) / use.scale, uy = (hy - use.y) / use.scale;
    POINT moved{LONG(std::lround(px + ux * pw / kHudWidth)), LONG(std::lround(py + uy * ph / kHudHeight))};
    moveTo = MAKELPARAM(moved.x, moved.y);
    if (wheel) {
        if (!ClientToScreen(window, &moved))
            return false;
        position = MAKELPARAM(moved.x, moved.y);
    } else {
        position = moveTo;
    }
    return true;
}

} // namespace cg::hudlayout
