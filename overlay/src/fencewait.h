#pragma once
#include <windows.h>

#include <d3d12.h>

namespace cg {

// True once the fence reached value. After a timeout the event stays open: vkd3d-proton signals the plain handle when the
// value comes, and by then a closed one could belong to something else.
inline bool WaitFence(ID3D12Fence* fence, UINT64 value, DWORD ms)
{
    if (fence->GetCompletedValue() >= value)
        return true;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done)
        return false;
    if (FAILED(fence->SetEventOnCompletion(value, done))) {
        CloseHandle(done);
        return false;
    }
    if (WaitForSingleObject(done, ms) == WAIT_OBJECT_0) {
        CloseHandle(done);
        return true;
    }
    return fence->GetCompletedValue() >= value;
}

} // namespace cg
