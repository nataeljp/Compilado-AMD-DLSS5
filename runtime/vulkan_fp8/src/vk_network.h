#pragma once
#include "vk_device.h"
#include "vk_weights.h"
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace vkfp8 {

struct VkPipe {
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
};

struct BlockWeight {
    // FFN
    VkBuf wExp, wCon, wProj, ffnScale;
    // Attention
    VkBuf wQkv, wAttnProj, relBias, qScale, attnScale;
    // C512 split
    VkBuf wMix, wSplitExp[8], wSplitCon[8];
    // Down / Up / Prefix / Post
    VkBuf wMat, scale;
};

class VkNetwork {
public:
    bool Init(ID3D12Device* d3d, const std::wstring& assetsDir, const std::wstring& spvDir);
    void Shutdown();

    bool Resize(uint32_t width, uint32_t height, uint32_t passes, const std::set<uint32_t>& skip);
    bool Run(const VkBuf& rgbaIn, const VkBuf& rgbOut, uint32_t seed,
             VkSemaphore waitSem = VK_NULL_HANDLE, uint64_t waitVal = 0,
             VkSemaphore sigSem = VK_NULL_HANDLE, uint64_t sigVal = 0,
             double* stageMsOut = nullptr);

    uint64_t ActivationBytes() const { return actBytes_; }
    uint64_t WeightBytes() const { return weightBytes_; }
    const std::string& DeviceName() const { return ctx_.deviceName; }
    const VkCtx& Ctx() const { return ctx_; }

private:
    bool LoadPipes(const std::wstring& spvDir);
    bool LoadNetworkWeights(const std::wstring& assetsDir);
    void FreeActivations();
    void RecordPass(VkCommandBuffer cmd, const VkBuf& rgbaIn, const VkBuf& rgbOut, uint32_t seed);

    VkCtx ctx_{};
    uint32_t W_ = 0, H_ = 0, passes_ = 1;
    std::set<uint32_t> skip_;
    uint64_t actBytes_ = 0, weightBytes_ = 0;

    VkPipe pGemm64_{}, pGemm32_{}, pAct_{}, pRes_{}, pNorm_{}, pSwin_{}, pVit_{}, pPrefix_{}, pSpatial_{}, pC32Fused_{};
    std::unordered_map<std::string, BlockWeight> bw_;
    std::vector<VkBuf> ownedWeightBufs_;

    // Compact pooled activation buffers
    VkBuf bPing_{}, bPong_{}, bFeat_{}, bF32_{}, bQkvF32_{}, bQkvU8_{}, bAv_{}, bZero_{};
    VkBuf bSkips_[5]{}; // 0: C32(W/2,H/2), 1: C64(W/4,H/4), 2: C128(W/8,H/8), 3: C256(W/16,H/16), 4: C512(W/32,H/32)
    VkBuf bSkip0_{};    // C32(W,H)
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkQueryPool qp_ = VK_NULL_HANDLE;
    bool recorded_ = false;
    const VkBuf* recIn_ = nullptr;
    const VkBuf* recOut_ = nullptr;
    uint32_t recSeed_ = 0;
};

} // namespace vkfp8
