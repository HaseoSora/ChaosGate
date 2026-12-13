#include "../overlay/src/texswap_pack.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3d12.h>
#include <vector>
#include <windows.h>

using Row = cg::texswap::core::StreamTexture;

static void Check(HRESULT hr, const char *step) {
    if (FAILED(hr)) {
        std::fprintf(stderr, "%s failed with 0x%08lx\n", step, static_cast<unsigned long>(hr));
        std::exit(1);
    }
}

#define CHECK(expr) Check((expr), #expr)
#define EXPORT(type, name)                                                                                        \
    auto name = reinterpret_cast<type>(GetProcAddress(layer, #name));                                             \
    if (!name)                                                                                                    \
    return 2

int wmain(int argc, wchar_t **argv) {
    if (argc != 2)
        return 2;
    HMODULE layer = LoadLibraryW(argv[1]);
    if (!layer)
        return 2;

    using Install = bool (*)(ID3D12Device *);
    using Pump = void (*)(ID3D12CommandQueue *);
    using Open = uint32_t (*)(const wchar_t *, const Row *, uint32_t, uint32_t);
    using Close = void (*)(uint32_t);
    using Release = void (*)();
    EXPORT(Install, cg_test_dx12_stream_install);
    EXPORT(Pump, cg_test_dx12_stream_pump);
    EXPORT(Release, cg_test_dx12_stream_release);
    EXPORT(Open, cg_test_stream_open);
    EXPORT(Close, cg_test_stream_close);

    ID3D12Device *device = nullptr;
    CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    if (!cg_test_dx12_stream_install(device))
        return 3;
    constexpr uint32_t width = 256, height = 256;
    std::vector<uint8_t> original(width * height * 4, 57), art(width * height * 4, 193);
    for (size_t i = 3; i < original.size(); i += 4)
        original[i] = art[i] = 255;
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (auto byte : original)
        hash = (hash ^ byte) * 0x100000001b3ULL;

    wchar_t temp[MAX_PATH]{}, path[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"cgt", 0, path))
        return 4;
    struct Cleanup {
        const wchar_t *path;
        ~Cleanup() { DeleteFileW(path); }
    } cleanup{path};
    auto *file = _wfopen(path, L"wb");
    if (!file)
        return 4;
    size_t written = fwrite(art.data(), 1, art.size(), file);
    fclose(file);
    if (written != art.size())
        return 4;
    const Row row{hash, 0, width, height, width, height};
    uint32_t handle = cg_test_stream_open(path, &row, 1, 4);
    if (!handle)
        return 5;

    D3D12_COMMAND_QUEUE_DESC qdesc{};
    ID3D12CommandQueue *queue = nullptr;
    CHECK(device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue)));
    ID3D12CommandAllocator *allocator = nullptr;
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    ID3D12GraphicsCommandList *list = nullptr;
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)));

    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Resource *dest = nullptr;
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_COPY_DEST,
                                          nullptr, IID_PPV_ARGS(&dest)));

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 uploadSize = 0;
    device->GetCopyableFootprints(&texture, 0, 1, 0, &footprint, nullptr, nullptr, &uploadSize);
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = uploadSize;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    ID3D12Resource *upload = nullptr;
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                          nullptr, IID_PPV_ARGS(&upload)));
    void *mapped = nullptr;
    CHECK(upload->Map(0, nullptr, &mapped));
    for (size_t y = 0; y < height; ++y)
        std::memcpy(static_cast<uint8_t *>(mapped) + y * footprint.Footprint.RowPitch,
                    original.data() + y * width * 4, width * 4);
    upload->Unmap(0, nullptr);

    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = upload;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = dest;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    CHECK(list->Close());

    D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
    descriptors.NumDescriptors = 1;
    descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ID3D12DescriptorHeap *views = nullptr;
    CHECK(device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(&views)));
    D3D12_CPU_DESCRIPTOR_HANDLE slot = views->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(dest, nullptr, slot);

    ID3D12Fence *fence = nullptr;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event)
        return 6;
    auto synchronize = [&](uint64_t point) {
        CHECK(queue->Signal(fence, point));
        CHECK(fence->SetEventOnCompletion(point, event));
        if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0)
            std::exit(7);
    };
    cg_test_dx12_stream_pump(queue);
    ID3D12CommandList *lists[]{list};
    queue->ExecuteCommandLists(1, lists);
    synchronize(1);
    cg_test_stream_close(handle);
    cg_test_dx12_stream_pump(queue);
    synchronize(2);

    CloseHandle(event);
    fence->Release();
    views->Release();
    dest->Release();
    upload->Release();
    list->Release();
    allocator->Release();
    cg_test_dx12_stream_release();
    queue->Release();
    device->Release();
    return 0;
}
