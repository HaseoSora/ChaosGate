#pragma once
#include <functional>

#include "vkcommon.h"

struct ImDrawData;
struct ImFont;

namespace cg::overlay {

struct FrameTarget {
    VkInstance instance;
    uint32_t apiVersion;
    VkPhysicalDevice physical;
    VkDevice device;
    void* deviceKey;
    VkQueue queue;
    uint32_t family;
    VkRenderPass renderPass;
    VkFormat format;
    HWND hwnd;
    uint32_t width;
    uint32_t height;
    uint32_t imageCount;
};

// Builds one ImGui frame; submit records and submits it, returning the semaphore present must wait on.
VkSemaphore RenderFrame(const FrameTarget& target, const std::function<VkSemaphore(ImDrawData*)>& submit);
void OnDeviceDestroyed(void* deviceKey);
bool Disabled();

// Host state for the plugin API (api.cpp).
HWND Hwnd();
// Thread that owns the game window; 0 until bound.
uint32_t WindowThread();
const char* ClientVersion();
bool MenuOpen();
void SetMenuOpen(bool open);
bool DiagnosticsOpen();
void SetDiagnosticsOpen(bool open);
bool StyleLinear();
ImFont* Font(int index);
unsigned ToggleKey();
void SetToggleKey(unsigned vk);
// IME attached to the game window: 1 = a text field or chat has it, 0 = not, -1 = unknown.
int TextInput();

// Implemented by the layer.
PFN_vkVoidFunction BackendLoader(const char* name, void* user);
void WaitDeviceIdle(void* deviceKey);
// Surface for an overlay-owned window, created below this layer so the layer's own hooks never see it.
VkResult CreateSurface(void* deviceKey, HWND hwnd, VkSurfaceKHR* out);

} // namespace cg::overlay
