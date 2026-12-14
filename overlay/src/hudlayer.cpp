#include "hudlayer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "crt.h"
#include "imgui_internal.h"
#include "log.h"
#include "perf.h"

namespace cg::hudlayer {
namespace {

constexpr size_t kMaxRects = 16;
// The backend's vertex buffers rotate per draw call over 8 slots; the layer adds a second call per frame.
constexpr uint32_t kMaxImages = 4;

std::vector<ImGuiWindow*> g_roots;
std::vector<ImDrawList*> g_lists;
ImDrawList* g_fg = nullptr;
bool g_fgReady = false;
bool g_failed = false;
bool g_loggedImages = false;
Plan g_plan;
const char* g_status = "no HUD windows";
char g_buf[96];

bool IsRoot(ImGuiWindow* w) { return std::find(g_roots.begin(), g_roots.end(), w) != g_roots.end(); }

void PrepareForeground()
{
    if (g_fgReady)
        return;
    g_fgReady = true;
    if (!g_fg)
        g_fg = IM_NEW(ImDrawList)(&GImGui->DrawListSharedData);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    g_fg->_ResetForNewFrame();
    g_fg->_SetPixelDensity(vp->FramebufferScale.x);
    g_fg->PushTexture(ImGui::GetIO().Fonts->TexRef);
    g_fg->PushClipRect(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y), false);
}

void Reset(ImDrawData& d, const ImDrawData& from)
{
    d.Valid = true;
    d.FrameCount = from.FrameCount;
    d.CmdLists.resize(0);
#ifndef IMGUI_DISABLE_OBSOLETE_FUNCTIONS
    d.CmdListsCount = 0;
#endif
    d.TotalIdxCount = d.TotalVtxCount = 0;
    d.DisplayPos = from.DisplayPos;
    d.DisplaySize = from.DisplaySize;
    d.FramebufferScale = from.FramebufferScale;
    d.OwnerViewport = from.OwnerViewport;
    // Textures were already processed for this frame (textures.cpp).
    d.Textures = nullptr;
}

void Add(ImDrawData& d, ImDrawList* l)
{
    d.CmdLists.push_back(l);
#ifndef IMGUI_DISABLE_OBSOLETE_FUNCTIONS
    d.CmdListsCount = d.CmdLists.Size;
#endif
    d.TotalVtxCount += l->VtxBuffer.Size;
    d.TotalIdxCount += l->IdxBuffer.Size;
}

// The foreground of HUD windows draws like layer 1 when the layer is off: under the viewport's own foreground.
void InsertForeground(ImDrawData* dd)
{
    const ImDrawList* top = static_cast<ImGuiViewportP*>(ImGui::GetMainViewport())->BgFgDrawLists[1];
    int at = dd->CmdLists.Size;
    if (top && at > 0 && dd->CmdLists[at - 1] == top)
        at--;
    dd->CmdLists.insert(dd->CmdLists.Data + at, g_fg);
#ifndef IMGUI_DISABLE_OBSOLETE_FUNCTIONS
    dd->CmdListsCount = dd->CmdLists.Size;
#endif
    dd->TotalVtxCount += g_fg->VtxBuffer.Size;
    dd->TotalIdxCount += g_fg->IdxBuffer.Size;
}

bool Bounds(const ImDrawList* l, const ImDrawData& d, int fbW, int fbH, Rect& out)
{
    if (l->VtxBuffer.Size == 0)
        return false;
    ImVec2 lo(FLT_MAX, FLT_MAX), hi(-FLT_MAX, -FLT_MAX);
    for (const ImDrawVert& v : l->VtxBuffer) {
        lo.x = std::min(lo.x, v.pos.x);
        lo.y = std::min(lo.y, v.pos.y);
        hi.x = std::max(hi.x, v.pos.x);
        hi.y = std::max(hi.y, v.pos.y);
    }
    ImVec2 clo(FLT_MAX, FLT_MAX), chi(-FLT_MAX, -FLT_MAX);
    for (const ImDrawCmd& c : l->CmdBuffer) {
        if (c.ElemCount == 0)
            continue;
        clo.x = std::min(clo.x, c.ClipRect.x);
        clo.y = std::min(clo.y, c.ClipRect.y);
        chi.x = std::max(chi.x, c.ClipRect.z);
        chi.y = std::max(chi.y, c.ClipRect.w);
    }
    lo = ImVec2(std::max(lo.x, clo.x), std::max(lo.y, clo.y));
    hi = ImVec2(std::min(hi.x, chi.x), std::min(hi.y, chi.y));
    const ImVec2 o = d.DisplayPos, s = d.FramebufferScale;
    out.x0 = std::max(0, (int)std::floor((lo.x - o.x) * s.x) - 1);
    out.y0 = std::max(0, (int)std::floor((lo.y - o.y) * s.y) - 1);
    out.x1 = std::min(fbW, (int)std::ceil((hi.x - o.x) * s.x) + 1);
    out.y1 = std::min(fbH, (int)std::ceil((hi.y - o.y) * s.y) + 1);
    return out.x1 > out.x0 && out.y1 > out.y0;
}

bool Overlap(const Rect& a, const Rect& b) { return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1; }

// Overlapping rects would composite twice; merge until disjoint.
void MakeDisjoint(std::vector<Rect>& r)
{
    for (bool merged = true; merged;) {
        merged = false;
        for (size_t i = 0; i < r.size() && !merged; i++)
            for (size_t j = i + 1; j < r.size(); j++) {
                if (!Overlap(r[i], r[j]))
                    continue;
                r[i] = {std::min(r[i].x0, r[j].x0), std::min(r[i].y0, r[j].y0), std::max(r[i].x1, r[j].x1), std::max(r[i].y1, r[j].y1)};
                r.erase(r.begin() + j);
                merged = true;
                break;
            }
    }
    if (r.size() > kMaxRects) {
        Rect all = r[0];
        for (const Rect& x : r)
            all = {std::min(all.x0, x.x0), std::min(all.y0, x.y0), std::max(all.x1, x.x1), std::max(all.y1, x.y1)};
        r.assign(1, all);
    }
}

} // namespace

