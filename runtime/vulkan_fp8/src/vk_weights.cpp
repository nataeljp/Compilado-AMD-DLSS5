#include "vk_weights.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace vkfp8 {

float VkWeights::HalfToFloat(uint16_t h) {
    uint32_t s = (uint32_t(h) & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 31u;
    uint32_t m = h & 1023u;
    uint32_t u = 0;
    if (e == 31u) {
        u = s | 0x7f800000u | (m << 13);
    } else if (e == 0u) {
        if (m == 0u) u = s;
        else {
            float f = float(m) * 5.9604644775390625e-8f;
            return s ? -f : f;
        }
    } else {
        u = s | ((e + 112u) << 23) | (m << 13);
    }
    float out;
    std::memcpy(&out, &u, 4);
    return out;
}

uint8_t VkWeights::FloatToFp8E4M3(float x) {
    if (!std::isfinite(x) || x == 0.0f) {
        return std::signbit(x) ? 0x80u : 0x00u;
    }
    uint32_t sign = std::signbit(x) ? 0x80u : 0x00u;
    float ax = std::fabs(x);
    if (ax >= 448.0f) return uint8_t(sign | 0x7eu); // max finite E4M3 = 448.0
    if (ax < 0.0009765625f) return uint8_t(sign);   // < 2^-10 rounds to 0
    if (ax < 0.015625f) { // subnormal (< 2^-6): 3-bit mantissa * 2^-9
        float scaled = ax * 512.0f;
        uint32_t q = uint32_t(scaled);
        float r = scaled - float(q);
        if (r > 0.5f || (r == 0.5f && (q & 1u))) ++q;
        if (q >= 8u) return uint8_t(sign | 0x08u);
        return uint8_t(sign | q);
    }
    uint32_t b;
    std::memcpy(&b, &ax, 4);
    int exp = int((b >> 23) & 0xffu) - 127 + 7; // E4M3 bias = 7
    uint32_t mant = b & 0x7fffffu;
    uint32_t qm = mant >> 20;
    uint32_t rem = mant & 0xfffffu;
    if (rem > 0x80000u || (rem == 0x80000u && (qm & 1u))) {
        ++qm;
        if (qm >= 8u) { qm = 0; ++exp; }
    }
    if (exp >= 15 && qm >= 7) return uint8_t(sign | 0x7eu);
    if (exp > 15) return uint8_t(sign | 0x7eu);
    return uint8_t(sign | (uint32_t(exp) << 3) | qm);
}

static bool ReadFloatFile(const std::filesystem::path& p, std::vector<float>& out) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    size_t bytes = size_t(f.tellg());
    f.seekg(0);
    if (p.extension() == L".f16") {
        std::vector<uint16_t> raw(bytes / 2);
        if (!f.read(reinterpret_cast<char*>(raw.data()), bytes)) return false;
        out.resize(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) out[i] = VkWeights::HalfToFloat(raw[i]);
        return true;
    }
    if (p.extension() == L".f32") {
        out.resize(bytes / 4);
        return bool(f.read(reinterpret_cast<char*>(out.data()), bytes));
    }
    return false;
}

static bool IsLinearMatrixFile(const std::string& name) {
    return name.find("-ffn.") != std::string::npos ||
           name.find("-attention.") != std::string::npos ||
           name.find("-ffwd.") != std::string::npos ||
           name.find("-ffwd-projection.") != std::string::npos ||
           name.find("-expand.") != std::string::npos ||
           name.find("-contract.") != std::string::npos ||
           name.find("-qkv.") != std::string::npos ||
           name.find("-projection.") != std::string::npos ||
           name.find("-ds.") != std::string::npos ||
           name.find("-weights.") != std::string::npos ||
           name == "head-matrix.f32" || name == "head-matrix.f16";
}

bool VkWeights::LoadAllFromAssets(const VkCtx& ctx, const std::wstring& assetsDir) {
    namespace fs = std::filesystem;
    fs::path dir(assetsDir);
    if (!fs::exists(dir)) return false;

    std::vector<uint8_t> cpuArena;
    cpuArena.reserve(96ull * 1024 * 1024);

    auto appendAligned = [&](const void* data, size_t bytes, size_t align = 256) -> VkDeviceSize {
        size_t off = (cpuArena.size() + align - 1) & ~(align - 1);
        cpuArena.resize(off + bytes, 0);
        std::memcpy(cpuArena.data() + off, data, bytes);
        return VkDeviceSize(off);
    };

    for (auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        auto ext = e.path().extension().wstring();
        if (ext != L".f32" && ext != L".f16") continue;
        std::string name = e.path().filename().string();
        std::vector<float> vals;
        if (!ReadFloatFile(e.path(), vals) || vals.empty()) continue;

        WeightView wv{};
        wv.elements = uint32_t(vals.size());
        if (IsLinearMatrixFile(name)) {
            std::vector<uint8_t> fp8(vals.size());
            for (size_t i = 0; i < vals.size(); ++i) fp8[i] = FloatToFp8E4M3(vals[i]);
            wv.isFp8 = true;
            wv.bytes = fp8.size();
            wv.offset = appendAligned(fp8.data(), fp8.size());
        } else {
            wv.isFp8 = false;
            wv.bytes = vals.size() * 4;
            wv.offset = appendAligned(vals.data(), wv.bytes);
        }
        views[name] = wv;
    }

    if (cpuArena.empty()) return false;
    arenaUsed = cpuArena.size();

    VkBuf staging{};
    if (!ctx.CreateBuffer(arenaUsed, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging))
        return false;
    std::memcpy(staging.mapped, cpuArena.data(), arenaUsed);

    if (!ctx.CreateBuffer(arenaUsed, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, arena)) {
        ctx.DestroyBuffer(staging);
        return false;
    }

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = ctx.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    vkAllocateCommandBuffers(ctx.dev, &cbai, &cmd);

    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &cbbi);
    VkBufferCopy reg{0, 0, arenaUsed};
    vkCmdCopyBuffer(cmd, staging.buf, arena.buf, 1, &reg);
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(ctx.queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(ctx.queue);

    vkFreeCommandBuffers(ctx.dev, ctx.cmdPool, 1, &cmd);
    ctx.DestroyBuffer(staging);
    return true;
}

void VkWeights::Destroy(const VkCtx& ctx) {
    ctx.DestroyBuffer(arena);
    arenaUsed = 0;
    views.clear();
}

} // namespace vkfp8
