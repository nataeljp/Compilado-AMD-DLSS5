#include "vk_device.h"
#include "vk_weights.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

using Microsoft::WRL::ComPtr;

static float Fp8ToFloat(uint8_t u) {
    uint32_t s = (uint32_t(u) & 0x80u) << 24;
    uint32_t e = (u >> 3) & 0x0fu;
    uint32_t m = u & 0x07u;
    if (e == 0u) {
        if (m == 0u) { float r = 0.0f; std::memcpy(&r, &s, 4); return r; }
        float f = float(m) * (1.0f / 512.0f);
        return s ? -f : f;
    }
    if (e == 15u && m == 7u) return std::nanf("");
    uint32_t f32 = s | ((e + 120u) << 23) | (m << 20);
    float r; std::memcpy(&r, &f32, 4); return r;
}

static float HrtzCpu(float x) {
    uint32_t b; std::memcpy(&b, &x, 4);
    uint32_t a = b & 0x7fffffffu, sg = (b >> 16) & 0x8000u;
    int e = int(a >> 23) - 127;
    uint16_t h;
    if (a >= 0x7f800000u) h = uint16_t(sg | 0x7c00u | ((a & 0x7fffffu) ? 0x200u : 0u));
    else if (e > 15) h = uint16_t(sg | 0x7bffu);
    else if (e < -24) h = uint16_t(sg);
    else if (e < -14) h = uint16_t(sg | (((a & 0x7fffffu) | 0x800000u) >> uint32_t(-e - 1)));
    else h = uint16_t(sg | ((a >> 13) - 0x1c000u));
    return vkfp8::VkWeights::HalfToFloat(h);
}

static std::vector<uint8_t> TransposeFp8(const std::vector<float>& src, size_t offset, uint32_t rows, uint32_t cols) {
    std::vector<uint8_t> out(size_t(rows) * cols);
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
            out[size_t(c) * rows + r] = vkfp8::VkWeights::FloatToFp8E4M3(src[offset + size_t(r) * cols + c]);
    return out;
}

static bool ReadFloats(const std::wstring& path, bool isF16, std::vector<float>& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    size_t sz = size_t(f.tellg()); f.seekg(0);
    if (isF16) {
        std::vector<uint16_t> h(sz / 2);
        f.read((char*)h.data(), sz);
        out.resize(h.size());
        for (size_t i = 0; i < h.size(); ++i) out[i] = vkfp8::VkWeights::HalfToFloat(h[i]);
    } else {
        out.resize(sz / 4);
        f.read((char*)out.data(), sz);
    }
    return true;
}

struct Pipe {
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
};

static Pipe MakePipe(const vkfp8::VkCtx& ctx, const std::string& spvPath, uint32_t nBuf, uint32_t pcBytes) {
    std::ifstream f(spvPath, std::ios::binary | std::ios::ate);
    size_t sz = size_t(f.tellg()); f.seekg(0);
    std::vector<uint32_t> code(sz / 4); f.read((char*)code.data(), sz);
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sz; smci.pCode = code.data();
    VkShaderModule sm{}; vkCreateShaderModule(ctx.dev, &smci, nullptr, &sm);

    std::vector<VkDescriptorSetLayoutBinding> b(nBuf);
    for (uint32_t i = 0; i < nBuf; ++i) {
        b[i].binding = i; b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1; b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = nBuf; dslci.pBindings = b.data();
    Pipe p{}; vkCreateDescriptorSetLayout(ctx.dev, &dslci, nullptr, &p.dsl);

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, pcBytes};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1; plci.pSetLayouts = &p.dsl;
    if (pcBytes) { plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr; }
    vkCreatePipelineLayout(ctx.dev, &plci, nullptr, &p.pl);

    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rsg{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
    rsg.requiredSubgroupSize = 32;
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, &rsg, VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr};
    cpci.layout = p.pl;
    vkCreateComputePipelines(ctx.dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &p.pipe);
    vkDestroyShaderModule(ctx.dev, sm, nullptr);
    return p;
}

