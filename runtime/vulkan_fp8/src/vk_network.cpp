#include "vk_network.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace vkfp8 {

static bool ReadFloatAsset(const std::wstring& dir, const std::string& stem, std::vector<float>& out) {
    for (const auto& ext : {L".f16", L".f32"}) {
        std::wstring wname(stem.begin(), stem.end());
        std::wstring path = dir + L"\\" + wname + ext;
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) continue;
        size_t sz = size_t(f.tellg());
        f.seekg(0);
        if (ext == std::wstring(L".f16")) {
            std::vector<uint16_t> h(sz / 2);
            if (!f.read(reinterpret_cast<char*>(h.data()), sz)) return false;
            out.resize(h.size());
            for (size_t i = 0; i < h.size(); ++i) out[i] = VkWeights::HalfToFloat(h[i]);
        } else {
            out.resize(sz / 4);
            if (!f.read(reinterpret_cast<char*>(out.data()), sz)) return false;
        }
        return true;
    }
    return false;
}

static std::vector<uint8_t> TransposeToFp8(const std::vector<float>& src, size_t off, uint32_t rows, uint32_t cols) {
    std::vector<uint8_t> out(size_t(rows) * cols);
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
            out[size_t(c) * rows + r] = VkWeights::FloatToFp8E4M3(src[off + size_t(r) * cols + c]);
    return out;
}

static VkPipe CreateComputePipe(const VkCtx& ctx, const std::wstring& spvPath, uint32_t numBufs, uint32_t pcBytes, bool forceWave32) {
    std::ifstream f(spvPath, std::ios::binary | std::ios::ate);
    if (!f) throw std::runtime_error("missing spv");
    size_t sz = size_t(f.tellg());
    f.seekg(0);
    std::vector<uint32_t> code(sz / 4);
    f.read(reinterpret_cast<char*>(code.data()), sz);

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sz;
    smci.pCode = code.data();
    VkShaderModule sm{};
    if (vkCreateShaderModule(ctx.dev, &smci, nullptr, &sm) != VK_SUCCESS)
        throw std::runtime_error("vkCreateShaderModule failed");

    std::vector<VkDescriptorSetLayoutBinding> b(numBufs);
    for (uint32_t i = 0; i < numBufs; ++i) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = numBufs;
    dslci.pBindings = b.data();
    VkPipe p{};
    vkCreateDescriptorSetLayout(ctx.dev, &dslci, nullptr, &p.dsl);

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, pcBytes};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &p.dsl;
    if (pcBytes) { plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr; }
    vkCreatePipelineLayout(ctx.dev, &plci, nullptr, &p.pl);

    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rsg{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
    rsg.requiredSubgroupSize = 32;
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  forceWave32 ? &rsg : nullptr,
                  forceWave32 ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0u,
                  VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr};
    cpci.layout = p.pl;
    if (vkCreateComputePipelines(ctx.dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &p.pipe) != VK_SUCCESS)
        throw std::runtime_error("vkCreateComputePipelines failed");
    vkDestroyShaderModule(ctx.dev, sm, nullptr);
    return p;
}

static void DestroyPipe(const VkCtx& ctx, VkPipe& p) {
    if (p.pipe) vkDestroyPipeline(ctx.dev, p.pipe, nullptr);
    if (p.pl) vkDestroyPipelineLayout(ctx.dev, p.pl, nullptr);
    if (p.dsl) vkDestroyDescriptorSetLayout(ctx.dev, p.dsl, nullptr);
    p = {};
}

bool VkNetwork::LoadPipes(const std::wstring& spvDir) {
    try {
        pGemm64_  = CreateComputePipe(ctx_, spvDir + L"\\gemm_fp8_64x64_lds.spv", 3, 12, true);
        pGemm32_  = CreateComputePipe(ctx_, spvDir + L"\\gemm_fp8_32x32.spv", 3, 12, true);
        pAct_     = CreateComputePipe(ctx_, spvDir + L"\\act_poly_fp8.spv", 2, 8, true);
        pRes_     = CreateComputePipe(ctx_, spvDir + L"\\res_hrtz_fp8.spv", 4, 16, true);
        pNorm_    = CreateComputePipe(ctx_, spvDir + L"\\qkv_rmsnorm_fp8.spv", 3, 12, true);
        pSwin_    = CreateComputePipe(ctx_, spvDir + L"\\swin_attn_8x8.spv", 3, 12, true);
        pVit_     = CreateComputePipe(ctx_, spvDir + L"\\vit_attn.spv", 2, 4, true);
        pPrefix_   = CreateComputePipe(ctx_, spvDir + L"\\prefix_embed.spv", 4, 16, false);
        pSpatial_  = CreateComputePipe(ctx_, spvDir + L"\\spatial_ops.spv", 6, 36, false);
        pC32Fused_ = CreateComputePipe(ctx_, spvDir + L"\\c32_fused_window.spv", 10, 24, false);
        return true;
    } catch (...) {
        return false;
    }
}

