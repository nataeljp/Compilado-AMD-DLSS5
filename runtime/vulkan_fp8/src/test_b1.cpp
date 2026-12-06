#include "vk_device.h"
#include "vk_weights.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <fstream>
#include <cstring>

using Microsoft::WRL::ComPtr;

int main() {
    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return 1;
    ComPtr<IDXGIAdapter1> ad;
    ComPtr<ID3D12Device> d3d;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        ad->GetDesc1(&desc);
        if (desc.VendorId == 0x1002 && SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d))))
            break;
        ad.Reset();
    }
    if (!d3d) { std::printf("No AMD D3D12 device\n"); return 2; }

    vkfp8::VkCtx ctx;
    if (!ctx.InitFromD3D12(d3d.Get())) { std::printf("VkCtx InitFromD3D12 failed\n"); return 3; }
    std::printf("VkCtx OK: %s (LUID matched D3D12)\n", ctx.deviceName.c_str());

    // 1. Test D3D12 shared buffer + shared fence import into Vulkan
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 65536;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> d3dBuf;
    if (FAILED(d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&d3dBuf)))) {
        std::printf("D3D12 shared buffer failed\n"); return 4;
    }
    HANDLE hBuf = nullptr;
    if (FAILED(d3d->CreateSharedHandle(d3dBuf.Get(), nullptr, GENERIC_ALL, nullptr, &hBuf))) {
        std::printf("CreateSharedHandle(buf) failed\n"); return 5;
    }
    vkfp8::VkBuf vkShared{};
    if (!ctx.ImportD3D12SharedBuffer(hBuf, 65536, vkShared)) {
        CloseHandle(hBuf); std::printf("ImportD3D12SharedBuffer failed\n"); return 6;
    }
    CloseHandle(hBuf);
    std::printf("D3D12 <-> Vulkan shared buffer zero-copy import OK (65536 B)\n");

    ComPtr<ID3D12Fence> d3dFence;
    if (FAILED(d3d->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3dFence)))) return 7;
    HANDLE hFence = nullptr;
    if (FAILED(d3d->CreateSharedHandle(d3dFence.Get(), nullptr, GENERIC_ALL, nullptr, &hFence))) return 8;
    VkSemaphore vkSem = VK_NULL_HANDLE;
    if (!ctx.ImportD3D12Fence(hFence, vkSem)) {
        CloseHandle(hFence); std::printf("ImportD3D12Fence failed\n"); return 9;
    }
    CloseHandle(hFence);
    std::printf("D3D12 <-> Vulkan timeline fence import OK\n");

    // 2. Load real DLSS5 weights quantized to FP8 E4M3
    vkfp8::VkWeights weights;
    if (!weights.LoadAllFromAssets(ctx, L"D:\\AI_Claude\\DLSS5-Overlay\\bin\\runtime\\native-game-tiled-assets")) {
        std::printf("LoadAllFromAssets failed\n"); return 10;
    }
    std::printf("DLSS5 FP8 Weights loaded OK: %zu tensors, %.2f MiB VRAM\n",
                weights.views.size(), weights.arenaUsed / 1048576.0);

    weights.Destroy(ctx);
    vkDestroySemaphore(ctx.dev, vkSem, nullptr);
    ctx.DestroyBuffer(vkShared);
    ctx.Shutdown();
    return 0;
}