static VkDescriptorSet AllocSet(const vkfp8::VkCtx& ctx, VkDescriptorSetLayout dsl, const std::vector<VkBuffer>& bufs) {
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = ctx.descPool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
    VkDescriptorSet ds{}; vkAllocateDescriptorSets(ctx.dev, &dsai, &ds);
    std::vector<VkDescriptorBufferInfo> infos(bufs.size());
    std::vector<VkWriteDescriptorSet> writes(bufs.size());
    for (size_t i = 0; i < bufs.size(); ++i) {
        infos[i] = {bufs[i], 0, VK_WHOLE_SIZE};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, uint32_t(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
    }
    vkUpdateDescriptorSets(ctx.dev, uint32_t(writes.size()), writes.data(), 0, nullptr);
    return ds;
}

int main() {
    ComPtr<IDXGIFactory4> fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    ComPtr<IDXGIAdapter1> ad; ComPtr<ID3D12Device> d3d;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{}; ad->GetDesc1(&d);
        if (d.VendorId == 0x1002 && SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d)))) break;
        ad.Reset();
    }
    vkfp8::VkCtx ctx;
    if (!ctx.InitFromD3D12(d3d.Get())) { std::printf("VkCtx failed\n"); return 1; }

    std::vector<float> fw, aw;
    const std::wstring assets = L"D:\\AI_Claude\\DLSS5-Overlay\\bin\\runtime\\native-game-tiled-assets";
    if (!ReadFloats(assets + L"\\block5-ffn.f16", true, fw) ||
        !ReadFloats(assets + L"\\block5-attention.f32", false, aw)) {
        std::printf("Read block5 weights failed\n"); return 2;
    }

    const uint32_t C = 64, CC = C * C;
    const uint32_t windows = 16, M = windows * 64; // 1024 tokens

    auto wExp = TransposeFp8(fw, 0, 4 * C, C);
    auto wCon = TransposeFp8(fw, 4 * CC, C, 4 * C);
    auto wProj = TransposeFp8(fw, 8 * CC, C, C);
    std::vector<float> ffnScale(fw.begin() + 9 * CC, fw.begin() + 9 * CC + C);

    auto wQkv = TransposeFp8(aw, 0, 3 * C, C);
    auto wAttnProj = TransposeFp8(aw, 3 * CC, C, C);
    size_t tailOff = 4 * CC;
    std::vector<float> relBias(aw.begin() + tailOff, aw.begin() + tailOff + (C / 32) * 4096);
    std::vector<float> qScale(aw.begin() + tailOff + (C / 32) * 4096, aw.begin() + tailOff + (C / 32) * 4096 + C / 32);
    std::vector<float> attnScale(aw.begin() + tailOff + (C / 32) * 4096 + C / 32, aw.end());

    // Input X[M, 64] on E4M3 lattice
    std::vector<uint8_t> xFp8(M * C);
    for (size_t i = 0; i < xFp8.size(); ++i) {
        float v = std::sin(float(i) * 0.017f) * 0.75f;
        xFp8[i] = vkfp8::VkWeights::FloatToFp8E4M3(v);
    }

    auto uploadBuf = [&](const void* data, size_t bytes) -> vkfp8::VkBuf {
        vkfp8::VkBuf b{};
        ctx.CreateBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b);
        if (data) std::memcpy(b.mapped, data, bytes);
        return b;
    };

    auto bX = uploadBuf(xFp8.data(), xFp8.size());
    auto bWExp = uploadBuf(wExp.data(), wExp.size());
    auto bWCon = uploadBuf(wCon.data(), wCon.size());
    auto bWProj = uploadBuf(wProj.data(), wProj.size());
    auto bFfnScale = uploadBuf(ffnScale.data(), ffnScale.size() * 4);
    auto bWQkv = uploadBuf(wQkv.data(), wQkv.size());
    auto bWAttnProj = uploadBuf(wAttnProj.data(), wAttnProj.size());
    auto bRelBias = uploadBuf(relBias.data(), relBias.size() * 4);
    auto bQScale = uploadBuf(qScale.data(), qScale.size() * 4);
    auto bAttnScale = uploadBuf(attnScale.data(), attnScale.size() * 4);

    auto bF32_256 = uploadBuf(nullptr, M * 256 * 4);
    auto bU8_256 = uploadBuf(nullptr, M * 256);
    auto bF32_64 = uploadBuf(nullptr, M * 64 * 4);
    auto bU8_64 = uploadBuf(nullptr, M * 64);
    auto bFeat = uploadBuf(nullptr, M * 64);
    auto bF32_192 = uploadBuf(nullptr, M * 192 * 4);
    auto bU8_192 = uploadBuf(nullptr, M * 192);
    auto bAV = uploadBuf(nullptr, M * 64);
    auto bOut = uploadBuf(nullptr, M * 64);

    const std::string spvDir = "D:\\AI_Claude\\DLSS5-Overlay\\bin\\runtime\\vulkan_fp8\\spv\\";
    Pipe pGemm = MakePipe(ctx, spvDir + "gemm_fp8_64x64_lds.spv", 3, 12);
    Pipe pAct = MakePipe(ctx, spvDir + "act_poly_fp8.spv", 2, 8);
    Pipe pRes = MakePipe(ctx, spvDir + "res_hrtz_fp8.spv", 4, 16);
    Pipe pNorm = MakePipe(ctx, spvDir + "qkv_rmsnorm_fp8.spv", 3, 12);
    Pipe pAttn = MakePipe(ctx, spvDir + "swin_attn_8x8.spv", 3, 12);

    auto ds1 = AllocSet(ctx, pGemm.dsl, {bX.buf, bWExp.buf, bF32_256.buf});
    auto ds2 = AllocSet(ctx, pAct.dsl, {bF32_256.buf, bU8_256.buf});
    auto ds3 = AllocSet(ctx, pGemm.dsl, {bU8_256.buf, bWCon.buf, bF32_64.buf});
    auto ds4 = AllocSet(ctx, pAct.dsl, {bF32_64.buf, bU8_64.buf});
    auto ds5 = AllocSet(ctx, pGemm.dsl, {bU8_64.buf, bWProj.buf, bF32_64.buf});
    auto ds6 = AllocSet(ctx, pRes.dsl, {bF32_64.buf, bX.buf, bFfnScale.buf, bFeat.buf});
    auto ds7 = AllocSet(ctx, pGemm.dsl, {bFeat.buf, bWQkv.buf, bF32_192.buf});
    auto ds8 = AllocSet(ctx, pNorm.dsl, {bF32_192.buf, bQScale.buf, bU8_192.buf});
    auto ds9 = AllocSet(ctx, pAttn.dsl, {bU8_192.buf, bRelBias.buf, bAV.buf});
    auto ds10 = AllocSet(ctx, pGemm.dsl, {bAV.buf, bWAttnProj.buf, bF32_64.buf});
    auto ds11 = AllocSet(ctx, pRes.dsl, {bF32_64.buf, bFeat.buf, bAttnScale.buf, bOut.buf});

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = ctx.cmdPool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    VkCommandBuffer cmd{}; vkAllocateCommandBuffers(ctx.dev, &cbai, &cmd);
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cmd, &cbbi);

    auto barrier = [&]() {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1; di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    };

    auto dispGemm = [&](VkDescriptorSet ds, uint32_t m, uint32_t n, uint32_t k) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pGemm.pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pGemm.pl, 0, 1, &ds, 0, nullptr);
        uint32_t pc[3] = {m, n, k};
        vkCmdPushConstants(cmd, pGemm.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc);
        vkCmdDispatch(cmd, n / 64, m / 64, 1);
        barrier();
    };

    dispGemm(ds1, M, 256, 64);
    vkEndCommandBuffer(cmd);
    {
        VkSubmitInfo si0{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si0.commandBufferCount = 1; si0.pCommandBuffers = &cmd;
        vkQueueSubmit(ctx.queue, 1, &si0, VK_NULL_HANDLE); vkQueueWaitIdle(ctx.queue);
        const float* g1 = static_cast<const float*>(bF32_256.mapped);
        std::vector<float> cX(M * C); for (size_t i = 0; i < cX.size(); ++i) cX[i] = Fp8ToFloat(xFp8[i]);
        double s1 = 0, mx1 = 0; int printed = 0;
        for (uint32_t r = 0; r < M; ++r) for (uint32_t c = 0; c < 256; ++c) {
            float ref = 0; for (uint32_t j = 0; j < 64; ++j) ref += cX[r*64+j] * Fp8ToFloat(wExp[j*256+c]);
            double e = std::fabs(double(g1[r*256+c]) - double(ref)); s1 += e*e; if (e > mx1) mx1 = e;
            if (e > 1e-3 && printed < 6) { std::printf("  mismatch (%u,%u): gpu=%f cpu=%f\n", r, c, g1[r*256+c], ref); ++printed; }
        }
        std::printf("Step1 GEMM parity: RMSE=%.6g max_err=%.6g (g1[0]=%f)\n", std::sqrt(s1/(M*256)), mx1, g1[0]);
    }
    vkResetCommandBuffer(cmd, 0);
    vkBeginCommandBuffer(cmd, &cbbi);
    dispGemm(ds1, M, 256, 64);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pAct.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pAct.pl, 0, 1, &ds2, 0, nullptr);
    { uint32_t pc[2] = {M * 256, 0}; vkCmdPushConstants(cmd, pAct.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc); }
    vkCmdDispatch(cmd, (M * 256 + 255) / 256, 1, 1); barrier();

    dispGemm(ds3, M, 64, 256);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pAct.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pAct.pl, 0, 1, &ds4, 0, nullptr);
    { uint32_t pc[2] = {M * 64, 1}; vkCmdPushConstants(cmd, pAct.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc); }
    vkCmdDispatch(cmd, (M * 64 + 255) / 256, 1, 1); barrier();

    dispGemm(ds5, M, 64, 64);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pRes.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pRes.pl, 0, 1, &ds6, 0, nullptr);
    { uint32_t pc[4] = {M, C, 0, 0}; vkCmdPushConstants(cmd, pRes.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc); }
    vkCmdDispatch(cmd, (M * C + 255) / 256, 1, 1); barrier();

    dispGemm(ds7, M, 192, 64);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pNorm.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pNorm.pl, 0, 1, &ds8, 0, nullptr);
    { uint32_t pc[3] = {M, C, 0}; vkCmdPushConstants(cmd, pNorm.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
    vkCmdDispatch(cmd, M * 3 * (C / 32), 1, 1); barrier();

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pAttn.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pAttn.pl, 0, 1, &ds9, 0, nullptr);
    { uint32_t pc[3] = {windows, C, 0}; vkCmdPushConstants(cmd, pAttn.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc); }
    vkCmdDispatch(cmd, windows * (C / 32), 1, 1); barrier();

    dispGemm(ds10, M, 64, 64);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pRes.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pRes.pl, 0, 1, &ds11, 0, nullptr);
    { uint32_t pc[4] = {M, C, 0, 1}; vkCmdPushConstants(cmd, pRes.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc); }
    vkCmdDispatch(cmd, (M * C + 255) / 256, 1, 1);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    vkQueueSubmit(ctx.queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(ctx.queue);

    // CPU Scalar Reference for full C64 Swin block
    std::vector<float> cpuX(M * C);
    for (size_t i = 0; i < cpuX.size(); ++i) cpuX[i] = Fp8ToFloat(xFp8[i]);

    auto cpuGemm = [&](const std::vector<float>& A, uint32_t m, uint32_t k, const std::vector<uint8_t>& B_kn, uint32_t n) {
        std::vector<float> out(size_t(m) * n, 0.0f);
        for (uint32_t r = 0; r < m; ++r)
            for (uint32_t c = 0; c < n; ++c) {
                float s = 0.0f;
                for (uint32_t j = 0; j < k; ++j) s += A[r * k + j] * Fp8ToFloat(B_kn[j * n + c]);
                out[r * n + c] = s;
            }
        return out;
    };

    auto h1 = cpuGemm(cpuX, M, 64, wExp, 256);
    for (float& v : h1) {
        float gg = std::fmin(std::fmax(v, -4.0f), 4.0f);
        float poly = gg * (std::fabs(gg) * (-0.055908203125f) + 0.447265625f) + 0.89453125f;
        v = Fp8ToFloat(vkfp8::VkWeights::FloatToFp8E4M3(v * poly));
    }
    auto h2 = cpuGemm(h1, M, 256, wCon, 64);
    for (float& v : h2) v = Fp8ToFloat(vkfp8::VkWeights::FloatToFp8E4M3(HrtzCpu(v)));
    auto h3 = cpuGemm(h2, M, 64, wProj, 64);
    std::vector<float> feat(M * C);
    for (size_t i = 0; i < feat.size(); ++i)
        feat[i] = Fp8ToFloat(vkfp8::VkWeights::FloatToFp8E4M3(HrtzCpu(h3[i] + cpuX[i] * ffnScale[i % C])));

    auto qkv = cpuGemm(feat, M, 64, wQkv, 192);
    for (uint32_t t = 0; t < M; ++t) {
        for (uint32_t part = 0; part < 3; ++part) {
            for (uint32_t h = 0; h < C / 32; ++h) {
                float ss = 0.0f;
                for (uint32_t d = 0; d < 32; ++d) {
                    float v = qkv[(t * 3 + part) * C + h * 32 + d];
                    ss += v * v;
                }
                float inv = part < 2 ? (1.0f / std::sqrt(std::fmax(ss, 6.198883056640625e-5f))) * (part == 0 ? qScale[h] : 1.0f) : 1.0f;
                for (uint32_t d = 0; d < 32; ++d) {
                    size_t idx = (t * 3 + part) * C + h * 32 + d;
                    qkv[idx] = Fp8ToFloat(vkfp8::VkWeights::FloatToFp8E4M3(qkv[idx] * inv));
                }
            }
        }
    }
    std::vector<float> av(M * C, 0.0f);
    for (uint32_t w = 0; w < windows; ++w) {
        for (uint32_t h = 0; h < C / 32; ++h) {
            for (uint32_t q = 0; q < 64; ++q) {
                float ex[64], sum = 0.0f;
                for (uint32_t k = 0; k < 64; ++k) {
                    float dot = 0.0f;
                    for (uint32_t d = 0; d < 32; ++d)
                        dot += qkv[((w * 64 + q) * 3 + 0) * C + h * 32 + d] * qkv[((w * 64 + k) * 3 + 1) * C + h * 32 + d];
                    float score = dot + relBias[h * 4096 + q * 64 + k];
                    float affine = std::fmin(std::fmax(score * 0.044921875f + 1.30078125f, 1.03125f), 1.5693359375f);
                    uint32_t ab; std::memcpy(&ab, &affine, 4);
                    uint32_t ah = (ab >> 13) - 0x1c000u;
                    uint16_t hb = uint16_t(((ah << 5) + 0x8000u) & 0xffffu);
                    ex[k] = vkfp8::VkWeights::HalfToFloat(hb);
                    sum += ex[k];
                }
                float inv = 1.0f / sum;
                for (uint32_t d = 0; d < 32; ++d) {
                    float acc = 0.0f;
                    for (uint32_t k = 0; k < 64; ++k) {
                        float pk = Fp8ToFloat(vkfp8::VkWeights::FloatToFp8E4M3(ex[k] * inv));
                        acc += pk * qkv[((w * 64 + k) * 3 + 2) * C + h * 32 + d];
                    }
                    av[(w * 64 + q) * C + h * 32 + d] = Fp8ToFloat(vkfp8::VkWeights::FloatToFp8E4M3(acc));
                }
            }
        }
    }
    auto ap = cpuGemm(av, M, 64, wAttnProj, 64);
    std::vector<float> cpuOut(M * C);
    for (size_t i = 0; i < cpuOut.size(); ++i)
        cpuOut[i] = Fp8ToFloat(vkfp8::VkWeights::FloatToFp8E4M3(HrtzCpu(ap[i] + feat[i] * attnScale[i % C])));

    const uint8_t* gpuOut = static_cast<const uint8_t*>(bOut.mapped);
    double sse = 0.0, maxErr = 0.0;
    size_t exact = 0;
    for (size_t i = 0; i < cpuOut.size(); ++i) {
        float g = Fp8ToFloat(gpuOut[i]);
        double e = std::fabs(double(g) - double(cpuOut[i]));
        sse += e * e;
        if (e > maxErr) maxErr = e;
        if (gpuOut[i] == vkfp8::VkWeights::FloatToFp8E4M3(cpuOut[i])) ++exact;
    }
    double rmse = std::sqrt(sse / cpuOut.size());
    std::printf("Block5 C64 Swin Parity (%u tokens): exact_fp8=%.2f%% | RMSE=%.6g | max_err=%.6g\n",
                M, 100.0 * exact / cpuOut.size(), rmse, maxErr);
    return 0;
}
