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
// ImGui lock held, after Begin. The current window and the windows opened from it stay above a post filter that covers
// plugin windows.
void MarkOwnWindow();
// Render lock held, around this frame's RenderDrawData. When the frame puts the post filter between plugin windows and
// ChaosGate's own, run is called once at that point and must leave the backend's render target as it found it.
void BeginPostSplit(void (*run)(void*), void* ctx);
// Whether run was called; when not, the caller draws the filter after the windows.
bool EndPostSplit();
// log false: the caller may be inside Log (a fault there leaves its lock taken).
void Disable(const char* why, bool log = true);

// DX12 path (dx12.cpp). Bind, BeforeBuild, NewFrame and AfterRender run with both render locks held;
// Submit runs with the render lock only, like the Vulkan submit.
struct Dx12Frame {
    HWND hwnd;
    uint32_t width, height, buffers;
    const char* format;
    const char* swapchain;
    const char* featureLevel;
    bool linear;
};

class Dx12Renderer {
public:
    virtual bool Bind() = 0;
    // Whether windows can leave the game window.
    virtual bool Outside() = 0;
    virtual void BeforeBuild() = 0;
    virtual void NewFrame() = 0;
    virtual void AfterRender() = 0;
    virtual bool Submit(ImDrawData* dd) = 0;

protected:
    ~Dx12Renderer() = default;
};

bool RenderFrameDx12(const Dx12Frame& frame, Dx12Renderer& renderer);
// Both render locks, outside a frame.
void WithRenderLocks(const std::function<void()>& fn);
// Render locks held. The DX12 backend's shutdown also frees the Win32 backend's main viewport data.
bool ResetWindowBackend();
// Set once before the first DX12 frame; outside windows stay off in this mode.
void SetDx12Mode();
bool Dx12Mode();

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
// For librashader, which loads its own functions: the next layer's, with the backends' command buffer allocation.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL PresetInstanceProc(VkInstance instance, const char* name);
void WaitDeviceIdle(void* deviceKey);
// Surface for an overlay-owned window, created below this layer so the layer's own hooks never see it.
VkResult CreateSurface(void* deviceKey, HWND hwnd, VkSurfaceKHR* out);

} // namespace cg::overlay
