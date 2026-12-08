#pragma once
#include <cstdint>

#include "vkcommon.h"

namespace cg::texswap {

// Watches the app's buffer-to-image uploads and can replace the staged pixels of a known texture before
// the copy runs. Off unless overlay.ini [texswap] enabled=1 or log=1 at device creation.

enum State : int32_t { Off = 0, LogOnly = 1, On = 2, OnWithLog = 3 };

enum Match : uint32_t { Exact = 0, AlphaMask = 1 };

// Exact = FNV-1a 64 over the staged rows, tightly packed. AlphaMask = FNV-1a 64 over one byte per texel, 1 when alpha != 0.
// format 0 accepts any 8-bit RGBA or BGRA format; BGRA targets get the replacement channel-swapped.
struct Key {
    uint32_t width, height, format, match;
    uint64_t hash;
};

struct Info {
    uint64_t hits;
    uint32_t enabled;
    uint32_t lastFormat;
};

State Current();

// Any thread. rgba is straight-alpha RGBA8, stride 0 = packed. Returns 0 when refused.
// width x height is the key's size, or k times it (k = 2..8, same k on both sides) for HD art: the copy is then left
// as is and the texture's view is built on a layer-owned k-times image holding the art.
uint32_t Add(const Key* key, const void* rgba, uint32_t width, uint32_t height, uint32_t stride, const char* name);
void Remove(uint32_t id);
uint8_t Enable(uint32_t id, uint8_t on);
uint8_t GetInfo(uint32_t id, Info* out);

// Layer side.
void OnCreateDevice(void* key, VkDevice device, PFN_vkGetDeviceProcAddr gdpa, const VkPhysicalDeviceProperties& props,
                    const VkPhysicalDeviceMemoryProperties& mem);
void OnDestroyDevice(void* key);
// Our hook for a device function, or null to leave it to the next layer.
PFN_vkVoidFunction DeviceHook(const char* name, void* key);

} // namespace cg::texswap