void BeginFrame()
{
    g_roots.clear();
    g_fgReady = false;
    g_plan.active = false;
}

void SetWindowLayer(int32_t layer)
{
    ImGuiWindow* w = ImGui::GetCurrentWindowRead();
    if (!w || !w->RootWindow)
        return;
    ImGuiWindow* root = w->RootWindow;
    auto it = std::find(g_roots.begin(), g_roots.end(), root);
    if (layer == 1 && it == g_roots.end())
        g_roots.push_back(root);
    else if (layer == 0 && it != g_roots.end())
        g_roots.erase(it);
}

ImDrawList* Foreground(int32_t layer)
{
    if (layer != 2) {
        ImGuiWindow* w = layer == 1 && !g_roots.empty() ? ImGui::GetCurrentWindowRead() : nullptr;
        if (!w || !IsRoot(w->RootWindow))
            return nullptr;
    }
    PrepareForeground();
    return g_fg;
}

void AfterRender(ImDrawData* dd, const FrameFacts& f)
{
    g_plan.active = false;
    const bool fg = g_fgReady && g_fg->VtxBuffer.Size > 0;
    if (g_fgReady)
        g_fg->_PopUnusedDrawCmd();
    if (!dd || !dd->Valid || (g_roots.empty() && !fg)) {
        g_status = "no HUD windows";
        return;
    }
    const crt::State c = crt::Get();
    bool layer = f.vulkan && !g_failed && c.available && c.kind == crt::kBasic;
    if (layer && f.images > kMaxImages) {
        layer = false;
        if (!g_loggedImages) {
            g_loggedImages = true;
            Log("hud layer: %u swapchain images, more than %u; HUD windows draw sharp", f.images, kMaxImages);
        }
    }
    if (!layer) {
        g_status = g_failed ? "sharp (the renderer could not draw the layer)"
                   : !c.available ? "sharp (CRT state unavailable)"
                   : c.kind == crt::kOff ? "sharp (CRT filter off)"
                   : !f.vulkan ? "sharp (DX12 not supported yet)"
                   : c.kind == crt::kBasic ? "sharp (too many swapchain images)"
                                           : "sharp (this CRT preset is not matched yet)";
        if (fg)
            InsertForeground(dd);
        return;
    }
    const int64_t t0 = perf::Now();
    g_lists.clear();
    for (ImGuiWindow* w : GImGui->Windows)
        if (w->Active && !w->Hidden && IsRoot(w->RootWindow))
            g_lists.push_back(w->DrawList);
    Reset(g_plan.hud, *dd);
    Reset(g_plan.sharp, *dd);
    for (ImDrawList* l : dd->CmdLists)
        Add(std::find(g_lists.begin(), g_lists.end(), l) != g_lists.end() ? g_plan.hud : g_plan.sharp, l);
    if (fg)
        Add(g_plan.hud, g_fg);
    const int fbW = (int)(dd->DisplaySize.x * dd->FramebufferScale.x + 0.5f), fbH = (int)(dd->DisplaySize.y * dd->FramebufferScale.y + 0.5f);
    g_plan.rects.clear();
    for (ImDrawList* l : g_plan.hud.CmdLists) {
        Rect r;
        if (Bounds(l, *dd, fbW, fbH, r))
            g_plan.rects.push_back(r);
    }
    if (g_plan.rects.empty() || fbW <= 0 || fbH <= 0) {
        g_status = "nothing drawn by HUD windows";
        return;
    }
    MakeDisjoint(g_plan.rects);
    float px, py, pw, ph;
    crt::Picture(c.aspect, (float)fbW, (float)fbH, &px, &py, &pw, &ph);
    g_plan.kind = c.kind;
    g_plan.srgb = f.srgb;
    g_plan.pictureY = py;
    g_plan.pictureH = ph > 1.0f ? ph : 1.0f;
    g_plan.thickness = std::clamp(c.thickness, 0.0f, 1.0f);
    g_plan.gain = std::clamp(c.gain, 0.0f, 8.0f);
    g_plan.saturation = std::clamp(c.saturation, 0.0f, 8.0f);
    g_plan.active = true;
    perf::crtCpu.Add(perf::Since(t0));
    snprintf(g_buf, sizeof(g_buf), "Basic scanlines, %d list(s), %d rect(s)", g_plan.hud.CmdLists.Size, (int)g_plan.rects.size());
    g_status = g_buf;
}

const Plan& Current() { return g_plan; }

void BackendFailed(const char* why)
{
    g_plan.active = false;
    if (g_failed)
        return;
    g_failed = true;
    Log("hud layer: %s; HUD windows draw sharp for this session", why);
}

void Describe(char* out, unsigned size) { snprintf(out, size, "%s", g_status); }

} // namespace cg::hudlayer
