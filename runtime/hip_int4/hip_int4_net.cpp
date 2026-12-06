#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace hip {
using hipError_t = int;
using hipModule_t = void*;
using hipFunction_t = void*;
using hipStream_t = void*;

static HMODULE g_dll = nullptr;
static hipError_t (*pInit)(unsigned int) = nullptr;
static hipError_t (*pSetDevice)(int) = nullptr;
static hipError_t (*pMalloc)(void**, size_t) = nullptr;
static hipError_t (*pFree)(void*) = nullptr;
static hipError_t (*pMemcpy)(void*, const void*, size_t, int) = nullptr;
static hipError_t (*pMemset)(void*, int, size_t) = nullptr;
static hipError_t (*pSync)() = nullptr;
static hipError_t (*pStreamCreate)(hipStream_t*, unsigned int) = nullptr;
static hipError_t (*pStreamDestroy)(hipStream_t) = nullptr;
static hipError_t (*pStreamSync)(hipStream_t) = nullptr;
static hipError_t (*pModuleLoad)(hipModule_t*, const char*) = nullptr;
static hipError_t (*pModuleUnload)(hipModule_t) = nullptr;
static hipError_t (*pModuleGetFn)(hipFunction_t*, hipModule_t, const char*) = nullptr;
static hipError_t (*pLaunch)(hipFunction_t, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, hipStream_t, void**, void**) = nullptr;

static bool Load() {
    if (g_dll) return true;
    SetDllDirectoryW(L"C:\\Program Files\\AMD\\ROCm\\7.1\\bin");
    g_dll = LoadLibraryW(L"amdhip64_7.dll");
    if (!g_dll) g_dll = LoadLibraryW(L"amdhip64_6.dll");
    if (!g_dll) return false;
    auto gp = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(g_dll, name));
        return fn != nullptr;
    };
    return gp(pInit, "hipInit") && gp(pSetDevice, "hipSetDevice") &&
           gp(pMalloc, "hipMalloc") && gp(pFree, "hipFree") &&
           gp(pMemcpy, "hipMemcpy") && gp(pMemset, "hipMemset") &&
           gp(pSync, "hipDeviceSynchronize") &&
           gp(pStreamCreate, "hipStreamCreateWithFlags") && gp(pStreamDestroy, "hipStreamDestroy") &&
           gp(pStreamSync, "hipStreamSynchronize") &&
           gp(pModuleLoad, "hipModuleLoad") &&
           gp(pModuleUnload, "hipModuleUnload") && gp(pModuleGetFn, "hipModuleGetFunction") &&
           gp(pLaunch, "hipModuleLaunchKernel");
}
} // namespace hip

namespace {

static float HalfToFloat(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1fu;
    uint32_t m = h & 0x03ffu;
    if (e == 0) {
        if (m == 0) { float f; std::memcpy(&f, &s, 4); return f; }
        float f = std::ldexp((float)m, -24);
        return s ? -f : f;
    }
    if (e == 31) {
        uint32_t u = s | 0x7f800000u | (m << 13);
        float f; std::memcpy(&f, &u, 4); return f;
    }
    uint32_t u = s | ((e + 112u) << 23) | (m << 13);
    float f; std::memcpy(&f, &u, 4); return f;
}

static bool ReadAsset(const std::wstring& dir, const std::string& stem, std::vector<float>& out) {
    auto tryRead = [&](const std::wstring& path, bool isF16) -> bool {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) return false;
        size_t sz = (size_t)f.tellg();
        f.seekg(0);
        if (isF16) {
            std::vector<uint16_t> raw(sz / 2);
            f.read((char*)raw.data(), sz);
            out.resize(raw.size());
            for (size_t i = 0; i < raw.size(); ++i) out[i] = HalfToFloat(raw[i]);
        } else {
            out.resize(sz / 4);
            f.read((char*)out.data(), sz);
        }
        return true;
    };
    std::wstring wstem(stem.begin(), stem.end());
    if (tryRead(dir + L"\\" + wstem + L".f32", false) || tryRead(dir + L"\\" + wstem + L".f16", true))
        return true;
    std::fprintf(stderr, "ReadAsset missing: %s\n", stem.c_str());
    return false;
}

// Quantize W[outN, inK] with group_size = 32 along K
// scaleB_g32 layout: [inK/32, outN] float
// packed layout: [outN/16, inK/16, 32] int32
static void QuantizePackB_g32(const float* src, uint32_t outN, uint32_t inK,
                              const float* smoothInv, float clipRatio,
                              std::vector<int32_t>& packed, std::vector<float>& scaleB) {
    uint32_t nGroups = inK / 32u;
    scaleB.resize(size_t(nGroups) * outN);
    std::vector<int8_t> q(size_t(inK) * outN);
    for (uint32_t g = 0; g < nGroups; ++g) {
        for (uint32_t n = 0; n < outN; ++n) {
            const float* row = src + size_t(n) * inK + size_t(g) * 32u;
            float mx = 1e-8f;
            for (uint32_t k = 0; k < 32u; ++k) {
                float w = smoothInv ? (row[k] / smoothInv[g * 32u + k]) : row[k];
                mx = std::max(mx, std::fabs(w));
            }
            float effMax = std::max(mx * clipRatio, 1e-8f);
            float sc = effMax / 7.0f;
            float inv = 7.0f / effMax;
            scaleB[size_t(g) * outN + n] = sc;
            for (uint32_t k = 0; k < 32u; ++k) {
                float w = smoothInv ? (row[k] / smoothInv[g * 32u + k]) : row[k];
                int v = (int)std::lrintf(std::clamp(w * inv, -7.0f, 7.0f));
                q[size_t(g * 32u + k) * outN + n] = (int8_t)v;
            }
        }
    }
    uint32_t n16c = outN / 16u, k16c = inK / 16u;
    packed.assign(size_t(n16c) * k16c * 32u, 0);
    for (uint32_t n16 = 0; n16 < n16c; ++n16) {
        for (uint32_t k16 = 0; k16 < k16c; ++k16) {
            for (uint32_t lane = 0; lane < 32u; ++lane) {
                uint32_t col = n16 * 16u + (lane & 15u);
                uint32_t kBase = k16 * 16u + (lane >> 4) * 8u;
                uint32_t word = 0u;
                for (uint32_t b = 0; b < 8u; ++b) {
                    int8_t val = q[size_t(kBase + b) * outN + col];
                    word |= ((uint32_t)(val & 0xF)) << (4u * b);
                }
                packed[(size_t(n16) * k16c + k16) * 32u + lane] = (int32_t)word;
            }
        }
    }
}

struct DevBuf {
    void* ptr = nullptr;
    size_t bytes = 0;
};

struct LayerEntry {
    std::string name;
    uint32_t outN = 0, inK = 0;
    bool isScaleOnly = false;
    void* devPacked = nullptr;
    void* devScale = nullptr;
    void* devSmoothInv = nullptr;
    void* devOrigF32 = nullptr;
    std::vector<float> origFloat; // [outN * inK] or [count]
    std::vector<float> baseScale; // current calibrated scales (before SetParamMult)
    std::vector<float> smoothInv; // [inK]
    float mult = 1.0f;
};

struct QuantLinear {
    DevBuf bPacked;
    DevBuf scaleB_g32;
    DevBuf bOrigF32;
    DevBuf smoothInv;
    uint32_t outN = 0, inK = 0;
    int layerIdx = -1;
    bool calibrated = false;
};

struct BlockW {
    QuantLinear wExp, wCon, wProj, wMix, wQkv, wAttnProj;
    DevBuf ffnScale, attnScale, relBias, qScale, wMat, scale;
    int lFfn = -1, lAttn = -1, lScale = -1;
};

struct NetCtx {
    hip::hipModule_t mod = nullptr;
    hip::hipStream_t stream = nullptr;
    hip::hipFunction_t fnGemm64 = nullptr, fnGemm32 = nullptr, fnGemmF32 = nullptr, fnQuant = nullptr;
    hip::hipFunction_t fnW4A4_64 = nullptr, fnW4A4_128x32 = nullptr, fnW4A4_32 = nullptr, fnQuant4 = nullptr;
    hip::hipFunction_t fnRes = nullptr, fnNorm = nullptr, fnSwin = nullptr;
    hip::hipFunction_t fnVit = nullptr, fnVitGatherGrid = nullptr, fnPrefix = nullptr, fnSpatial = nullptr, fnCopyActF32 = nullptr;
    hip::hipFunction_t fnAbsMax = nullptr, fnMseSum = nullptr;
    bool useFp32Ref = false;
    bool useW4A4 = true;
    bool calibActive = false;

    std::unordered_map<std::string, BlockW> bw;
    std::vector<DevBuf> owned;
    std::vector<LayerEntry> layers;

    uint32_t W = 0, H = 0;
    std::vector<float> baseWMat;
    float ctl[5] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    DevBuf dInRgba, dOutRgb;
    DevBuf dPing, dPong, dFeat, dF32, dQkvU32, dScaleA, dAv, dZero, dSkip0;
    DevBuf dSkips[5];
    DevBuf dCalibOrigW, dCalibRefOut, dCalibCandOut, dCalibActTmp, dCalibAbsMax, dCalibMse;

