#pragma once
// DX12 side of texture swap, driven by dx12.cpp.
#include <d3d12.h>

#include <cstdint>

namespace cg::texswap::d3d {

using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

// Patches the copy, view and resource-creation entries through the vtables of a device made for that purpose.
bool Install(ID3D12Device* dev);
// Runs ahead of the game's ExecuteCommandLists: executes the layer's queued writes first on the same queue, then takes
// the texture states the game's lists leave.
void BeforeExecute(ID3D12CommandQueue* q, ExecuteFn orig, UINT n, ID3D12CommandList* const* lists);
// TexSwapState for DX12 mode: Unavailable until the hooks are in.
int32_t ApiState();
// The game's device was removed or replaced: releases every layer object on it. Registry entries stay.
// A device still running work after waitMs is kept, and swaps wait until a later upload finds it done.
void DeviceLost(uint32_t waitMs);
// The device of the game's first present. Another one taken before it is let go.
void Presents(ID3D12Device* dev);
#ifdef CG_TEST
// Removes the device texture swap works on (ID3D12Device5::RemoveDevice). False when there is none.
bool TestRemoveDevice();
// Makes the game queue the layer's work runs on wait for a fence only TestUnblockQueue signals.
bool TestBlockQueue();
bool TestUnblockQueue();
#endif

} // namespace cg::texswap::d3d
