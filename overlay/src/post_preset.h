#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#ifndef LIBRA_RUNTIME_VULKAN
#define LIBRA_RUNTIME_VULKAN
#endif
#ifndef LIBRA_RUNTIME_D3D12
#define LIBRA_RUNTIME_D3D12
#endif
#include "vkcommon.h"
#include <d3d12.h>
#include <librashader.h>

namespace cg::post::preset {

// RetroArch .slangp presets through librashader (post.h kPreset). librashader.dll is loaded at run time on the first
// request and never unloaded: its compile threads and shader cache outlive any chain.

struct Lib {
    size_t api; // version field for librashader option structs
    PFN_libra_preset_create_with_options presetCreate;
    PFN_libra_preset_free presetFree;
    PFN_libra_error_write errorWrite;
    PFN_libra_error_free_string errorFreeString;
    PFN_libra_error_free errorFree;
    PFN_libra_vk_filter_chain_create_deferred vkCreate;
    PFN_libra_vk_filter_chain_frame vkFrame;
    PFN_libra_vk_filter_chain_set_param vkSetParam;
    PFN_libra_vk_filter_chain_free vkFree;
    PFN_libra_d3d12_filter_chain_create_deferred dxCreate;
    PFN_libra_d3d12_filter_chain_frame dxFrame;
    PFN_libra_d3d12_filter_chain_set_param dxSetParam;
    PFN_libra_d3d12_filter_chain_free dxFree;
    bool dxil; // dxcompiler.dll beside librashader.dll is loaded; DX12 presets need it, Vulkan never loads it
    std::wstring folder;
};

using Param = std::pair<std::string, float>;

// What the backends build. gen changes with the path or the library folder and when the filter is turned on again;
// paramGen changes with the parameter values, which apply to a built chain without a rebuild.
struct Request {
    std::string path, library;
    std::vector<Param> params;
    uint32_t gen = 0, paramGen = 0;
};

// Render thread (post::Set). params: "name=value" pairs separated by ';' or newlines.
void SetRequest(const char* path, const char* library, const char* params, bool turnedOn);
const Request& Current();

enum : uint8_t { kIdle = 0, kLoading = 1, kReady = 2, kFailed = 3 };
// Any thread. A report for an older gen is dropped.
void Report(uint32_t gen, uint8_t state, const char* text);
uint8_t State();
// State and the line the plugin shows (empty when there is nothing to say).
uint8_t Message(char* out, uint32_t size);

// Render thread, before starting a compile. False until the game has presented for a few seconds, so a compile does
// not add to the start-up load; the request stays current and is started once this turns true.
bool MayCompile(uint32_t gen);

// Worker thread, around the parse and chain create. librashader's rayon pool sizes itself from RAYON_NUM_THREADS on
// first use. The client links rayon too, so the variable is set only for the process's first compile, then restored.
class FirstCompileThreads {
public:
    FirstCompileThreads();
    ~FirstCompileThreads();
    FirstCompileThreads(const FirstCompileThreads&) = delete;
    FirstCompileThreads& operator=(const FirstCompileThreads&) = delete;

private:
    bool held_ = false, set_ = false;
};

// Worker thread. The library (loaded once), or nullptr with *why set; dx12 also loads dxcompiler.dll.
const Lib* Load(const std::string& library, bool dx12, std::string* why);
// Worker thread. Parses the preset; false with *why set.
bool Parse(const Lib& lib, const std::string& path, libra_shader_preset_t* out, std::string* why);
// True when e is null; otherwise *why gets the error's first line and e is freed.
bool Ok(const Lib& lib, libra_error_t e, std::string* why);

// Frame options for this library and picture aspect.
frame_vk_opt_t VkFrameOptions(const Lib& lib, float aspect);
frame_d3d12_opt_t DxFrameOptions(const Lib& lib, float aspect);

// Applies the request's parameters to a built chain; names the preset does not have are skipped.
template <class Chain, class SetFn> void ApplyParams(const Lib& lib, Chain* chain, SetFn set, const Request& req)
{
    for (const Param& p : req.params) {
        libra_error_t e = set(chain, p.first.c_str(), p.second);
        if (e)
            lib.errorFree(&e);
    }
}

#ifdef CG_TEST
// CHAOSGATE_TEST_PRESET_INPUT: a raw picture (u32 width, u32 height, then RGBA8 rows, stored values) fed to the chain
// instead of the frame. Empty when unset or unreadable.
struct TestInput {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
};
const TestInput& TestPicture();
#endif

} // namespace cg::post::preset