    DevBuf Alloc(size_t bytes) {
        DevBuf b{};
        if (bytes == 0) bytes = 64;
        if (hip::pMalloc(&b.ptr, bytes) == 0) {
            b.bytes = bytes;
            owned.push_back(b);
        }
        return b;
    }

    DevBuf Upload(const void* data, size_t bytes) {
        DevBuf b = Alloc(bytes);
        if (b.ptr && data) hip::pMemcpy(b.ptr, data, bytes, 1);
        return b;
    }

    int AddScaleLayer(const std::string& name, DevBuf b, const float* hostData, uint32_t count) {
        LayerEntry le;
        le.name = name;
        le.outN = count;
        le.inK = 1;
        le.isScaleOnly = true;
        le.devScale = b.ptr;
        le.origFloat.assign(hostData, hostData + count);
        le.baseScale = le.origFloat;
        layers.push_back(std::move(le));
        return (int)layers.size() - 1;
    }

    QuantLinear UploadQuantB(const std::string& name, const float* src, uint32_t outN, uint32_t inK) {
        std::vector<int32_t> pk;
        std::vector<float> sb;
        QuantizePackB_g32(src, outN, inK, nullptr, 1.0f, pk, sb);
        QuantLinear ql;
        ql.outN = outN;
        ql.inK = inK;
        ql.bPacked = Upload(pk.data(), pk.size() * 4);
        ql.scaleB_g32 = Upload(sb.data(), sb.size() * 4);
        if (std::getenv("INT4_REF_FP32"))
            ql.bOrigF32 = Upload(src, size_t(outN) * inK * 4);
        std::vector<float> ones(inK, 1.0f);
        ql.smoothInv = Upload(ones.data(), inK * 4);
        LayerEntry le;
        le.name = name;
        le.outN = outN;
        le.inK = inK;
        le.isScaleOnly = false;
        le.devPacked = ql.bPacked.ptr;
        le.devScale = ql.scaleB_g32.ptr;
        le.devSmoothInv = ql.smoothInv.ptr;
        le.devOrigF32 = ql.bOrigF32.ptr;
        le.origFloat.assign(src, src + size_t(outN) * inK);
        le.baseScale = std::move(sb);
        le.smoothInv = std::move(ones);
        layers.push_back(std::move(le));
        ql.layerIdx = (int)layers.size() - 1;
        return ql;
    }

    void FreeCalib() {
        for (auto* b : {&dCalibOrigW, &dCalibRefOut, &dCalibCandOut, &dCalibActTmp, &dCalibAbsMax, &dCalibMse}) {
            if (b->ptr) { hip::pFree(b->ptr); b->ptr = nullptr; b->bytes = 0; }
        }
    }

    bool AllocCalib() {
        FreeCalib();
        auto mk = [&](size_t bytes, DevBuf& b) {
            if (hip::pMalloc(&b.ptr, bytes) != 0) return false;
            b.bytes = bytes;
            return true;
        };
        if (!mk(size_t(4096) * 1024 * 4, dCalibOrigW) ||
            !mk(size_t(2048) * 4096 * 4, dCalibRefOut) ||
            !mk(size_t(2048) * 4096 * 4, dCalibCandOut) ||
            !mk(size_t(2048) * 4096 * 4, dCalibActTmp) ||
            !mk(4096 * 4, dCalibAbsMax) ||
            !mk(32768 * 4, dCalibMse)) {
            FreeCalib();
            return false;
        }
        return true;
    }

    void FreeAct() {
        for (auto* b : {&dInRgba, &dOutRgb, &dPing, &dPong, &dFeat, &dF32, &dQkvU32, &dScaleA, &dAv, &dZero, &dSkip0}) {
            if (b->ptr) { hip::pFree(b->ptr); b->ptr = nullptr; b->bytes = 0; }
        }
        for (int i = 0; i < 5; ++i) {
            if (dSkips[i].ptr) { hip::pFree(dSkips[i].ptr); dSkips[i].ptr = nullptr; dSkips[i].bytes = 0; }
        }
        W = 0; H = 0;
    }

    ~NetCtx() {
        FreeCalib();
        FreeAct();
        for (auto& b : owned) if (b.ptr) hip::pFree(b.ptr);
        owned.clear();
        if (stream) hip::pStreamDestroy(stream);
        if (mod) hip::pModuleUnload(mod);
    }
};

static void LaunchGemm(NetCtx* c, void* aIn, const QuantLinear& b, void* outF32,
                       void* scaleA, uint32_t M, uint32_t N, uint32_t K) {
    if (c->useFp32Ref) {
        void* args[] = {&aIn, (void*)&b.bOrigF32.ptr, &outF32, &M, &N, &K};
        uint32_t gx = (N + 15u) / 16u;
        uint32_t tilesY = (M + 15u) / 16u;
        uint32_t gy = std::min(tilesY, 32768u);
        uint32_t gz = (tilesY + 32767u) / 32768u;
        hip::pLaunch(c->fnGemmF32, gx, gy, gz, 256, 1, 1, 0, c->stream, args, nullptr);
        return;
    }
    void* args[] = {&aIn, (void*)&b.bPacked.ptr, &outF32, &scaleA, (void*)&b.scaleB_g32.ptr, &M, &N, &K};
    if (c->useW4A4) {
        if (N == 32u && M >= 32u) {
            uint32_t tilesY = (M + 127u) / 128u;
            uint32_t gy = std::min(tilesY, 32768u);
            uint32_t gz = (tilesY + 32767u) / 32768u;
            hip::pLaunch(c->fnW4A4_128x32, 1, gy, gz, 128, 1, 1, 0, c->stream, args, nullptr);
        } else if (N % 64u != 0u) {
            uint32_t gx = (N + 31u) / 32u;
            uint32_t tilesY = (M + 31u) / 32u;
            uint32_t gy = std::min(tilesY, 32768u);
            uint32_t gz = (tilesY + 32767u) / 32768u;
            hip::pLaunch(c->fnW4A4_32, gx, gy, gz, 64, 1, 1, 0, c->stream, args, nullptr);
        } else {
            uint32_t gx = (N + 63u) / 64u;
            uint32_t tilesY = (M + 63u) / 64u;
            uint32_t gy = std::min(tilesY, 32768u);
            uint32_t gz = (tilesY + 32767u) / 32768u;
            hip::pLaunch(c->fnW4A4_64, gx, gy, gz, 128, 1, 1, 0, c->stream, args, nullptr);
        }
        return;
    }
    if (N % 64u != 0u) {
        uint32_t gx = (N + 31u) / 32u;
        uint32_t tilesY = (M + 31u) / 32u;
        uint32_t gy = std::min(tilesY, 32768u);
        uint32_t gz = (tilesY + 32767u) / 32768u;
        hip::pLaunch(c->fnGemm32, gx, gy, gz, 64, 1, 1, 0, c->stream, args, nullptr);
    } else {
        uint32_t gx = (N + 63u) / 64u;
        uint32_t tilesY = (M + 63u) / 64u;
        uint32_t gy = std::min(tilesY, 32768u);
        uint32_t gz = (tilesY + 32767u) / 32768u;
        hip::pLaunch(c->fnGemm64, gx, gy, gz, 128, 1, 1, 0, c->stream, args, nullptr);
    }
}

static void LaunchQuant(NetCtx* c, void* inF32, void* outU32, void* scA, void* smoothInv, uint32_t M, uint32_t K, uint32_t mode) {
    if (c->useFp32Ref) {
        uint32_t total = M * K;
        void* args[] = {&inF32, &outU32, &total, &mode};
        hip::pLaunch(c->fnCopyActF32, (total + 255u) / 256u, 1, 1, 256, 1, 1, 0, c->stream, args, nullptr);
        return;
    }
    void* args[] = {&inF32, &outU32, &scA, &smoothInv, &M, &K, &mode};
    size_t totalG = size_t(M) * (K / 32u);
    size_t blocks = (totalG + 7u) / 8u;
    uint32_t gx = (uint32_t)std::min(blocks, size_t(65535u));
    uint32_t gy = (uint32_t)((blocks + 65534u) / 65535u);
    hip::pLaunch(c->useW4A4 ? c->fnQuant4 : c->fnQuant, gx, gy, 1, 256, 1, 1, 0, c->stream, args, nullptr);
}

