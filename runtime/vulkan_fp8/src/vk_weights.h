#pragma once
#include "vk_device.h"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vkfp8 {

struct WeightView {
    VkDeviceSize offset = 0; // byte offset inside arena
    VkDeviceSize bytes = 0;
    uint32_t elements = 0;
    bool isFp8 = false;
};

struct VkWeights {
    VkBuf arena{};
    VkDeviceSize arenaUsed = 0;
    std::unordered_map<std::string, WeightView> views;

    static uint8_t FloatToFp8E4M3(float x);
    static float HalfToFloat(uint16_t h);

    bool LoadAllFromAssets(const VkCtx& ctx, const std::wstring& assetsDir);
    void Destroy(const VkCtx& ctx);
};

} // namespace vkfp8
