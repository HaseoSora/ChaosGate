#pragma once
#include <cstddef>
#include <cstdint>

#include "vkcommon.h"
#include <vulkan/vk_layer.h>

namespace cg::texswap {

// Replaces the staged pixels of known textures before the app's copy runs. Off when [texswap] has enabled=0 and log=0.
// Registry changes reach textures already seen, through command buffers submitted ahead of the app's next vkQueueSubmit.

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

// scale: 0 not shown, 1 the texture's size, k a k-times HD image. pending: it should show and waits for a submit.
// flags: kShownNoHd, would not be promoted at a later start either; kShownOther, another entry is meant to show there.
enum : uint32_t { kShownNoHd = 1, kShownOther = 2 };
struct Shown {
    uint32_t scale, loaded, pending, flags;
};

State Current();

// Any thread. rgba is straight-alpha RGBA8, stride 0 = packed. Returns 0 when refused.
// The size is the key's, or k times it (k = 2..8 on both sides) for HD art, shown through an image of the layer's own.
uint32_t Add(const Key* key, const void* rgba, uint32_t width, uint32_t height, uint32_t stride, const char* name);
void Remove(uint32_t id);
uint8_t Enable(uint32_t id, uint8_t on);
// New pixels for a registered entry, of the size it was registered with; textures showing it are written again at
// the game's next submit. No log line, so it can run every frame (a video). 0 when refused.
uint8_t Update(uint32_t id, const void* rgba, uint32_t width, uint32_t height, uint32_t stride);
uint8_t GetInfo(uint32_t id, Info* out);
uint8_t GetShown(uint32_t id, Shown* out);

// Text pages: 128 x H uploads holding one string, shown through a k-times HD image of glyph cells. Needs swaps on.
// TextCount only counts, TextUpscale is a nearest upscale, TextGlyphs composes from the glyph set.
enum TextModeValue : uint32_t { TextOff = 0, TextCount = 1, TextUpscale = 2, TextGlyphs = 3 };

// Glyph cells hold 4bpp levels, one byte per pixel, top row first: half 7x16, full 14x16. palette is RGBA byte order.
// halfLen and fullLen are optional; size tells whether they are present.
struct TextFont {
    uint32_t size;
    uint32_t palette[16];
    uint32_t halfCount, fullCount;
    const uint8_t* half;
    const uint8_t* full;
    uint64_t halfLen, fullLen;
};

// HD cells at scale k (7k x 16k and 14k x 16k per glyph, same ids as the font), one value byte per pixel shown
// through ramp (RGBA byte order). Value 0 shows as palette level 0.
struct TextGlyphSet {
    uint32_t size;
    uint32_t scale;
    uint32_t ramp[256];
    const uint8_t* half;
    const uint8_t* full;
    uint64_t halfLen, fullLen;
};

// Counts since the game started; alive and hdKb are current.
struct TextStats {
    uint32_t size, mode, scale, glyphScale;
    uint32_t fontLoaded, alive, hdKb, reserved;
    uint64_t seen, text, notText, promoted, shared, vanilla, glyphs, unknown, rewrites, freed, slowestUs;
};

// Any thread. Null clears. Returns 0 when refused (swaps off, bad sizes), logged once per reason.
uint8_t SetTextFont(const TextFont* font);
uint8_t SetTextGlyphs(const TextGlyphSet* glyphs);
// scale: k for pages promoted from now on (2..8); ignored for TextOff and TextCount.
uint8_t SetTextMode(uint32_t mode, uint32_t scale);
uint8_t GetTextStats(TextStats* out);
#ifdef CG_TEST
// In order: bytes staged, ring-full refusals, pool blocks allocated and freed, slot waits, deferred rewrites, live rings, slots,
// GPU first writes, those not sent, most time in a submit interval (us), those not sent and read on the CPU.
void TextInternals(uint64_t out[12]);
#endif

// Layer side.
// blitFormats: bit i set when format i of RGBA8, RGBA8 sRGB, BGRA8, BGRA8 sRGB can be a blit source and destination.
void OnCreateDevice(void* key, VkDevice device, PFN_vkGetDeviceProcAddr gdpa, PFN_vkSetDeviceLoaderData setLoaderData,
                    const VkPhysicalDeviceProperties& props, const VkPhysicalDeviceMemoryProperties& mem,
                    const VkQueueFamilyProperties* families, uint32_t familyCount, uint32_t blitFormats);
void OnGetQueue(void* key, VkQueue queue, uint32_t family);
void OnDestroyDevice(void* key);
// Null leaves the function to the next layer.
PFN_vkVoidFunction DeviceHook(const char* name, void* key);

} // namespace cg::texswap