static void CalibrateLayerOnGPU(NetCtx* c, void* inF32, QuantLinear& ql, uint32_t M, uint32_t N, uint32_t K, uint32_t mode) {
    auto& le = c->layers[ql.layerIdx];
    uint32_t Ms = std::min(M, 2048u);
    hip::pStreamSync(c->stream);
    // 1. Collect activation absmax[K] on GPU
    hip::pMemset(c->dCalibAbsMax.ptr, 0, K * 4);
    {
        size_t tot = size_t(Ms) * K;
        void* args[] = {&inF32, &c->dCalibAbsMax.ptr, &Ms, &K, &mode};
        hip::pLaunch(c->fnAbsMax, (uint32_t)((tot + 255) / 256), 1, 1, 256, 1, 1, 0, c->stream, args, nullptr);
    }
    // 2. Compute FP32 reference output on RX 9070 GPU for Ms rows
    {
        uint32_t tot = Ms * K;
        void* cargs[] = {&inF32, &c->dCalibActTmp.ptr, &tot, &mode};
        hip::pLaunch(c->fnCopyActF32, (tot + 255u) / 256u, 1, 1, 256, 1, 1, 0, c->stream, cargs, nullptr);
        hip::pMemcpy(c->dCalibOrigW.ptr, le.origFloat.data(), size_t(N) * K * 4, 1);
        void* gargs[] = {&c->dCalibActTmp.ptr, &c->dCalibOrigW.ptr, &c->dCalibRefOut.ptr, &Ms, &N, &K};
        hip::pLaunch(c->fnGemmF32, (N + 15u) / 16u, (Ms + 15u) / 16u, 1, 256, 1, 1, 0, c->stream, gargs, nullptr);
    }
    hip::pStreamSync(c->stream);
    std::vector<float> actMax(K), wColMax(K, 1e-6f);
    hip::pMemcpy(actMax.data(), c->dCalibAbsMax.ptr, K * 4, 2);
    for (uint32_t n = 0; n < N; ++n) {
        const float* row = le.origFloat.data() + size_t(n) * K;
        for (uint32_t k = 0; k < K; ++k) wColMax[k] = std::max(wColMax[k], std::fabs(row[k]));
    }

    const float alphas[] = {0.0f, 0.35f, 0.50f, 0.70f};
    const float clips[]  = {1.00f, 0.90f, 0.80f};
    double bestMse = 1e30;
    std::vector<int32_t> bestPk;
    std::vector<float> bestSb, bestSmooth(K, 1.0f);
    uint32_t outElems = Ms * N;
    uint32_t mseWgs = (outElems + 255u) / 256u;
    std::vector<float> partialMse(mseWgs);

    for (float a : alphas) {
        std::vector<float> smInv(K, 1.0f);
        if (a > 0.0f) {
            for (uint32_t k = 0; k < K; ++k) {
                float s = std::pow(std::max(actMax[k], 1e-5f), a) / std::pow(std::max(wColMax[k], 1e-5f), 1.0f - a);
                s = std::clamp(s, 0.05f, 20.0f);
                smInv[k] = 1.0f / s;
            }
        }
        hip::pMemcpy(ql.smoothInv.ptr, smInv.data(), K * 4, 1);
        for (float cl : clips) {
            std::vector<int32_t> pk;
            std::vector<float> sb;
            QuantizePackB_g32(le.origFloat.data(), N, K, smInv.data(), cl, pk, sb);
            hip::pMemcpy(ql.bPacked.ptr, pk.data(), pk.size() * 4, 1);
            hip::pMemcpy(ql.scaleB_g32.ptr, sb.data(), sb.size() * 4, 1);

            LaunchQuant(c, inF32, c->dQkvU32.ptr, c->dScaleA.ptr, ql.smoothInv.ptr, Ms, K, mode);
            LaunchGemm(c, c->dQkvU32.ptr, ql, c->dCalibCandOut.ptr, c->dScaleA.ptr, Ms, N, K);

            void* margs[] = {&c->dCalibRefOut.ptr, &c->dCalibCandOut.ptr, &c->dCalibMse.ptr, &outElems};
            hip::pLaunch(c->fnMseSum, mseWgs, 1, 1, 256, 1, 1, 0, c->stream, margs, nullptr);
            hip::pStreamSync(c->stream);
            hip::pMemcpy(partialMse.data(), c->dCalibMse.ptr, mseWgs * 4, 2);
            double mse = 0.0;
            for (float v : partialMse) mse += v;
            if (!std::isnan(mse) && (bestPk.empty() || mse < bestMse)) {
                bestMse = mse;
                bestPk = std::move(pk);
                bestSb = std::move(sb);
                bestSmooth = std::move(smInv);
            }
        }
    }
    if (!bestPk.empty()) {
        hip::pMemcpy(ql.bPacked.ptr, bestPk.data(), bestPk.size() * 4, 1);
        hip::pMemcpy(ql.scaleB_g32.ptr, bestSb.data(), bestSb.size() * 4, 1);
        hip::pMemcpy(ql.smoothInv.ptr, bestSmooth.data(), K * 4, 1);
        le.baseScale = std::move(bestSb);
        le.smoothInv = std::move(bestSmooth);
    }
    le.mult = 1.0f;
    ql.calibrated = true;
}

static void LaunchLinear(NetCtx* c, void* inF32, QuantLinear& ql, void* outF32, uint32_t M, uint32_t N, uint32_t K, uint32_t mode) {
    if (c->calibActive && !ql.calibrated && ql.layerIdx >= 0) {
        CalibrateLayerOnGPU(c, inF32, ql, M, N, K, mode);
    }
    LaunchQuant(c, inF32, c->dQkvU32.ptr, c->dScaleA.ptr, ql.smoothInv.ptr, M, K, mode);
    LaunchGemm(c, c->dQkvU32.ptr, ql, outF32, c->dScaleA.ptr, M, N, K);
}

static void LaunchRes(NetCtx* c, void* acc, void* res, void* sc, void* out, uint32_t M, uint32_t C) {
    void* args[] = {&acc, &res, &sc, &out, &M, &C};
    size_t total4 = (size_t(M) * C) >> 2;
    hip::pLaunch(c->fnRes, (uint32_t)((total4 + 255) / 256), 1, 1, 256, 1, 1, 0, c->stream, args, nullptr);
}

static void DumpStage(const char* name, void* devPtr, size_t floats) {
    const char* dir = std::getenv("INT4_DUMP_DIR");
    if (!dir || !*dir) return;
    hip::pSync();
    std::vector<float> buf(floats);
    hip::pMemcpy(buf.data(), devPtr, floats * 4, 2);
    std::string path = std::string(dir) + "\\" + name + ".f32";
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(buf.data()), floats * 4);
}

static void LaunchSpatial(NetCtx* c, uint32_t mode, void* a, void* b, void* s, void* out8,
                          void* rgba, void* rgb, uint32_t w, uint32_t h,
                          uint32_t ww, uint32_t hh, uint32_t sx, uint32_t sy, uint32_t C, uint32_t scOff = 0) {
    void* args[] = {&a, &b, &s, &out8, &rgba, &rgb, &mode, &w, &h, &ww, &hh, &sx, &sy, &C, &scOff};
    size_t n = mode == 0 ? (size_t(ww) * hh * C) >> 2 : mode == 5 ? size_t(w) * h : (size_t(w) * h * C) >> 2;
    hip::pLaunch(c->fnSpatial, (uint32_t)((n + 255) / 256), 1, 1, 256, 1, 1, 0, c->stream, args, nullptr);
}

static void RunSwin(NetCtx* c, const std::string& stem, void* inRas, void* outRas,
                    uint32_t w, uint32_t h, uint32_t C, uint32_t shift, bool isC32,
                    uint32_t readYOff = 0, uint32_t hIn = 0, uint32_t syIn = 0, uint32_t yOutOff = 0) {
    auto& b = c->bw.at(stem);
    uint32_t sx = (shift & 1) ? 4 : 0, sy = (shift & 2) ? 4 : 0;
    uint32_t ww = (w + sx + 7) & ~7u, hh = ((hIn ? hIn : h) + (hIn ? syIn : sy) + 7) & ~7u;
    if (!hIn) hh = (h + sy + 7) & ~7u;
    else { ww = (w + sx + 7) & ~7u; hh = (h + 2 * sy + 7) & ~7u; }
    uint32_t M = ww * hh, wins = M / 64;
    void* cur = c->dPing.ptr;
    LaunchSpatial(c, 0, inRas, c->dZero.ptr, c->dZero.ptr, cur, c->dZero.ptr, c->dZero.ptr, w, hIn ? hIn : h, ww, hh, sx, hIn ? syIn : sy, C, readYOff);

    LaunchLinear(c, cur, b.wExp, c->dF32.ptr, M, 4 * C, C, 1);
    LaunchLinear(c, c->dF32.ptr, b.wCon, c->dF32.ptr, M, C, 4 * C, 0);
    if (isC32) {
        LaunchRes(c, c->dF32.ptr, cur, b.ffnScale.ptr, c->dFeat.ptr, M, C);
    } else {
        LaunchLinear(c, c->dF32.ptr, b.wProj, c->dF32.ptr, M, C, C, 1);
        LaunchRes(c, c->dF32.ptr, cur, b.ffnScale.ptr, c->dFeat.ptr, M, C);
    }

    LaunchLinear(c, c->dFeat.ptr, b.wQkv, c->dF32.ptr, M, 3 * C, C, 1);
    {
        void* args[] = {&c->dF32.ptr, (void*)&b.qScale.ptr, &M, &C};
        hip::pLaunch(c->fnNorm, M * (C / 32), 1, 1, 64, 1, 1, 0, c->stream, args, nullptr);
    }
    {
        void* args[] = {&c->dF32.ptr, (void*)&b.relBias.ptr, &c->dAv.ptr, &wins, &C};
        hip::pLaunch(c->fnSwin, wins * (C / 32), 1, 1, 128, 1, 1, 0, c->stream, args, nullptr);
    }
    LaunchLinear(c, c->dAv.ptr, b.wAttnProj, c->dF32.ptr, M, C, C, 1);
    LaunchRes(c, c->dF32.ptr, c->dFeat.ptr, b.attnScale.ptr, c->dPong.ptr, M, C);
    LaunchSpatial(c, 1, c->dPong.ptr, c->dZero.ptr, c->dZero.ptr, outRas, c->dZero.ptr, c->dZero.ptr, w, h, ww, hh, sx, sy, C, yOutOff);
}

