#pragma once
struct PanelSplit {
    uint32_t w,h,cut,top,edge;
    float shift;
};
inline PanelSplit MakePanelSplit(int scale,float shift) {
    // 166/512 spans the panel width measured from the fitted left edge.
    // Keep the lower half of the game, including nearby targets, stationary.
    uint32_t w=512u*scale, h=448u*scale;
    auto edge=uint32_t((w+2.f*shift)*(166.f/512.f)+.5f);
    return {w,h,uint32_t(edge-shift+.5f),204u*scale,edge,shift};
}
