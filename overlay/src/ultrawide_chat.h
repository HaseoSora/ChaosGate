#pragma once
#ifdef CG_ULTRAWIDE
#include <cstdint>
#include <windows.h>

namespace cg::ultrawide {
struct ChatClip {
    bool matched;
    uint32_t controls;
};
constexpr ChatClip ClassifyChatClip(int x, int y, int width, int height)
{
    const bool body = x == 8 && width == 1024 &&
        ((y == 2280 && height == 536) || (y == 2376 && height == 528));
    const bool tab = ((y == 2200 && height == 80) || (y == 2280 && height == 88)) &&
        x >= 8 && x < 1032 && width > 0 && width <= 1032 - x;
    const bool channel = y == 2824 && height == 80 &&
        x >= 8 && x < 152 && width > 0 && width <= 1032 - x;
    const bool choice = x == 0 && width == 152 &&
        ((y == 2560 && height == 96) || ((y == 2640 || y == 2728) && height == 104));
    if (tab) {
        const auto slot = uint32_t(x + 90) / 180;
        return {true, slot < 5 ? 1u << (slot + (y == 2280 ? 5 : 0)) : 0u};
    }
    if (channel)
        return {true, 1u << 10};
    if (choice)
        return {true, 1u << (11 + (y == 2560 ? 0 : (y == 2640 ? 1 : 2)))};
    return {body, 0};
}
#ifdef CG_ULTRAWIDE
bool PluginEnabledAtLaunch();
#endif
void SetDx12ChatControls(uint32_t controls);
bool RouteChatMouse(HWND window, UINT message, LPARAM& position);
}
#endif