static void RunC512Block(NetCtx* c, const std::string& stem, void* ioRas, uint32_t w, uint32_t h, uint32_t shift) {
    auto& b = c->bw.at(stem);
    uint32_t sx = (shift & 1) ? 4 : 0, sy = (shift & 2) ? 4 : 0;
    uint32_t ww = (w + sx + 7) & ~7u, hh = (h + sy + 7) & ~7u;
    uint32_t M = ww * hh, wins = M / 64, C = 512;
    LaunchSpatial(c, 0, ioRas, c->dZero.ptr, c->dZero.ptr, c->dPing.ptr, c->dZero.ptr, c->dZero.ptr, w, h, ww, hh, sx, sy, C);

    LaunchLinear(c, c->dPing.ptr, b.wMix, c->dF32.ptr, M, 512, 512, 1);
    LaunchLinear(c, c->dF32.ptr, b.wExp, c->dF32.ptr, M, 2048, 512, 1);
    LaunchLinear(c, c->dF32.ptr, b.wCon, c->dF32.ptr, M, 512, 2048, 0);
    LaunchLinear(c, c->dF32.ptr, b.wProj, c->dF32.ptr, M, 512, 512, 1);
    LaunchRes(c, c->dF32.ptr, c->dPing.ptr, b.ffnScale.ptr, c->dFeat.ptr, M, 512);

    LaunchLinear(c, c->dFeat.ptr, b.wQkv, c->dF32.ptr, M, 1536, 512, 1);
    {
        void* args[] = {&c->dF32.ptr, (void*)&b.qScale.ptr, &M, &C};
        hip::pLaunch(c->fnNorm, M * 16, 1, 1, 64, 1, 1, 0, c->stream, args, nullptr);
    }
    {
        void* args[] = {&c->dF32.ptr, (void*)&b.relBias.ptr, &c->dAv.ptr, &wins, &C};
        hip::pLaunch(c->fnSwin, wins * 16, 1, 1, 128, 1, 1, 0, c->stream, args, nullptr);
    }
    LaunchLinear(c, c->dAv.ptr, b.wAttnProj, c->dF32.ptr, M, 512, 512, 1);
    LaunchRes(c, c->dF32.ptr, c->dFeat.ptr, b.attnScale.ptr, c->dPong.ptr, M, 512);
    LaunchSpatial(c, 1, c->dPong.ptr, c->dZero.ptr, c->dZero.ptr, ioRas, c->dZero.ptr, c->dZero.ptr, w, h, ww, hh, sx, sy, C);
}

static void RunVitBlock(NetCtx* c, const std::string& stem, void* io, uint32_t M) {
    auto& b = c->bw.at(stem);
    uint32_t C = 1024;
    LaunchLinear(c, io, b.wExp, c->dF32.ptr, M, 4096, 1024, 1);
    LaunchLinear(c, c->dF32.ptr, b.wCon, c->dF32.ptr, M, 1024, 4096, 0);
    LaunchRes(c, c->dF32.ptr, io, b.ffnScale.ptr, c->dFeat.ptr, M, 1024);

    LaunchLinear(c, c->dFeat.ptr, b.wQkv, c->dF32.ptr, M, 3072, 1024, 1);
    {
        void* args[] = {&c->dF32.ptr, (void*)&b.qScale.ptr, &M, &C};
        hip::pLaunch(c->fnNorm, M * 32, 1, 1, 64, 1, 1, 0, c->stream, args, nullptr);
    }
    {
        void* args[] = {&c->dF32.ptr, &c->dAv.ptr, &M};
        hip::pLaunch(c->fnVit, 32u * ((M + 31u) / 32u), 1, 1, 128, 1, 1, 0, c->stream, args, nullptr);
    }
    LaunchLinear(c, c->dAv.ptr, b.wAttnProj, c->dF32.ptr, M, 1024, 1024, 1);
    LaunchRes(c, c->dF32.ptr, c->dFeat.ptr, b.attnScale.ptr, io, M, 1024);
}

} // namespace