bool VkNetwork::LoadNetworkWeights(const std::wstring& assetsDir) {
    auto upload = [&](const void* data, size_t bytes) -> VkBuf {
        VkBuf stg{}, dev{};
        if (!ctx_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, stg))
            throw std::runtime_error("staging alloc failed");
        std::memcpy(stg.mapped, data, bytes);
        if (!ctx_.CreateBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, dev)) {
            ctx_.DestroyBuffer(stg);
            throw std::runtime_error("device weight alloc failed");
        }
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = ctx_.cmdPool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
        VkCommandBuffer c{}; vkAllocateCommandBuffers(ctx_.dev, &cbai, &c);
        VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(c, &cbbi);
        VkBufferCopy reg{0, 0, bytes}; vkCmdCopyBuffer(c, stg.buf, dev.buf, 1, &reg);
        vkEndCommandBuffer(c);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &c;
        vkQueueSubmit(ctx_.queue, 1, &si, VK_NULL_HANDLE); vkQueueWaitIdle(ctx_.queue);
        vkFreeCommandBuffers(ctx_.dev, ctx_.cmdPool, 1, &c);
        ctx_.DestroyBuffer(stg);
        weightBytes_ += bytes;
        ownedWeightBufs_.push_back(dev);
        return dev;
    };

    try {
        std::vector<float> v;
        auto loadC32 = [&](const std::string& stem, bool hasPrefix) {
            BlockWeight b{};
            if (!ReadFloatAsset(assetsDir, stem + "-ffn", v)) throw std::runtime_error("missing " + stem + "-ffn");
            if (hasPrefix) b.wMat = upload(v.data(), 512 * 4); // [32, 16] f32 prefix
            auto exp = TransposeToFp8(v, 512, 128, 32);
            auto con = TransposeToFp8(v, 512 + 4096, 32, 128);
            b.wExp = upload(exp.data(), exp.size());
            b.wCon = upload(con.data(), con.size());
            b.ffnScale = upload(v.data() + 512 + 8192, 32 * 4);

            if (!ReadFloatAsset(assetsDir, stem + "-attention", v)) throw std::runtime_error("missing " + stem + "-attention");
            auto qkv = TransposeToFp8(v, 0, 96, 32);
            auto prj = TransposeToFp8(v, 3072, 32, 32);
            b.wQkv = upload(qkv.data(), qkv.size());
            b.wAttnProj = upload(prj.data(), prj.size());
            b.relBias = upload(v.data() + 4096, 4096 * 4);
            b.qScale = upload(v.data() + 8192, 4);
            b.attnScale = upload(v.data() + 8193, 32 * 4);
            bw_[stem] = b;
        };

        auto loadMh = [&](const std::string& stem, uint32_t C) {
            BlockWeight b{};
            uint32_t CC = C * C;
            if (!ReadFloatAsset(assetsDir, stem + "-ffn", v)) throw std::runtime_error("missing " + stem + "-ffn");
            auto exp = TransposeToFp8(v, 0, 4 * C, C);
            auto con = TransposeToFp8(v, 4 * CC, C, 4 * C);
            auto prj = TransposeToFp8(v, 8 * CC, C, C);
            b.wExp = upload(exp.data(), exp.size());
            b.wCon = upload(con.data(), con.size());
            b.wProj = upload(prj.data(), prj.size());
            b.ffnScale = upload(v.data() + 9 * CC, C * 4);

            if (!ReadFloatAsset(assetsDir, stem + "-attention", v)) throw std::runtime_error("missing " + stem + "-attention");
            auto qkv = TransposeToFp8(v, 0, 3 * C, C);
            auto apj = TransposeToFp8(v, 3 * CC, C, C);
            b.wQkv = upload(qkv.data(), qkv.size());
            b.wAttnProj = upload(apj.data(), apj.size());
            size_t tail = 4 * CC;
            b.relBias = upload(v.data() + tail, (C / 32) * 4096 * 4);
            b.qScale = upload(v.data() + tail + (C / 32) * 4096, (C / 32) * 4);
            b.attnScale = upload(v.data() + tail + (C / 32) * 4096 + (C / 32), C * 4);
            bw_[stem] = b;
        };

        auto loadC512 = [&](const std::string& stem) {
            BlockWeight b{};
            if (!ReadFloatAsset(assetsDir, stem + "-ffwd", v)) throw std::runtime_error("missing " + stem + "-ffwd");
            auto mix = TransposeToFp8(v, 0, 512, 512);
            b.wMix = upload(mix.data(), mix.size());
            std::vector<uint8_t> expBD(512 * 2048, 0), conBD(2048 * 512, 0);
            for (int g = 0; g < 8; ++g) {
                auto se = TransposeToFp8(v, 262144 + size_t(g) * 16384, 256, 64);
                for (int r = 0; r < 64; ++r)
                    memcpy(&expBD[(g * 64 + r) * 2048 + g * 256], &se[r * 256], 256);
                auto sc = TransposeToFp8(v, 393216 + size_t(g) * 16384, 64, 256);
                for (int r = 0; r < 256; ++r)
                    memcpy(&conBD[(g * 256 + r) * 512 + g * 64], &sc[r * 64], 64);
            }
            b.wExp = upload(expBD.data(), expBD.size());
            b.wCon = upload(conBD.data(), conBD.size());
            if (!ReadFloatAsset(assetsDir, stem + "-ffwd-projection", v)) throw std::runtime_error("missing " + stem + "-ffwd-projection");
            auto prj = TransposeToFp8(v, 0, 512, 512);
            b.wProj = upload(prj.data(), prj.size());
            b.ffnScale = upload(v.data() + 262144, 512 * 4);

            if (!ReadFloatAsset(assetsDir, stem + "-attention", v)) throw std::runtime_error("missing " + stem + "-attention");
            const uint32_t C = 512, CC = C * C;
            auto qkv = TransposeToFp8(v, 0, 3 * C, C);
            auto apj = TransposeToFp8(v, 3 * CC, C, C);
            b.wQkv = upload(qkv.data(), qkv.size());
            b.wAttnProj = upload(apj.data(), apj.size());
            size_t tail = 4 * CC;
            b.relBias = upload(v.data() + tail, 16 * 4096 * 4);
            b.qScale = upload(v.data() + tail + 16 * 4096, 16 * 4);
            b.attnScale = upload(v.data() + tail + 16 * 4096 + 16, C * 4);
            bw_[stem] = b;
        };

        auto loadVit = [&](const std::string& stem) {
            BlockWeight b{};
            if (!ReadFloatAsset(assetsDir, stem + "-expand", v)) throw std::runtime_error("missing " + stem + "-expand");
            auto exp = TransposeToFp8(v, 0, 4096, 1024);
            b.wExp = upload(exp.data(), exp.size());

            if (!ReadFloatAsset(assetsDir, stem + "-contract", v)) throw std::runtime_error("missing " + stem + "-contract");
            auto con = TransposeToFp8(v, 0, 1024, 4096);
            b.wCon = upload(con.data(), con.size());
            b.ffnScale = upload(v.data() + 4194304, 1024 * 4);

            if (!ReadFloatAsset(assetsDir, stem + "-qkv", v)) throw std::runtime_error("missing " + stem + "-qkv");
            auto qkv = TransposeToFp8(v, 0, 3072, 1024);
            b.wQkv = upload(qkv.data(), qkv.size());
            b.qScale = upload(v.data() + 3145728, 32 * 4);

            if (!ReadFloatAsset(assetsDir, stem + "-projection", v)) throw std::runtime_error("missing " + stem + "-projection");
            auto prj = TransposeToFp8(v, 0, 1024, 1024);
            b.wAttnProj = upload(prj.data(), prj.size());
            b.attnScale = upload(v.data() + 1048576, 1024 * 4);
            bw_[stem] = b;
        };

        auto loadDs = [&](const std::string& key, const std::string& stem, uint32_t C) {
            BlockWeight b{};
            if (!ReadFloatAsset(assetsDir, stem, v)) throw std::runtime_error("missing " + stem);
            auto m = TransposeToFp8(v, 0, 2 * C, C);
            b.wMat = upload(m.data(), m.size());
            bw_[key] = b;
        };

        auto loadUp = [&](const std::string& key, const std::string& stem, uint32_t C) {
            BlockWeight b{};
            if (!ReadFloatAsset(assetsDir, stem, v)) throw std::runtime_error("missing " + stem);
            auto m = TransposeToFp8(v, 0, C, 2 * C);
            b.wMat = upload(m.data(), m.size());
            b.scale = upload(v.data() + size_t(2) * C * C, C * 4);
            bw_[key] = b;
        };

        loadC32("block0", true);
        for (int i = 1; i <= 4; ++i) loadC32("block" + std::to_string(i), false);
        loadDs("ds4", "block4-ds", 32);
        for (int i = 5; i <= 8; ++i) loadMh("block" + std::to_string(i), 64);
        loadDs("ds8", "block8-ds", 64);
        for (int i = 9; i <= 14; ++i) loadMh("block" + std::to_string(i), 128);
        loadDs("ds14", "block14-ds", 128);
        for (int i = 15; i <= 22; ++i) loadMh("block" + std::to_string(i), 256);
        loadDs("ds22", "block22-ds", 256);
        for (int i = 23; i <= 30; ++i) loadC512("block" + std::to_string(i));
        loadDs("head", "head-matrix", 512);
        for (int i = 31; i <= 38; ++i) loadVit("block" + std::to_string(i));
        loadUp("up39", "decoder39-weights", 512);
        for (int i = 40; i <= 47; ++i) loadC512("block" + std::to_string(i));
        loadUp("up48", "block48-weights", 256);
        for (int i = 48; i <= 55; ++i) loadMh("block" + std::to_string(i), 256);
        loadUp("up56", "block56-weights", 128);
        for (int i = 56; i <= 61; ++i) loadMh("block" + std::to_string(i), 128);
        loadUp("up62", "block62-weights", 64);
        for (int i = 62; i <= 65; ++i) loadMh("block" + std::to_string(i), 64);
        loadUp("up66", "block66-weights", 32);
        for (int i = 66; i <= 69; ++i) loadC32("block" + std::to_string(i), false);

        loadC32("post70", false);
        if (!ReadFloatAsset(assetsDir, "post70-scales", v)) throw std::runtime_error("missing post70-scales");
        bw_["post70-scales"].scale = upload(v.data(), 64 * 4);
        if (!ReadFloatAsset(assetsDir, "post70-head", v)) throw std::runtime_error("missing post70-head");
        bw_["post70-head"].scale = upload(v.data(), 96 * 4);

        return true;
    } catch (...) {
        return false;
    }
}

