#include "vk_network.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

int main() {
    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return 1;
    ComPtr<IDXGIAdapter1> ad;
    ComPtr<ID3D12Device> d3d;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{}; ad->GetDesc1(&desc);
        if (desc.VendorId == 0x1002 && SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d)))) break;
        ad.Reset();
    }
    if (!d3d) { std::printf("No AMD D3D12 device\n"); return 2; }

    vkfp8::VkNetwork net;
    auto tInit0 = std::chrono::steady_clock::now();
    if (!net.Init(d3d.Get(),
                  L"D:\\AI_Claude\\DLSS5-Overlay\\bin\\runtime\\native-game-tiled-assets",
                  L"D:\\AI_Claude\\DLSS5-Overlay\\bin\\runtime\\vulkan_fp8\\spv")) {
        std::printf("VkNetwork::Init failed\n");
        return 3;
    }
    double initMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tInit0).count();
    std::printf("VkNetwork Init OK (%.1f ms) | Device: %s | Weights VRAM: %.2f MiB\n",
                initMs, net.DeviceName().c_str(), net.WeightBytes() / 1048576.0);
    std::fflush(stdout);

    auto bench = [&](uint32_t W, uint32_t H, uint32_t passes, int iters) {
        if (!net.Resize(W, H, passes, {})) {
            std::printf("Resize %ux%u p%u failed\n", W, H, passes);
            return;
        }
        vkfp8::VkBuf bIn{}, bOut{};
        net.Ctx().CreateBuffer(size_t(W) * H * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, bIn);
        net.Ctx().CreateBuffer(size_t(W) * H * 12, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, bOut);
        float* pin = static_cast<float*>(bIn.mapped);
        for (size_t i = 0; i < size_t(W) * H * 4; ++i) pin[i] = 0.25f + 0.1f * float(i % 7);

        // Warmup (includes command buffer recording)
        for (int i = 0; i < 3; ++i)
            net.Run(bIn, bOut, 0);

        double st[7]{};
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < iters; ++i)
            net.Run(bIn, bOut, 0, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, 0, i == iters - 1 ? st : nullptr);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / iters;
        if (passes == 1) {
            std::printf("  Stages (ms): Pref+B0=%.2f C32=%.2f C64-256=%.2f C512E=%.2f ViT=%.2f Dec=%.2f Post70=%.2f\n",
                        st[0], st[1], st[2], st[3], st[4], st[5], st[6]);
        }

        const float* pout = static_cast<const float*>(bOut.mapped);
        size_t bad = 0;
        double sum = 0;
        for (size_t i = 0; i < size_t(W) * H * 3; ++i) {
            if (!std::isfinite(pout[i])) ++bad;
            else sum += pout[i];
        }
        std::printf("Vulkan FP8 %ux%u p=%u: %.2f ms (%.1f FPS) | ActVRAM=%.2f MiB | TotalVRAM=%.2f MiB | bad=%zu mean=%.5f\n",
                    W, H, passes, ms, 1000.0 / ms,
                    net.ActivationBytes() / 1048576.0,
                    (net.WeightBytes() + net.ActivationBytes()) / 1048576.0,
                    bad, sum / (size_t(W) * H * 3));
        std::fflush(stdout);
        net.Ctx().DestroyBuffer(bIn);
        net.Ctx().DestroyBuffer(bOut);
    };

    bench(1920, 1088, 1, 15);
    bench(1920, 1088, 2, 10);
    bench(2560, 1472, 1, 10);

    net.Shutdown();
    return 0;
}