extern "C" {

__declspec(dllexport) int Int4Net_LoadCalib(void* ptr, const char* path);

__declspec(dllexport) void* Int4Net_Create(const wchar_t* assetsDir, const char* hsacoPath) {
    if (!hip::Load()) { std::fprintf(stderr, "Int4Net: hip::Load failed\n"); return nullptr; }
    hip::pInit(0);
    hip::pSetDevice(0);

    auto* c = new NetCtx();
    hip::pStreamCreate(&c->stream, 1u);
    c->useFp32Ref = (std::getenv("INT4_REF_FP32") != nullptr);
    c->useW4A4 = (std::getenv("INT4_W4A8") == nullptr) && !c->useFp32Ref;
    int mr = hip::pModuleLoad(&c->mod, hsacoPath);
    if (mr != 0) { std::fprintf(stderr, "Int4Net: hipModuleLoad failed (%d)\n", mr); delete c; return nullptr; }
    auto getFn = [&](hip::hipFunction_t& fn, const char* n) {
        int r = hip::pModuleGetFn(&fn, c->mod, n);
        if (r != 0) std::fprintf(stderr, "Int4Net: missing fn %s (%d)\n", n, r);
        return r == 0;
    };
    if (!getFn(c->fnGemm64, "gemm_int4_g32_64x64") || !getFn(c->fnGemm32, "gemm_int4_g32_32x32") ||
        !getFn(c->fnW4A4_64, "gemm_int4_w4a4_g32_64x64") || !getFn(c->fnW4A4_128x32, "gemm_int4_w4a4_g32_128x32") ||
        !getFn(c->fnW4A4_32, "gemm_int4_w4a4_g32_32x32") || !getFn(c->fnQuant4, "quantize_g32_int4") ||
        !getFn(c->fnGemmF32, "gemm_f32_ref") || !getFn(c->fnCopyActF32, "copy_act_f32") ||
        !getFn(c->fnQuant, "quantize_g32_int8") || !getFn(c->fnRes, "res_add_f32") ||
        !getFn(c->fnNorm, "qkv_rmsnorm_f32") || !getFn(c->fnSwin, "swin_attn_8x8_wmma") ||
        !getFn(c->fnVit, "vit_attn_f32") || !getFn(c->fnVitGatherGrid, "vit_gather_grid_f32") ||
        !getFn(c->fnAbsMax, "collect_act_absmax_f32") || !getFn(c->fnMseSum, "mse_sum_f32") ||
        !getFn(c->fnPrefix, "prefix_embed_f32") || !getFn(c->fnSpatial, "spatial_ops_f32")) {
        delete c;
        return nullptr;
    }

    std::wstring dir(assetsDir);
    std::vector<float> v;

    auto loadC32 = [&](const std::string& stem, bool hasPrefix) {
        BlockW b;
        if (!ReadAsset(dir, stem + "-ffn", v)) return false;
        if (hasPrefix) {
            c->baseWMat.assign(v.data(), v.data() + 512);
            b.wMat = c->Upload(v.data(), 512 * 4);
            c->AddScaleLayer("block0.wMat", b.wMat, v.data(), 512);
        }
        b.wExp = c->UploadQuantB(stem + ".wExp", v.data() + 512, 128, 32);
        b.wCon = c->UploadQuantB(stem + ".wCon", v.data() + 512 + 4096, 32, 128);
        b.ffnScale = c->Upload(v.data() + 512 + 8192, 32 * 4);
        b.lFfn = c->AddScaleLayer(stem + ".ffnScale", b.ffnScale, v.data() + 512 + 8192, 32);

        if (!ReadAsset(dir, stem + "-attention", v)) return false;
        b.wQkv = c->UploadQuantB(stem + ".wQkv", v.data(), 96, 32);
        b.wAttnProj = c->UploadQuantB(stem + ".wAttnProj", v.data() + 3072, 32, 32);
        b.relBias = c->Upload(v.data() + 4096, 4096 * 4);
        b.qScale = c->Upload(v.data() + 8192, 4);
        b.attnScale = c->Upload(v.data() + 8193, 32 * 4);
        b.lAttn = c->AddScaleLayer(stem + ".attnScale", b.attnScale, v.data() + 8193, 32);
        c->bw[stem] = b;
        return true;
    };

    auto loadMh = [&](const std::string& stem, uint32_t C) {
        BlockW b;
        uint32_t CC = C * C;
        if (!ReadAsset(dir, stem + "-ffn", v)) return false;
        b.wExp = c->UploadQuantB(stem + ".wExp", v.data(), 4 * C, C);
        b.wCon = c->UploadQuantB(stem + ".wCon", v.data() + 4 * CC, C, 4 * C);
        b.wProj = c->UploadQuantB(stem + ".wProj", v.data() + 8 * CC, C, C);
        b.ffnScale = c->Upload(v.data() + 9 * CC, C * 4);
        b.lFfn = c->AddScaleLayer(stem + ".ffnScale", b.ffnScale, v.data() + 9 * CC, C);

        if (!ReadAsset(dir, stem + "-attention", v)) return false;
        b.wQkv = c->UploadQuantB(stem + ".wQkv", v.data(), 3 * C, C);
        b.wAttnProj = c->UploadQuantB(stem + ".wAttnProj", v.data() + 3 * CC, C, C);
        size_t tail = 4 * CC;
        b.relBias = c->Upload(v.data() + tail, (C / 32) * 4096 * 4);
        b.qScale = c->Upload(v.data() + tail + (C / 32) * 4096, (C / 32) * 4);
        b.attnScale = c->Upload(v.data() + tail + (C / 32) * 4096 + (C / 32), C * 4);
        b.lAttn = c->AddScaleLayer(stem + ".attnScale", b.attnScale, v.data() + tail + (C / 32) * 4096 + (C / 32), C);
        c->bw[stem] = b;
        return true;
    };

    auto loadC512 = [&](const std::string& stem) {
        BlockW b;
        if (!ReadAsset(dir, stem + "-ffwd", v)) return false;
        b.wMix = c->UploadQuantB(stem + ".wMix", v.data(), 512, 512);
        std::vector<float> expBD(512 * 2048, 0.0f), conBD(2048 * 512, 0.0f);
        for (int g = 0; g < 8; ++g) {
            const float* se = v.data() + 262144 + size_t(g) * 16384;
            for (int r = 0; r < 256; ++r)
                std::memcpy(&expBD[(g * 256 + r) * 512 + g * 64], &se[r * 64], 64 * 4);
            const float* sc = v.data() + 393216 + size_t(g) * 16384;
            for (int r = 0; r < 64; ++r)
                std::memcpy(&conBD[(g * 64 + r) * 2048 + g * 256], &sc[r * 256], 256 * 4);
        }
        b.wExp = c->UploadQuantB(stem + ".wExp", expBD.data(), 2048, 512);
        b.wCon = c->UploadQuantB(stem + ".wCon", conBD.data(), 512, 2048);

        if (!ReadAsset(dir, stem + "-ffwd-projection", v)) return false;
        b.wProj = c->UploadQuantB(stem + ".wProj", v.data(), 512, 512);
        b.ffnScale = c->Upload(v.data() + 262144, 512 * 4);
        b.lFfn = c->AddScaleLayer(stem + ".ffnScale", b.ffnScale, v.data() + 262144, 512);

        if (!ReadAsset(dir, stem + "-attention", v)) return false;
        const uint32_t C = 512, CC = C * C;
        b.wQkv = c->UploadQuantB(stem + ".wQkv", v.data(), 3 * C, C);
        b.wAttnProj = c->UploadQuantB(stem + ".wAttnProj", v.data() + 3 * CC, C, C);
        size_t tail = 4 * CC;
        b.relBias = c->Upload(v.data() + tail, 16 * 4096 * 4);
        b.qScale = c->Upload(v.data() + tail + 16 * 4096, 16 * 4);
        b.attnScale = c->Upload(v.data() + tail + 16 * 4096 + 16, C * 4);
        b.lAttn = c->AddScaleLayer(stem + ".attnScale", b.attnScale, v.data() + tail + 16 * 4096 + 16, C);
        c->bw[stem] = b;
        return true;
    };

    auto loadVit = [&](const std::string& stem) {
        BlockW b;
        if (!ReadAsset(dir, stem + "-expand", v)) return false;
        b.wExp = c->UploadQuantB(stem + ".wExp", v.data(), 4096, 1024);

        if (!ReadAsset(dir, stem + "-contract", v)) return false;
        b.wCon = c->UploadQuantB(stem + ".wCon", v.data(), 1024, 4096);
        b.ffnScale = c->Upload(v.data() + 4194304, 1024 * 4);
        b.lFfn = c->AddScaleLayer(stem + ".ffnScale", b.ffnScale, v.data() + 4194304, 1024);

        if (!ReadAsset(dir, stem + "-qkv", v)) return false;
        b.wQkv = c->UploadQuantB(stem + ".wQkv", v.data(), 3072, 1024);
        b.qScale = c->Upload(v.data() + 3145728, 32 * 4);

        if (!ReadAsset(dir, stem + "-projection", v)) return false;
        b.wAttnProj = c->UploadQuantB(stem + ".wAttnProj", v.data(), 1024, 1024);
        b.attnScale = c->Upload(v.data() + 1048576, 1024 * 4);
        b.lAttn = c->AddScaleLayer(stem + ".attnScale", b.attnScale, v.data() + 1048576, 1024);
        c->bw[stem] = b;
        return true;
    };

    auto loadMat = [&](const std::string& key, const std::string& file, uint32_t outC, uint32_t inC, bool hasScale) {
        if (!ReadAsset(dir, file, v)) return false;
        BlockW b;
        b.wExp = c->UploadQuantB(key, v.data(), outC, inC);
        if (hasScale) {
            b.scale = c->Upload(v.data() + size_t(outC) * inC, outC * 4);
            b.lScale = c->AddScaleLayer(key + ".skipScale", b.scale, v.data() + size_t(outC) * inC, outC);
        }
        c->bw[key] = b;
        return true;
    };

    bool ok = loadC32("block0", true);
    for (int i = 1; i <= 4 && ok; ++i) ok = loadC32("block" + std::to_string(i), false);
    for (int i = 5; i <= 8 && ok; ++i) ok = loadMh("block" + std::to_string(i), 64);
    for (int i = 9; i <= 14 && ok; ++i) ok = loadMh("block" + std::to_string(i), 128);
    for (int i = 15; i <= 22 && ok; ++i) ok = loadMh("block" + std::to_string(i), 256);
    for (int i = 23; i <= 30 && ok; ++i) ok = loadC512("block" + std::to_string(i));
    for (int i = 31; i <= 38 && ok; ++i) ok = loadVit("block" + std::to_string(i));
    for (int i = 40; i <= 47 && ok; ++i) ok = loadC512("block" + std::to_string(i));
    for (int i = 48; i <= 55 && ok; ++i) ok = loadMh("block" + std::to_string(i), 256);
    for (int i = 56; i <= 61 && ok; ++i) ok = loadMh("block" + std::to_string(i), 128);
    for (int i = 62; i <= 65 && ok; ++i) ok = loadMh("block" + std::to_string(i), 64);
    for (int i = 66; i <= 69 && ok; ++i) ok = loadC32("block" + std::to_string(i), false);
    ok = ok && loadC32("post70", false);

    ok = ok && loadMat("ds4", "block4-ds", 64, 32, false);
    ok = ok && loadMat("ds8", "block8-ds", 128, 64, false);
    ok = ok && loadMat("ds14", "block14-ds", 256, 128, false);
    ok = ok && loadMat("ds22", "block22-ds", 512, 256, false);
    ok = ok && loadMat("head", "head-matrix", 1024, 512, false);
    ok = ok && loadMat("up39", "decoder39-weights", 512, 1024, true);
    ok = ok && loadMat("up48", "block48-weights", 256, 512, true);
    ok = ok && loadMat("up56", "block56-weights", 128, 256, true);
    ok = ok && loadMat("up62", "block62-weights", 64, 128, true);
    ok = ok && loadMat("up66", "block66-weights", 32, 64, true);

    if (ok && ReadAsset(dir, "post70-scales", v)) {
        BlockW b; b.scale = c->Upload(v.data(), 64 * 4);
        b.lScale = c->AddScaleLayer("post70.scales", b.scale, v.data(), 64);
        c->bw["post70-scales"] = b;
    } else ok = false;

    if (ok && ReadAsset(dir, "post70-head", v)) {
        BlockW b; b.scale = c->Upload(v.data(), 96 * 4);
        b.lScale = c->AddScaleLayer("post70.head", b.scale, v.data(), 96);
        c->bw["post70-head"] = b;
    } else ok = false;

    if (!ok) { delete c; return nullptr; }
    if (!GetEnvironmentVariableA("INT4_NO_AUTOCALIB", nullptr, 0)) {
        std::string hp(hsacoPath ? hsacoPath : "");
        auto slash = hp.find_last_of("\\/");
        std::string calibPath = (slash != std::string::npos ? hp.substr(0, slash + 1) : "") + "calib_int4.bin";
        if (!Int4Net_LoadCalib(c, calibPath.c_str())) {
            std::string dirA(dir.begin(), dir.end());
            Int4Net_LoadCalib(c, (dirA + "\\calib_int4.bin").c_str());
        }
    }
    return c;
}

__declspec(dllexport) void Int4Net_Destroy(void* ptr) { delete (NetCtx*)ptr; }

__declspec(dllexport) int Int4Net_GetParamCount(void* ptr) {
    return ptr ? (int)((NetCtx*)ptr)->layers.size() : 0;
}

__declspec(dllexport) const char* Int4Net_GetParamName(void* ptr, int idx) {
    auto* c = (NetCtx*)ptr;
    if (!c || idx < 0 || idx >= (int)c->layers.size()) return "";
    return c->layers[idx].name.c_str();
}

__declspec(dllexport) void Int4Net_GetLayerDims(void* ptr, int idx, uint32_t* outN, uint32_t* inK, int* scaleOnly) {
    auto* c = (NetCtx*)ptr;
    if (!c || idx < 0 || idx >= (int)c->layers.size()) return;
    if (outN) *outN = c->layers[idx].outN;
    if (inK) *inK = c->layers[idx].inK;
    if (scaleOnly) *scaleOnly = c->layers[idx].isScaleOnly ? 1 : 0;
}

__declspec(dllexport) void Int4Net_SetLayerWeights(void* ptr, int idx, const float* wData) {
    auto* c = (NetCtx*)ptr;
    if (!c || idx < 0 || idx >= (int)c->layers.size() || !wData) return;
    auto& le = c->layers[idx];
    if (le.isScaleOnly) {
        hip::pMemcpy(le.devScale, wData, le.outN * 4, 1);
    } else {
        if (le.devOrigF32) hip::pMemcpy(le.devOrigF32, wData, size_t(le.outN) * le.inK * 4, 1);
        std::vector<int32_t> pk;
        std::vector<float> sb;
        QuantizePackB_g32(wData, le.outN, le.inK, le.smoothInv.data(), 1.0f, pk, sb);
        hip::pMemcpy(le.devPacked, pk.data(), pk.size() * 4, 1);
        hip::pMemcpy(le.devScale, sb.data(), sb.size() * 4, 1);
        le.baseScale = std::move(sb);
    }
}

__declspec(dllexport) void Int4Net_GetOrigFloat(void* ptr, int idx, float* outBuf) {
    auto* c = (NetCtx*)ptr;
    if (!c || idx < 0 || idx >= (int)c->layers.size() || !outBuf) return;
    std::memcpy(outBuf, c->layers[idx].origFloat.data(), c->layers[idx].origFloat.size() * 4);
}

// Re-quantize/upload a layer after PyTorch AdaRound/SmoothQuant optimization
__declspec(dllexport) void Int4Net_UploadCalibLayer(void* ptr, int idx, const int32_t* packedB, const float* scaleB_g32) {
    auto* c = (NetCtx*)ptr;
    if (!c || idx < 0 || idx >= (int)c->layers.size()) return;
    const auto& le = c->layers[idx];
    if (le.isScaleOnly) {
        hip::pMemcpy(le.devScale, scaleB_g32, le.outN * 4, 1);
    } else {
        size_t pkInts = size_t(le.outN / 16u) * (le.inK / 16u) * 32u;
        size_t scFloats = size_t(le.inK / 32u) * le.outN;
        if (packedB) hip::pMemcpy(le.devPacked, packedB, pkInts * 4, 1);
        if (scaleB_g32) hip::pMemcpy(le.devScale, scaleB_g32, scFloats * 4, 1);
    }
}

__declspec(dllexport) void Int4Net_SetParamMult(void* ptr, int idx, float mult) {
    auto* c = (NetCtx*)ptr;
    if (!c || idx < 0 || idx >= (int)c->layers.size()) return;
    auto& le = c->layers[idx];
    le.mult = mult;
    std::vector<float> tmp(le.baseScale.size());
    for (size_t i = 0; i < tmp.size(); ++i) tmp[i] = le.baseScale[i] * mult;
    hip::pMemcpy(le.devScale, tmp.data(), tmp.size() * 4, 1);
}

__declspec(dllexport) float Int4Net_GetParamMult(void* ptr, int idx) {
    auto* c = (NetCtx*)ptr;
    if (!c || idx < 0 || idx >= (int)c->layers.size()) return 1.0f;
    return c->layers[idx].mult;
}

__declspec(dllexport) int Int4Net_Resize(void* ptr, uint32_t W, uint32_t H) {
    auto* c = (NetCtx*)ptr;
    if (!c) return 0;
    if (c->W == W && c->H == H && c->dPing.ptr) return 1;
    c->FreeAct();
    auto mk = [&](size_t bytes, DevBuf& b) {
        if (bytes == 0) bytes = 64;
        if (hip::pMalloc(&b.ptr, bytes) != 0) return false;
        b.bytes = bytes;
        return true;
    };
    const uint32_t stripeH = std::max(8u, ((H / 4) + 7u) & ~7u);
    const size_t maxStripePix = size_t(W + 16) * (stripeH + 16);
    const size_t maxMhPix = size_t(W / 2 + 16) * (H / 2 + 16);
    const size_t c64Pix = size_t(W / 4 + 16) * (H / 4 + 16);
    const size_t c128Pix = size_t(W / 8 + 16) * (H / 8 + 16);
    const size_t c256Pix = size_t(W / 16 + 16) * (H / 16 + 16);
    const size_t c512Pix = size_t(W / 32 + 16) * (H / 32 + 16);
    const size_t vitTok = ((size_t(W / 64 + 3) / 4 * 4) * (size_t(H / 64 + 3) / 4 * 4) + 63) & ~size_t(63);

    const size_t ffnMaxElems = std::max({maxStripePix * 128, maxMhPix * 128, c64Pix * 256, c128Pix * 512, c256Pix * 1024, c512Pix * 2048, vitTok * 4096});
    const size_t qkvMaxElems = std::max({maxStripePix * 96, maxMhPix * 96, c64Pix * 192, c128Pix * 384, c256Pix * 768, c512Pix * 1536, vitTok * 3072});
    const size_t pingBytes = std::max({maxStripePix * 32, maxMhPix * 32, c64Pix * 64, c128Pix * 128, c256Pix * 256, c512Pix * 512, vitTok * 1024}) * 4;
    const size_t scaleAElems = std::max({maxStripePix * 4, maxMhPix * 4, c64Pix * 8, c128Pix * 16, c256Pix * 32, c512Pix * 64, vitTok * 128});

    if (!mk(size_t(W) * H * 16, c->dInRgba) || !mk(size_t(W) * H * 12, c->dOutRgb) ||
        !mk(pingBytes, c->dPing) || !mk(pingBytes, c->dPong) || !mk(pingBytes, c->dFeat) || !mk(pingBytes, c->dAv) ||
        !mk(std::max(ffnMaxElems, qkvMaxElems) * 4, c->dF32) ||
        !mk(std::max(ffnMaxElems, qkvMaxElems) * (c->useFp32Ref ? 4u : 1u), c->dQkvU32) ||
        !mk(scaleAElems * 4, c->dScaleA) || !mk(64, c->dZero) ||
        !mk(size_t(W) * H * 32 * 4, c->dSkip0)) {
        c->FreeAct();
        return 0;
    }
    hip::pMemset(c->dZero.ptr, 0, 64);

    const uint32_t sw[5] = {W, W / 4, W / 8, W / 16, W / 32};
    const uint32_t sh[5] = {H, H / 4, H / 8, H / 16, H / 32};
    const uint32_t sc[5] = {32, 64, 128, 256, 512};
    for (int i = 0; i < 5; ++i) {
        if (!mk(size_t(sw[i] + 16) * (sh[i] + 16) * sc[i] * 4, c->dSkips[i])) {
            c->FreeAct();
            return 0;
        }
    }
    c->W = W; c->H = H;
    return 1;
}

__declspec(dllexport) int Int4Net_Run(void* ptr, const float* inRgba, float* outRgb, uint32_t passes, double* stageMs7) {
    auto* c = (NetCtx*)ptr;
    if (!c || !c->W || !c->H) return 0;
    uint32_t W = c->W, H = c->H;
    hip::pMemcpy(c->dInRgba.ptr, inRgba, size_t(W) * H * 16, 1);

    auto mark = [&](int idx, auto& tPrev) {
        if (!stageMs7) return;
        hip::pStreamSync(c->stream);
        auto now = std::chrono::high_resolution_clock::now();
        stageMs7[idx] = std::chrono::duration<double, std::milli>(now - tPrev).count();
        tPrev = now;
    };

    for (uint32_t p = 0; p < passes; ++p) {
        if (stageMs7) hip::pStreamSync(c->stream);
        auto tPrev = std::chrono::high_resolution_clock::now();

        uint32_t seed = p;
        {
            void* args[] = {&c->dInRgba.ptr, (void*)&c->bw.at("block0").wMat.ptr, &c->dSkips[0].ptr, &W, &H, &seed};
            hip::pLaunch(c->fnPrefix, (uint32_t)((size_t(W) * H + 255) / 256), 1, 1, 256, 1, 1, 0, c->stream, args, nullptr);
        }
        const uint32_t stripeH = std::max(8u, ((H / 4) + 7u) & ~7u);
        for (uint32_t y0 = 0; y0 < H; y0 += stripeH) {
            uint32_t sh = std::min(stripeH, H - y0);
            RunSwin(c, "block0", c->dSkips[0].ptr, c->dSkip0.ptr, W, sh, 32, 0, true, y0, sh, 0, y0);
        }
        DumpStage("block0", c->dSkip0.ptr, size_t(W) * H * 32);
        mark(0, tPrev); // Pref+B0

        LaunchSpatial(c, 2, c->dSkip0.ptr, c->dZero.ptr, c->dZero.ptr, c->dSkips[0].ptr, c->dZero.ptr, c->dZero.ptr, W / 2, H / 2, W, H, 0, 0, 32);
        const uint32_t encShifts[8] = {0, 3, 1, 2, 0, 3, 1, 2};
        for (uint32_t b = 1; b <= 4; ++b)
            RunSwin(c, "block" + std::to_string(b), c->dSkips[0].ptr, c->dSkips[0].ptr, W / 2, H / 2, 32, encShifts[b - 1], true);
        DumpStage("block4", c->dSkips[0].ptr, size_t(W / 2) * (H / 2) * 32);

        LaunchSpatial(c, 2, c->dSkips[0].ptr, c->dZero.ptr, c->dZero.ptr, c->dPing.ptr, c->dZero.ptr, c->dZero.ptr, W / 4, H / 4, W / 2, H / 2, 0, 0, 32);
        LaunchLinear(c, c->dPing.ptr, c->bw.at("ds4").wExp, c->dSkips[1].ptr, (W / 4) * (H / 4), 64, 32, 1);
        mark(1, tPrev); // C32

        const uint32_t starts[3] = {5, 9, 15}, counts[3] = {4, 6, 8}, chans[3] = {64, 128, 256};
        const char* dsKeys[3] = {"ds8", "ds14", "ds22"};
        for (int g = 0; g < 3; ++g) {
            uint32_t gw = W / (4u << g), gh = H / (4u << g), C = chans[g];
            for (uint32_t i = 0; i < counts[g]; ++i)
                RunSwin(c, "block" + std::to_string(starts[g] + i), c->dSkips[g + 1].ptr, c->dSkips[g + 1].ptr, gw, gh, C, encShifts[i], false);
            DumpStage(("block" + std::to_string(starts[g] + counts[g] - 1)).c_str(), c->dSkips[g + 1].ptr, size_t(gw) * gh * C);
            LaunchSpatial(c, 2, c->dSkips[g + 1].ptr, c->dZero.ptr, c->dZero.ptr, c->dPing.ptr, c->dZero.ptr, c->dZero.ptr, gw / 2, gh / 2, gw, gh, 0, 0, C);
            LaunchLinear(c, c->dPing.ptr, c->bw.at(dsKeys[g]).wExp, c->dSkips[g + 2].ptr, (gw / 2) * (gh / 2), C * 2, C, 1);
        }
        mark(2, tPrev); // C64-256

        const uint32_t w32 = W / 32, h32 = H / 32;
        for (uint32_t b = 23; b <= 30; ++b)
            RunC512Block(c, "block" + std::to_string(b), c->dSkips[4].ptr, w32, h32, encShifts[b - 23]);
        DumpStage("block30", c->dSkips[4].ptr, size_t(w32) * h32 * 512);
        mark(3, tPrev); // C512E

        const uint32_t w64 = w32 / 2, h64 = h32 / 2, vitM = w64 * h64;
        LaunchSpatial(c, 2, c->dSkips[4].ptr, c->dZero.ptr, c->dZero.ptr, c->dPing.ptr, c->dZero.ptr, c->dZero.ptr, w64, h64, w32, h32, 0, 0, 512);
        LaunchLinear(c, c->dPing.ptr, c->bw.at("head").wExp, c->dPong.ptr, vitM, 1024, 512, 1);
        DumpStage("head", c->dPong.ptr, size_t(vitM) * 1024);
        uint32_t w64_arg = w64, h64_arg = h64;
        uint32_t vw = (w64 + 3u) & ~3u, vh = (h64 + 3u) & ~3u, vitTok = vw * vh;
        {
            uint32_t inv = 0;
            void* args[] = {&c->dPong.ptr, &c->dPing.ptr, &w64_arg, &h64_arg, &vw, &vh, &inv};
            hip::pLaunch(c->fnVitGatherGrid, (uint32_t)((size_t(vitTok) * 1024u + 255u) / 256u), 1, 1, 256, 1, 1, 0, c->stream, args, nullptr);
        }
        for (uint32_t b = 31; b <= 38; ++b)
            RunVitBlock(c, "block" + std::to_string(b), c->dPing.ptr, vitTok);
        DumpStage("block38", c->dPing.ptr, size_t(vitTok) * 1024);
        {
            uint32_t inv = 1;
            void* args[] = {&c->dPing.ptr, &c->dPong.ptr, &w64_arg, &h64_arg, &vw, &vh, &inv};
            hip::pLaunch(c->fnVitGatherGrid, (uint32_t)((size_t(vitTok) * 1024u + 255u) / 256u), 1, 1, 256, 1, 1, 0, c->stream, args, nullptr);
        }
        LaunchLinear(c, c->dPong.ptr, c->bw.at("up39").wExp, c->dPing.ptr, vitM, 512, 1024, 1);
        LaunchSpatial(c, 3, c->dPing.ptr, c->dSkips[4].ptr, c->bw.at("up39").scale.ptr, c->dSkips[4].ptr, c->dZero.ptr, c->dZero.ptr, w32, h32, w64, h64, 0, 0, 512);
        DumpStage("block39", c->dSkips[4].ptr, size_t(w32) * h32 * 512);
        mark(4, tPrev); // ViT

        const uint32_t decShifts512[8] = {0, 3, 1, 2, 0, 3, 1, 2};
        for (uint32_t b = 40; b <= 47; ++b)
            RunC512Block(c, "block" + std::to_string(b), c->dSkips[4].ptr, w32, h32, decShifts512[b - 40]);
        DumpStage("block47", c->dSkips[4].ptr, size_t(w32) * h32 * 512);

        const uint32_t decStarts[3] = {48, 56, 62}, decEnds[3] = {55, 61, 65}, decChans[3] = {256, 128, 64};
        const char* upKeys[3] = {"up48", "up56", "up62"};
        const uint32_t decSh[18] = {0,3,1,2,0,3,1,2, 1,2,0,3,1,2, 0,3,1,2};
        uint32_t shIdx = 0;
        void* curDec = c->dSkips[4].ptr;
        for (int g = 0; g < 3; ++g) {
            uint32_t ow = W / (16u >> g), oh = H / (16u >> g), C = decChans[g];
            LaunchLinear(c, curDec, c->bw.at(upKeys[g]).wExp, c->dPing.ptr, (ow / 2) * (oh / 2), C, C * 2, 1);
            LaunchSpatial(c, 3, c->dPing.ptr, c->dSkips[3 - g].ptr, c->bw.at(upKeys[g]).scale.ptr, c->dSkips[3 - g].ptr, c->dZero.ptr, c->dZero.ptr, ow, oh, ow / 2, oh / 2, 0, 0, C);
            curDec = c->dSkips[3 - g].ptr;
            for (uint32_t b = decStarts[g]; b <= decEnds[g]; ++b, ++shIdx)
                RunSwin(c, "block" + std::to_string(b), curDec, curDec, ow, oh, C, decSh[shIdx], false);
            DumpStage(("block" + std::to_string(decEnds[g])).c_str(), curDec, size_t(ow) * oh * C);
        }

        LaunchLinear(c, curDec, c->bw.at("up66").wExp, c->dPing.ptr, (W / 4) * (H / 4), 32, 64, 1);
        LaunchSpatial(c, 3, c->dPing.ptr, c->dSkips[0].ptr, c->bw.at("up66").scale.ptr, c->dSkips[0].ptr, c->dZero.ptr, c->dZero.ptr, W / 2, H / 2, W / 4, H / 4, 0, 0, 32);
        const uint32_t c32Sh[4] = {0, 3, 1, 2};
        for (uint32_t b = 66; b <= 69; ++b)
            RunSwin(c, "block" + std::to_string(b), c->dSkips[0].ptr, c->dSkips[0].ptr, W / 2, H / 2, 32, c32Sh[b - 66], true);
        DumpStage("block69", c->dSkips[0].ptr, size_t(W / 2) * (H / 2) * 32);
        mark(5, tPrev); // Dec

        hip::pMemcpy(c->dPing.ptr, c->dSkips[0].ptr, size_t(W / 2) * (H / 2) * 32 * 4, 3);
        LaunchSpatial(c, 6, c->dPing.ptr, c->dSkip0.ptr, c->bw.at("post70-scales").scale.ptr, c->dSkips[0].ptr, c->dZero.ptr, c->dZero.ptr, W, H, W / 2, H / 2, 0, 0, 32);
        for (uint32_t y0 = 0; y0 < H; y0 += stripeH) {
            uint32_t sh = std::min(stripeH, H - y0);
            uint32_t readY = (y0 == 0) ? 0 : (y0 - 4);
            uint32_t hIn = (y0 == 0) ? std::min(H, sh + 4) : std::min(H - readY, sh + 8);
            uint32_t syIn = (y0 == 0) ? 4 : 0;
            RunSwin(c, "post70", c->dSkips[0].ptr, c->dSkip0.ptr, W, sh, 32, 3, true, readY, hIn, syIn, y0);
        }
        LaunchSpatial(c, 5, c->dSkip0.ptr, c->dZero.ptr, c->bw.at("post70-head").scale.ptr, c->dZero.ptr, c->dInRgba.ptr, c->dOutRgb.ptr, W, H, W, H, 0, 0, 32);
        DumpStage("block70", c->dOutRgb.ptr, size_t(W) * H * 3);
        mark(6, tPrev); // Post70
    }

    hip::pStreamSync(c->stream);
    hip::pMemcpy(outRgb, c->dOutRgb.ptr, size_t(W) * H * 12, 2);
    return 1;
}

__declspec(dllexport) void Int4Net_SetControls(void* ptr, float tom, float estrutura, float pele, float outro, float estilo) {
    auto* c = (NetCtx*)ptr;
    if (!c || c->baseWMat.size() < 512) return;
    c->ctl[0] = tom; c->ctl[1] = estrutura; c->ctl[2] = pele; c->ctl[3] = outro; c->ctl[4] = estilo;
    std::vector<float> w = c->baseWMat;
    const int col[5] = {7, 11, 10, 14, 6};
    for (int c32 = 0; c32 < 32; ++c32)
        for (int k = 0; k < 5; ++k)
            w[size_t(c32) * 16 + col[k]] *= c->ctl[k];
    hip::pMemcpy(c->bw.at("block0").wMat.ptr, w.data(), 512 * 4, 1);
}

__declspec(dllexport) void Int4Net_GetControls(void* ptr, float* out5) {
    auto* c = (NetCtx*)ptr;
    if (!c || !out5) return;
    for (int i = 0; i < 5; ++i) out5[i] = c->ctl[i];
}

__declspec(dllexport) int Int4Net_CalibrateAllGPU(void* ptr, const float* inRgba) {
    auto* c = (NetCtx*)ptr;
    if (!c || !c->W || !c->H || !inRgba) return 0;
    if (!c->AllocCalib()) return 0;
    for (auto& kv : c->bw) {
        kv.second.wExp.calibrated = false;
        kv.second.wCon.calibrated = false;
        kv.second.wProj.calibrated = false;
        kv.second.wMix.calibrated = false;
        kv.second.wQkv.calibrated = false;
        kv.second.wAttnProj.calibrated = false;
    }
    c->calibActive = true;
    std::vector<float> dummy(size_t(c->W) * c->H * 3);
    int ok = Int4Net_Run(ptr, inRgba, dummy.data(), 1, nullptr);
    c->calibActive = false;
    c->FreeCalib();
    return ok;
}

__declspec(dllexport) int Int4Net_SaveCalib(void* ptr, const char* path) {
    auto* c = (NetCtx*)ptr;
    if (!c || !path) return 0;
    hip::pSync();
    std::ofstream f(path, std::ios::binary);
    if (!f) return 0;
    uint32_t magic = 0x49344342u, ver = 2u, nLayers = (uint32_t)c->layers.size(), w4 = c->useW4A4 ? 1u : 0u;
    f.write((const char*)&magic, 4);
    f.write((const char*)&ver, 4);
    f.write((const char*)&nLayers, 4);
    f.write((const char*)&w4, 4);
    f.write((const char*)c->ctl, 20);
    for (const auto& le : c->layers) {
        uint32_t nLen = (uint32_t)le.name.size();
        uint32_t so = le.isScaleOnly ? 1u : 0u;
        f.write((const char*)&nLen, 4);
        f.write(le.name.data(), nLen);
        f.write((const char*)&le.outN, 4);
        f.write((const char*)&le.inK, 4);
        f.write((const char*)&so, 4);
        f.write((const char*)&le.mult, 4);
        if (le.isScaleOnly) {
            std::vector<float> cur(le.outN, 1.0f);
            if (le.devScale) hip::pMemcpy(cur.data(), le.devScale, le.outN * 4, 2);
            const float* bs = (le.baseScale.size() == le.outN) ? le.baseScale.data() : cur.data();
            f.write((const char*)bs, le.outN * 4);
            f.write((const char*)cur.data(), le.outN * 4);
        } else {
            size_t pkInts = size_t(le.outN / 16u) * (le.inK / 16u) * 32u;
            size_t scFloats = size_t(le.inK / 32u) * le.outN;
            std::vector<int32_t> pk(pkInts, 0);
            std::vector<float> sc(scFloats, 0.0f);
            if (le.devPacked) hip::pMemcpy(pk.data(), le.devPacked, pkInts * 4, 2);
            if (le.devScale) hip::pMemcpy(sc.data(), le.devScale, scFloats * 4, 2);
            std::vector<float> ones(le.inK, 1.0f);
            const float* sm = (le.smoothInv.size() == le.inK) ? le.smoothInv.data() : ones.data();
            const float* bs = (le.baseScale.size() == scFloats) ? le.baseScale.data() : sc.data();
            f.write((const char*)sm, le.inK * 4);
            f.write((const char*)bs, scFloats * 4);
            f.write((const char*)sc.data(), scFloats * 4);
            f.write((const char*)pk.data(), pkInts * 4);
        }
    }
    return f.good() ? 1 : 0;
}

__declspec(dllexport) int Int4Net_LoadCalib(void* ptr, const char* path) {
    auto* c = (NetCtx*)ptr;
    if (!c || !path) return 0;
    std::ifstream f(path, std::ios::binary);
    if (!f) return 0;
    uint32_t magic = 0, ver = 0, nLayers = 0, w4 = 0;
    f.read((char*)&magic, 4); f.read((char*)&ver, 4); f.read((char*)&nLayers, 4); f.read((char*)&w4, 4);
    if (!f || magic != 0x49344342u || (ver != 1u && ver != 2u) || nLayers != c->layers.size()) return 0;
    if (ver == 2u) {
        float lc[5] = {1,1,1,1,1};
        f.read((char*)lc, 20);
        Int4Net_SetControls(c, lc[0], lc[1], lc[2], lc[3], lc[4]);
    }
    std::unordered_map<std::string, size_t> idxByName;
    for (size_t i = 0; i < c->layers.size(); ++i) idxByName[c->layers[i].name] = i;
    for (uint32_t i = 0; i < nLayers; ++i) {
        uint32_t nLen = 0, outN = 0, inK = 0, so = 0;
        float mult = 1.0f;
        f.read((char*)&nLen, 4);
        std::string name(nLen, '\0');
        f.read(name.data(), nLen);
        f.read((char*)&outN, 4); f.read((char*)&inK, 4); f.read((char*)&so, 4); f.read((char*)&mult, 4);
        auto it = idxByName.find(name);
        if (it == idxByName.end()) return 0;
        auto& le = c->layers[it->second];
        if (le.outN != outN || le.inK != inK || (le.isScaleOnly ? 1u : 0u) != so) return 0;
        le.mult = mult;
        if (le.isScaleOnly) {
            le.baseScale.resize(outN);
            std::vector<float> cur(outN);
            f.read((char*)le.baseScale.data(), outN * 4);
            f.read((char*)cur.data(), outN * 4);
            hip::pMemcpy(le.devScale, cur.data(), outN * 4, 1);
        } else {
            size_t pkInts = size_t(outN / 16u) * (inK / 16u) * 32u;
            size_t scFloats = size_t(inK / 32u) * outN;
            le.smoothInv.resize(inK);
            le.baseScale.resize(scFloats);
            std::vector<float> curSc(scFloats);
            std::vector<int32_t> pk(pkInts);
            f.read((char*)le.smoothInv.data(), inK * 4);
            f.read((char*)le.baseScale.data(), scFloats * 4);
            f.read((char*)curSc.data(), scFloats * 4);
            f.read((char*)pk.data(), pkInts * 4);
            hip::pMemcpy(le.devSmoothInv, le.smoothInv.data(), inK * 4, 1);
            hip::pMemcpy(le.devScale, curSc.data(), scFloats * 4, 1);
            hip::pMemcpy(le.devPacked, pk.data(), pkInts * 4, 1);
        }
    }
    return f.good() ? 1 : 0;
}

} // extern "C"