bool VkNetwork::Init(ID3D12Device* d3d, const std::wstring& assetsDir, const std::wstring& spvDir) {
    if (!ctx_.InitFromD3D12(d3d)) return false;
    if (!LoadPipes(spvDir)) return false;
    if (!LoadNetworkWeights(assetsDir)) return false;

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = ctx_.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(ctx_.dev, &cbai, &cmd_) != VK_SUCCESS) return false;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 8;
    vkCreateQueryPool(ctx_.dev, &qpci, nullptr, &qp_);
    return true;
}

void VkNetwork::FreeActivations() {
    if (ctx_.dev) vkDeviceWaitIdle(ctx_.dev);
    bQkvF32_ = {};
    for (auto* b : {&bPing_, &bPong_, &bFeat_, &bF32_, &bQkvU8_, &bAv_, &bZero_, &bSkip0_})
        ctx_.DestroyBuffer(*b);
    for (int i = 0; i < 5; ++i) ctx_.DestroyBuffer(bSkips_[i]);
    actBytes_ = 0;
    recorded_ = false;
}

bool VkNetwork::Resize(uint32_t width, uint32_t height, uint32_t passes, const std::set<uint32_t>& skip) {
    if (W_ == width && H_ == height && passes_ == passes && skip_ == skip && bPing_.buf != VK_NULL_HANDLE)
        return true;
    FreeActivations();
    W_ = width; H_ = height; passes_ = passes; skip_ = skip;

    auto mk = [&](VkDeviceSize bytes, VkBuf& b) -> bool {
        if (!ctx_.CreateBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b))
            return false;
        actBytes_ += bytes;
        return true;
    };

    const uint32_t stripeH = std::max(8u, ((H_ / 4) + 7u) & ~7u);
    const size_t maxStripePix = size_t(W_ + 16) * (stripeH + 16);
    const size_t maxMhPix = size_t(W_ / 2 + 16) * (H_ / 2 + 16);
    const size_t c64Pix = size_t(W_ / 4 + 16) * (H_ / 4 + 16);
    const size_t c128Pix = size_t(W_ / 8 + 16) * (H_ / 8 + 16);
    const size_t c256Pix = size_t(W_ / 16 + 16) * (H_ / 16 + 16);
    const size_t c512Pix = size_t(W_ / 32 + 16) * (H_ / 32 + 16);
    const size_t vitTok = ((size_t(W_ / 64 + 3) / 4 * 4) * (size_t(H_ / 64 + 3) / 4 * 4) + 63) & ~size_t(63);
    const size_t ffnMaxElems = std::max({maxStripePix * 128, maxMhPix * 128, c64Pix * 256, c128Pix * 512, c256Pix * 1024, c512Pix * 2048, vitTok * 4096});
    const size_t qkvMaxElems = std::max({maxStripePix * 96, maxMhPix * 96, c64Pix * 192, c128Pix * 384, c256Pix * 768, c512Pix * 1536, vitTok * 3072});
    const size_t pingBytes = std::max({maxStripePix * 32, maxMhPix * 32, c64Pix * 64, c128Pix * 128, c256Pix * 256, c512Pix * 512, vitTok * 1024});

    // Alias bQkvF32_ onto bF32_ since FFN and QKV never execute concurrently
    if (!mk(pingBytes, bPing_) || !mk(pingBytes, bPong_) || !mk(pingBytes, bFeat_) ||
        !mk(std::max(ffnMaxElems, qkvMaxElems) * 4, bF32_) ||
        !mk(std::max(ffnMaxElems, qkvMaxElems), bQkvU8_) || !mk(pingBytes, bAv_) || !mk(64, bZero_))
        return false;
    bQkvF32_ = bF32_;

    if (!mk(size_t(W_) * H_ * 32, bSkip0_)) return false;
    const uint32_t sw[5] = {W_, W_ / 4, W_ / 8, W_ / 16, W_ / 32};
    const uint32_t sh[5] = {H_, H_ / 4, H_ / 8, H_ / 16, H_ / 32};
    const uint32_t sc[5] = {32, 64, 128, 256, 512};
    for (int i = 0; i < 5; ++i) {
        if (!mk(size_t(sw[i] + 16) * (sh[i] + 16) * sc[i], bSkips_[i])) return false;
    }
    return true;
}

