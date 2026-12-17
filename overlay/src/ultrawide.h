#pragma once
#include <cstdint>
#include <vector>
#include <windows.h>

#include "shaderpatch.h"

// Fragment Ultrawide: fits the game's 16:9 world into a wider swapchain and moves HUD groups to the screen edges.
// Turned on by overlay.ini [ultrawide] enabled=1, read once at start.
namespace cg::ultrawide {

enum Backend { Vk = 0, Dx = 1 };

bool Enabled();

// Rare: swapchain create/resize, window size before the first swapchain.
void NoteSwapchain(Backend b, uint32_t width, uint32_t height);
void NoteWindow(Backend b, HWND window);

// Lock-free: true while the world and presentation patches are in and the swapchain is the size they were built for.
bool Armed(Backend b);

// Any thread: 0 off, 1 on, 2 the swapchain changed size after the shaders were built, 3 Aspect ratio is not
// Widescreen (16:9). 2 and 3 need a restart.
uint8_t State();

// The client's aspect_mode: 0 original (4:3), 1 widescreen, 2 stretch.
constexpr uint8_t kAspectUnknown = 0xFF;
// Render thread, once per frame: the mode read from the client, or kAspectUnknown (ignored).
void NoteAspect(uint8_t aspect);
// settings.xml text, and the --aspect-mode command line switch; kAspectUnknown when absent or not recognised.
uint8_t AspectFromSettings(const char* text, size_t size);
uint8_t AspectFromCommandLine(const wchar_t* line);

// Patch entries, appended only when Enabled().
void AddVkPatches(std::vector<shaderpatch::VkPatch>& list);
void AddDxPatches(std::vector<shaderpatch::DxPatch>& list);

// HUD tracking on the recording thread; list is a VkCommandBuffer or ID3D12GraphicsCommandList.
void HudReset(const void* list);
void HudViewport(const void* list, bool hud);
struct HudScissor {
    bool setViewport;
    float viewportX;
    bool remap;
    int32_t left;
    int32_t right;
};
// Rect in the HUD's 4096x3584 space. Returns false when nothing changes.
bool Scissor(Backend b, const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom, HudScissor& out);

// Present thread: makes the chat controls seen this frame current for mouse routing.
void PublishChat(Backend b);

// Window thread. Moves chat mouse input into the game's fitted area. Returns true when the message was moved;
// moveTo then holds client coordinates for a WM_MOUSEMOVE to send first.
bool RouteChatMouse(HWND window, UINT message, WPARAM wParam, LPARAM& position, LPARAM& moveTo);

} // namespace cg::ultrawide
