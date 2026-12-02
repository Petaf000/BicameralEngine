// video_memory.cpp — VRAM の予算と使用量(T-1479。video_memory.h)
#include "gpu/video_memory.h"

#include "gpu/com_ptr.h"

namespace bicameral::gpu {

    std::optional<VideoMemoryInfo> QueryLocalVideoMemory(ID3D12Device* device) {
        if (device == nullptr)
            return std::nullopt;

        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
            return std::nullopt;

        ComPtr<IDXGIAdapter3> adapter;
        if (FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
            return std::nullopt;

        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
            return std::nullopt;

        return VideoMemoryInfo{.budgetBytes = info.Budget, .usageBytes = info.CurrentUsage};
    }

}  // namespace bicameral::gpu