void VkNetwork::RecordPass(VkCommandBuffer cmd, const VkBuf& rgbaIn, const VkBuf& rgbOut, uint32_t seed) {
    vkResetDescriptorPool(ctx_.dev, ctx_.descPool, 0);

    auto barrier = [&]() {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    };

    auto bind = [&](const VkPipe& p, const std::vector<VkBuffer>& bufs) {
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = ctx_.descPool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &p.dsl;
        VkDescriptorSet ds{};
        vkAllocateDescriptorSets(ctx_.dev, &dsai, &ds);
        std::vector<VkDescriptorBufferInfo> infos(bufs.size());
        std::vector<VkWriteDescriptorSet> writes(bufs.size());
        for (size_t i = 0; i < bufs.size(); ++i) {
            infos[i] = {bufs[i], 0, VK_WHOLE_SIZE};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, uint32_t(i), 0, 1,
                         VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
        }
        vkUpdateDescriptorSets(ctx_.dev, uint32_t(writes.size()), writes.data(), 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pl, 0, 1, &ds, 0, nullptr);
    };

    auto gemm = [&](VkBuffer A, VkBuffer B, VkBuffer C, uint32_t M, uint32_t N, uint32_t K) {
        if (N >= 64 && (N % 64) == 0 && (K % 32) == 0) {
            uint32_t mp = (M + 63u) & ~63u;
            bind(pGemm64_, {A, B, C});
            uint32_t pc[3] = {mp, N, K};
            vkCmdPushConstants(cmd, pGemm64_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc);
            vkCmdDispatch(cmd, N / 64, mp / 64, 1);
        } else {
            uint32_t mp = (M + 31u) & ~31u;
            bind(pGemm32_, {A, B, C});
            uint32_t pc[3] = {mp, N, K};
            vkCmdPushConstants(cmd, pGemm32_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc);
            vkCmdDispatch(cmd, N / 32, mp / 32, 1);
        }
        barrier();
    };

    auto act = [&](VkBuffer inF32, VkBuffer outU8, uint32_t count, uint32_t mode) {
        bind(pAct_, {inF32, outU8});
        uint32_t pc[2] = {count, mode};
        vkCmdPushConstants(cmd, pAct_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
        vkCmdDispatch(cmd, (count + 255) / 256, 1, 1);
        barrier();
    };

    auto resHrtz = [&](VkBuffer accF32, VkBuffer resU8, VkBuffer scale, VkBuffer outU8, uint32_t tokens, uint32_t C) {
        bind(pRes_, {accF32, resU8, scale, outU8});
        uint32_t pc[4] = {tokens, C, 0, 0};
        vkCmdPushConstants(cmd, pRes_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
        vkCmdDispatch(cmd, (tokens * C + 255) / 256, 1, 1);
        barrier();
    };

    auto spatial = [&](uint32_t mode, VkBuffer a, VkBuffer b, VkBuffer s, VkBuffer out8,
                       VkBuffer rgba, VkBuffer rgb, uint32_t w, uint32_t h,
                       uint32_t ww, uint32_t hh, uint32_t sx, uint32_t sy, uint32_t C, uint32_t scaleOrYOff = 0) {
        bind(pSpatial_, {a, b, s, out8, rgba, rgb});
        uint32_t pc[9] = {mode, w, h, ww, hh, sx, sy, C, scaleOrYOff};
        vkCmdPushConstants(cmd, pSpatial_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 36, pc);
        uint32_t n = mode == 0 ? ww * hh * C : mode == 5 ? w * h : w * h * C;
        vkCmdDispatch(cmd, (n + 255) / 256, 1, 1);
        barrier();
    };

    auto runSwinBlock = [&](const std::string& stem, VkBuffer inRas, VkBuffer outRas,
                            uint32_t w, uint32_t h, uint32_t C, uint32_t shift, bool isC32,
                            uint32_t readYOff = 0, uint32_t hIn = 0, uint32_t syIn = 0, uint32_t yOutOff = 0) {
        const auto& b = bw_.at(stem);
        const uint32_t sx = (shift & 1) ? 4 : 0, sy = (shift & 2) ? 4 : 0;
        const uint32_t ww = (w + 2 * sx + 7) & ~7u, hh = (h + 2 * sy + 7) & ~7u;
        const uint32_t M = ww * hh, wins = M / 64;
        VkBuffer cur = bPing_.buf;
        spatial(0, inRas, bZero_.buf, bZero_.buf, cur, bZero_.buf, bZero_.buf, w, hIn ? hIn : h, ww, hh, sx, hIn ? syIn : sy, C, readYOff);

        // FFN
        gemm(cur, b.wExp.buf, bF32_.buf, M, 4 * C, C);
        act(bF32_.buf, bQkvU8_.buf, M * 4 * C, 0);
        gemm(bQkvU8_.buf, b.wCon.buf, bF32_.buf, M, C, 4 * C);
        if (isC32) {
            resHrtz(bF32_.buf, cur, b.ffnScale.buf, bFeat_.buf, M, C);
        } else {
            act(bF32_.buf, bPong_.buf, M * C, 1);
            gemm(bPong_.buf, b.wProj.buf, bF32_.buf, M, C, C);
            resHrtz(bF32_.buf, cur, b.ffnScale.buf, bFeat_.buf, M, C);
        }

        // Attention
        gemm(bFeat_.buf, b.wQkv.buf, bQkvF32_.buf, M, 3 * C, C);
        bind(pNorm_, {bQkvF32_.buf, b.qScale.buf, bQkvU8_.buf});
        { uint32_t pc[3] = {M, C, 0}; vkCmdPushConstants(cmd, pNorm_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
        vkCmdDispatch(cmd, M * 3 * (C / 32), 1, 1);
        barrier();

        bind(pSwin_, {bQkvU8_.buf, b.relBias.buf, bAv_.buf});
        { uint32_t pc[3] = {wins, C, 0}; vkCmdPushConstants(cmd, pSwin_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
        vkCmdDispatch(cmd, wins * (C / 32), 1, 1);
        barrier();

        gemm(bAv_.buf, b.wAttnProj.buf, bF32_.buf, M, C, C);
        resHrtz(bF32_.buf, bFeat_.buf, b.attnScale.buf, bPong_.buf, M, C);
        spatial(1, bPong_.buf, bZero_.buf, bZero_.buf, outRas, bZero_.buf, bZero_.buf, w, h, ww, hh, sx, sy, C, yOutOff);
    };

    auto runVitBlock = [&](const std::string& stem, VkBuffer inOut, uint32_t M) {
        const auto& b = bw_.at(stem);
        gemm(inOut, b.wExp.buf, bF32_.buf, M, 4096, 1024);
        act(bF32_.buf, bQkvU8_.buf, M * 4096, 0);
        gemm(bQkvU8_.buf, b.wCon.buf, bF32_.buf, M, 1024, 4096);
        resHrtz(bF32_.buf, inOut, b.ffnScale.buf, bFeat_.buf, M, 1024);

        gemm(bFeat_.buf, b.wQkv.buf, bQkvF32_.buf, M, 3072, 1024);
        bind(pNorm_, {bQkvF32_.buf, b.qScale.buf, bQkvU8_.buf});
        { uint32_t pc[3] = {M, 1024, 0}; vkCmdPushConstants(cmd, pNorm_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
        vkCmdDispatch(cmd, M * 3 * 32, 1, 1);
        barrier();

        bind(pVit_, {bQkvU8_.buf, bAv_.buf});
        vkCmdPushConstants(cmd, pVit_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &M);
        vkCmdDispatch(cmd, M * 32, 1, 1);
        barrier();

        gemm(bAv_.buf, b.wAttnProj.buf, bF32_.buf, M, 1024, 1024);
        resHrtz(bF32_.buf, bFeat_.buf, b.attnScale.buf, inOut, M, 1024);
    };

    // Pass 1..passes_
    if (qp_) vkCmdResetQueryPool(cmd, qp_, 0, 8);
    if (qp_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 0);
    for (uint32_t pass = 0; pass < passes_; ++pass) {
        // 1. Prefix -> bSkips_[0] (W, H, 32)
        bind(pPrefix_, {rgbaIn.buf, rgbaIn.buf, bw_.at("block0").wMat.buf, bSkips_[0].buf});
        { uint32_t pc[4] = {W_, H_, seed, 0}; vkCmdPushConstants(cmd, pPrefix_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc); }
        vkCmdDispatch(cmd, (W_ * H_ + 255) / 256, 1, 1);
        barrier();

        // block0 (C32) -> bSkip0_ in 4 horizontal stripes to keep ActVRAM low
        const uint32_t stripeH = std::max(8u, ((H_ / 4) + 7u) & ~7u);
        for (uint32_t y0 = 0; y0 < H_; y0 += stripeH) {
            uint32_t sh = std::min(stripeH, H_ - y0);
            runSwinBlock("block0", bSkips_[0].buf, bSkip0_.buf, W_, sh, 32, 0, true, y0, sh, 0, y0);
        }
        if (qp_ && pass == 0) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 1);
        // Down 2x -> bSkips_[0] at W/2, H/2
        spatial(2, bSkip0_.buf, bZero_.buf, bZero_.buf, bSkips_[0].buf, bZero_.buf, bZero_.buf, W_ / 2, H_ / 2, W_, H_, 0, 0, 32);

        const uint32_t encShifts[8] = {0, 3, 1, 2, 0, 3, 1, 2};
        for (uint32_t b = 1; b <= 4; ++b)
            if (!skip_.count(b))
                runSwinBlock("block" + std::to_string(b), bSkips_[0].buf, bSkips_[0].buf, W_ / 2, H_ / 2, 32, encShifts[b - 1], true);

        // Down C32 -> C64 -> bSkips_[1]
        spatial(2, bSkips_[0].buf, bZero_.buf, bZero_.buf, bPing_.buf, bZero_.buf, bZero_.buf, W_ / 4, H_ / 4, W_ / 2, H_ / 2, 0, 0, 32);
        gemm(bPing_.buf, bw_.at("ds4").wMat.buf, bF32_.buf, (W_ / 4) * (H_ / 4), 64, 32);
        act(bF32_.buf, bSkips_[1].buf, (W_ / 4) * (H_ / 4) * 64, 1);

        const uint32_t starts[3] = {5, 9, 15}, counts[3] = {4, 6, 8}, chans[3] = {64, 128, 256};
        const char* dsKeys[3] = {"ds8", "ds14", "ds22"};
        if (qp_ && pass == 0) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 2);
        for (int g = 0; g < 3; ++g) {
            uint32_t gw = W_ / (4u << g), gh = H_ / (4u << g), C = chans[g];
            for (uint32_t j = 0; j < counts[g]; ++j) {
                uint32_t b = starts[g] + j;
                if (!skip_.count(b))
                    runSwinBlock("block" + std::to_string(b), bSkips_[g + 1].buf, bSkips_[g + 1].buf, gw, gh, C, encShifts[j], false);
            }
            // Down 2x -> next stage
            spatial(2, bSkips_[g + 1].buf, bZero_.buf, bZero_.buf, bPing_.buf, bZero_.buf, bZero_.buf, gw / 2, gh / 2, gw, gh, 0, 0, C);
            gemm(bPing_.buf, bw_.at(dsKeys[g]).wMat.buf, bF32_.buf, (gw / 2) * (gh / 2), C * 2, C);
            act(bF32_.buf, bSkips_[g + 2].buf, (gw / 2) * (gh / 2) * C * 2, 1);
        }

        // C512 encoder (23..30) via Swin attention + projections
        if (qp_ && pass == 0) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 3);
        const uint32_t w32 = W_ / 32, h32 = H_ / 32;
        for (uint32_t b = 23; b <= 30; ++b) {
            if (!skip_.count(b)) {
                const auto& bw = bw_.at("block" + std::to_string(b));
                const uint32_t sh = encShifts[b - 23];
                const uint32_t sx = (sh & 1) ? 4 : 0, sy = (sh & 2) ? 4 : 0;
                const uint32_t ww = (w32 + 2 * sx + 7) & ~7u, hh = (h32 + 2 * sy + 7) & ~7u;
                const uint32_t M = ww * hh, wins = M / 64;
                spatial(0, bSkips_[4].buf, bZero_.buf, bZero_.buf, bPing_.buf, bZero_.buf, bZero_.buf, w32, h32, ww, hh, sx, sy, 512);
                gemm(bPing_.buf, bw.wMix.buf, bF32_.buf, M, 512, 512);
                act(bF32_.buf, bPong_.buf, M * 512, 1);
                gemm(bPong_.buf, bw.wExp.buf, bF32_.buf, M, 2048, 512);
                act(bF32_.buf, bQkvU8_.buf, M * 2048, 0);
                gemm(bQkvU8_.buf, bw.wCon.buf, bF32_.buf, M, 512, 2048);
                act(bF32_.buf, bPong_.buf, M * 512, 1);
                gemm(bPong_.buf, bw.wProj.buf, bF32_.buf, M, 512, 512);
                resHrtz(bF32_.buf, bPing_.buf, bw.ffnScale.buf, bFeat_.buf, M, 512);

                gemm(bFeat_.buf, bw.wQkv.buf, bQkvF32_.buf, M, 1536, 512);
                bind(pNorm_, {bQkvF32_.buf, bw.qScale.buf, bQkvU8_.buf});
                { uint32_t pc[3] = {M, 512, 0}; vkCmdPushConstants(cmd, pNorm_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
                vkCmdDispatch(cmd, M * 3 * 16, 1, 1);
                barrier();
                bind(pSwin_, {bQkvU8_.buf, bw.relBias.buf, bAv_.buf});
                { uint32_t pc[3] = {wins, 512, 0}; vkCmdPushConstants(cmd, pSwin_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
                vkCmdDispatch(cmd, wins * 16, 1, 1);
                barrier();
                gemm(bAv_.buf, bw.wAttnProj.buf, bF32_.buf, M, 512, 512);
                resHrtz(bF32_.buf, bFeat_.buf, bw.attnScale.buf, bPong_.buf, M, 512);
                spatial(1, bPong_.buf, bZero_.buf, bZero_.buf, bSkips_[4].buf, bZero_.buf, bZero_.buf, w32, h32, ww, hh, sx, sy, 512);
            }
        }

        // Head -> ViT (31..38) -> Dec39
        if (qp_ && pass == 0) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 4);
        const uint32_t w64 = w32 / 2, h64 = h32 / 2, vitM = w64 * h64;
        spatial(2, bSkips_[4].buf, bZero_.buf, bZero_.buf, bPing_.buf, bZero_.buf, bZero_.buf, w64, h64, w32, h32, 0, 0, 512);
        gemm(bPing_.buf, bw_.at("head").wMat.buf, bF32_.buf, vitM, 1024, 512);
        act(bF32_.buf, bPong_.buf, vitM * 1024, 1);
        for (uint32_t b = 31; b <= 38; ++b)
            if (!skip_.count(b))
                runVitBlock("block" + std::to_string(b), bPong_.buf, vitM);

        // Dec39: 1024 -> 512 + upsample + skip
        gemm(bPong_.buf, bw_.at("up39").wMat.buf, bF32_.buf, vitM, 512, 1024);
        act(bF32_.buf, bPing_.buf, vitM * 512, 1);
        spatial(3, bPing_.buf, bSkips_[4].buf, bw_.at("up39").scale.buf, bSkips_[4].buf, bZero_.buf, bZero_.buf, w32, h32, w64, h64, 0, 0, 512);

        // Decoder C512 (40..47)
        if (qp_ && pass == 0) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 5);
        const uint32_t decShifts512[8] = {0, 3, 1, 2, 0, 3, 1, 2};
        for (uint32_t b = 40; b <= 47; ++b) {
            if (!skip_.count(b)) {
                const auto& bw = bw_.at("block" + std::to_string(b));
                const uint32_t sh = decShifts512[b - 40];
                const uint32_t sx = (sh & 1) ? 4 : 0, sy = (sh & 2) ? 4 : 0;
                const uint32_t ww = (w32 + 2 * sx + 7) & ~7u, hh = (h32 + 2 * sy + 7) & ~7u;
                const uint32_t M = ww * hh, wins = M / 64;
                spatial(0, bSkips_[4].buf, bZero_.buf, bZero_.buf, bPing_.buf, bZero_.buf, bZero_.buf, w32, h32, ww, hh, sx, sy, 512);
                gemm(bPing_.buf, bw.wMix.buf, bF32_.buf, M, 512, 512);
                act(bF32_.buf, bPong_.buf, M * 512, 1);
                gemm(bPong_.buf, bw.wExp.buf, bF32_.buf, M, 2048, 512);
                act(bF32_.buf, bQkvU8_.buf, M * 2048, 0);
                gemm(bQkvU8_.buf, bw.wCon.buf, bF32_.buf, M, 512, 2048);
                act(bF32_.buf, bPong_.buf, M * 512, 1);
                gemm(bPong_.buf, bw.wProj.buf, bF32_.buf, M, 512, 512);
                resHrtz(bF32_.buf, bPing_.buf, bw.ffnScale.buf, bFeat_.buf, M, 512);

                gemm(bFeat_.buf, bw.wQkv.buf, bQkvF32_.buf, M, 1536, 512);
                bind(pNorm_, {bQkvF32_.buf, bw.qScale.buf, bQkvU8_.buf});
                { uint32_t pc[3] = {M, 512, 0}; vkCmdPushConstants(cmd, pNorm_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
                vkCmdDispatch(cmd, M * 3 * 16, 1, 1);
                barrier();
                bind(pSwin_, {bQkvU8_.buf, bw.relBias.buf, bAv_.buf});
                { uint32_t pc[3] = {wins, 512, 0}; vkCmdPushConstants(cmd, pSwin_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
                vkCmdDispatch(cmd, wins * 16, 1, 1);
                barrier();
                gemm(bAv_.buf, bw.wAttnProj.buf, bF32_.buf, M, 512, 512);
                resHrtz(bF32_.buf, bFeat_.buf, bw.attnScale.buf, bPong_.buf, M, 512);
                spatial(1, bPong_.buf, bZero_.buf, bZero_.buf, bSkips_[4].buf, bZero_.buf, bZero_.buf, w32, h32, ww, hh, sx, sy, 512);
            }
        }

        // Decoder C256, C128, C64
        const uint32_t decStarts[3] = {48, 56, 62}, decEnds[3] = {55, 61, 65}, decChans[3] = {256, 128, 64};
        const char* upKeys[3] = {"up48", "up56", "up62"};
        const uint32_t decSh[18] = {0,3,1,2,0,3,1,2, 1,2,0,3,1,2, 0,3,1,2};
        uint32_t shIdx = 0;
        VkBuffer curDec = bSkips_[4].buf;
        for (int g = 0; g < 3; ++g) {
            uint32_t ow = W_ / (16u >> g), oh = H_ / (16u >> g), C = decChans[g];
            gemm(curDec, bw_.at(upKeys[g]).wMat.buf, bF32_.buf, (ow / 2) * (oh / 2), C, C * 2);
            act(bF32_.buf, bPing_.buf, (ow / 2) * (oh / 2) * C, 1);
            spatial(3, bPing_.buf, bSkips_[3 - g].buf, bw_.at(upKeys[g]).scale.buf, bSkips_[3 - g].buf, bZero_.buf, bZero_.buf, ow, oh, ow / 2, oh / 2, 0, 0, C);
            curDec = bSkips_[3 - g].buf;
            for (uint32_t b = decStarts[g]; b <= decEnds[g]; ++b, ++shIdx)
                if (!skip_.count(b))
                    runSwinBlock("block" + std::to_string(b), curDec, curDec, ow, oh, C, decSh[shIdx], false);
        }

        // Decoder C32 (66..69)
        gemm(curDec, bw_.at("up66").wMat.buf, bF32_.buf, (W_ / 4) * (H_ / 4), 32, 64);
        act(bF32_.buf, bPing_.buf, (W_ / 4) * (H_ / 4) * 32, 1);
        spatial(3, bPing_.buf, bSkips_[0].buf, bw_.at("up66").scale.buf, bSkips_[0].buf, bZero_.buf, bZero_.buf, W_ / 2, H_ / 2, W_ / 4, H_ / 4, 0, 0, 32);
        const uint32_t c32Sh[4] = {0, 3, 1, 2};
        for (uint32_t b = 66; b <= 69; ++b)
            if (!skip_.count(b))
                runSwinBlock("block" + std::to_string(b), bSkips_[0].buf, bSkips_[0].buf, W_ / 2, H_ / 2, 32, c32Sh[b - 66], true);

        // Post70: Upsample 2x to W_, H_ -> merge with bSkip0_ -> post70 block -> RGB head
        if (qp_ && pass == 0) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 6);
        {
            VkBufferCopy cp{0, 0, VkDeviceSize(W_ / 2) * (H_ / 2) * 32};
            vkCmdCopyBuffer(cmd, bSkips_[0].buf, bPing_.buf, 1, &cp);
            barrier();
        }
        spatial(3, bPing_.buf, bSkip0_.buf, bw_.at("post70-scales").scale.buf, bSkips_[0].buf, bZero_.buf, bZero_.buf, W_, H_, W_ / 2, H_ / 2, 0, 0, 32);
        spatial(4, bSkips_[0].buf, bSkip0_.buf, bw_.at("post70-scales").scale.buf, bSkip0_.buf, bZero_.buf, bZero_.buf, W_, H_, W_, H_, 0, 0, 32);
        for (uint32_t y0 = 0; y0 < H_; y0 += stripeH) {
            uint32_t sh = std::min(stripeH, H_ - y0);
            uint32_t readY = (y0 == 0) ? 0 : (y0 - 4);
            uint32_t hIn = (y0 == 0) ? std::min(H_, sh + 4) : std::min(H_ - readY, sh + 8);
            uint32_t syIn = (y0 == 0) ? 4 : 0;
            runSwinBlock("post70", bSkip0_.buf, bSkips_[0].buf, W_, sh, 32, 3, true, readY, hIn, syIn, y0);
        }
        spatial(5, bSkips_[0].buf, bZero_.buf, bw_.at("post70-head").scale.buf, bZero_.buf, rgbaIn.buf, rgbOut.buf, W_, H_, W_, H_, 0, 0, 32);
    }
    if (qp_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp_, 7);
}

bool VkNetwork::Run(const VkBuf& rgbaIn, const VkBuf& rgbOut, uint32_t seed,
                    VkSemaphore waitSem, uint64_t waitVal, VkSemaphore sigSem, uint64_t sigVal,
                    double* stageMsOut) {
    if (!recorded_ || recIn_ != &rgbaIn || recOut_ != &rgbOut || recSeed_ != seed) {
        vkDeviceWaitIdle(ctx_.dev);
        vkResetCommandBuffer(cmd_, 0);
        VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd_, &cbbi);
        RecordPass(cmd_, rgbaIn, rgbOut, seed);
        vkEndCommandBuffer(cmd_);
        recorded_ = true;
        recIn_ = &rgbaIn;
        recOut_ = &rgbOut;
        recSeed_ = seed;
    }

    VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    waitInfo.semaphore = waitSem;
    waitInfo.value = waitVal;
    waitInfo.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

    VkSemaphoreSubmitInfo sigInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    sigInfo.semaphore = sigSem;
    sigInfo.value = sigVal;
    sigInfo.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbsi.commandBuffer = cmd_;

    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = waitSem ? 1u : 0u;
    si.pWaitSemaphoreInfos = waitSem ? &waitInfo : nullptr;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbsi;
    si.signalSemaphoreInfoCount = sigSem ? 1u : 0u;
    si.pSignalSemaphoreInfos = sigSem ? &sigInfo : nullptr;

    if (vkQueueSubmit2(ctx_.queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS)
        return false;
    if (!sigSem) {
        vkQueueWaitIdle(ctx_.queue);
        if (stageMsOut && qp_) {
            uint64_t ts[8]{};
            vkGetQueryPoolResults(ctx_.dev, qp_, 0, 8, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            for (int i = 0; i < 7; ++i)
                stageMsOut[i] = double(ts[i + 1] - ts[i]) * ctx_.timestampPeriod * 1e-6;
        }
    }
    return true;
}

void VkNetwork::Shutdown() {
    FreeActivations();
    if (qp_) { vkDestroyQueryPool(ctx_.dev, qp_, nullptr); qp_ = VK_NULL_HANDLE; }
    if (cmd_) { vkFreeCommandBuffers(ctx_.dev, ctx_.cmdPool, 1, &cmd_); cmd_ = VK_NULL_HANDLE; }
    for (auto& b : ownedWeightBufs_) ctx_.DestroyBuffer(b);
    ownedWeightBufs_.clear();
    bw_.clear();
    for (auto* p : {&pGemm64_, &pGemm32_, &pAct_, &pRes_, &pNorm_, &pSwin_, &pVit_, &pPrefix_, &pSpatial_, &pC32Fused_})
        DestroyPipe(ctx_, *p);
    ctx_.Shutdown();
}

} // namespace vkfp8
