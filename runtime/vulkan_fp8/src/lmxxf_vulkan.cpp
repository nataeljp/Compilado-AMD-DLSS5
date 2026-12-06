#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <chrono>

#include "vk_network.h"
#include "LmxxfNrApi.h"

using Microsoft::WRL::ComPtr;

namespace up {
struct FrameInfo {
    uint32_t struct_size; uint64_t session_id, frame_id, list_generation; void *command_list;
    uint32_t color_width, color_height; void *color; uint32_t color_state, flags;
    float transfer_strength, color_strength; uint32_t debug_view; float model_scale;
    void *exposure; uint32_t exposure_state; float pre_exposure, exposure_scale;
};
struct Timings { uint32_t struct_size, valid; float network_ms; uint32_t reserved; uint64_t frame_id; };
struct Api {
    uint32_t struct_size, abi_version;
    int32_t (*QueryCapabilities)(LmxxfNrCapabilities *);
    int32_t (*Create)(const LmxxfNrCreateInfo *, void **);
    int32_t (*Destroy)(void *);
    int32_t (*PrepareSession)(void *);
    int32_t (*PrepareFrame)(void *, const FrameInfo *, LmxxfNrJob *);
    int32_t (*RecordInputs)(void *, void *, void *);
    int32_t (*EnqueueHip)(void *, void *, void *);
    int32_t (*RecordOutputs)(void *, void *, void *);
    int32_t (*ExecuteAfterProducer)(void *, void *, void *);
    int32_t (*CancelUnsubmitted)(void *, void *);
    int32_t (*Poll)(void *, void *, uint32_t *);
    int32_t (*Retire)(void *, void *);
    int32_t (*ResetHistory)(void *);
    int32_t (*Drain)(void *);
    int32_t (*GetStatus)(void *, char *, uint32_t);
    int32_t (*GetLastError)(char *, uint32_t);
    int32_t (*GetTimings)(void *, Timings *);
};
} // namespace up

namespace {

static std::string g_lastErr;
static std::mutex g_errMu;
static void SetErr(const std::string& e) { std::lock_guard<std::mutex> lk(g_errMu); g_lastErr = e; }

static std::wstring DirOfSelf() {
    HMODULE hm = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&DirOfSelf, &hm);
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(hm, buf, MAX_PATH);
    std::wstring s(buf);
    auto p = s.find_last_of(L"\\/");
    return p == std::wstring::npos ? L"." : s.substr(0, p);
}

static const char* kCodecHlsl = R"(
cbuffer CB : register(b0) {
    uint W;
    uint H;
    float transferStrength;
    float colorStrength;
};
Texture2D<float4> texIn : register(t0);
RWStructuredBuffer<float4> bufIn : register(u0);

[numthreads(16, 16, 1)]
void CSEncode(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= W || tid.y >= H) return;
    float4 c = texIn.Load(int3(tid.xy, 0));
    bufIn[tid.y * W + tid.x] = float4(c.rgb, 1.0f);
}

StructuredBuffer<float> bufOut : register(t1);
RWTexture2D<float4> texOut : register(u1);

[numthreads(16, 16, 1)]
void CSDecode(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= W || tid.y >= H) return;
    uint idx = (tid.y * W + tid.x) * 3u;
    float3 pred = float3(bufOut[idx], bufOut[idx + 1u], bufOut[idx + 2u]);
    float4 orig = texOut[tid.xy];
    float s = saturate(colorStrength);
    float3 outRgb = lerp(orig.rgb, pred, s);
    texOut[tid.xy] = float4(outRgb, orig.a);
}
)";

struct VulkanCtx {
    ID3D12Device* d3d = nullptr;
    ID3D12CommandQueue* d3dQueue = nullptr;
    vkfp8::VkNetwork net;

    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> psoEnc, psoDec;
    ComPtr<ID3D12DescriptorHeap> heap;
    uint32_t descInc = 0;

    ComPtr<ID3D12Fence> fenceIn, fenceOut;
    HANDLE hFenceIn = nullptr, hFenceOut = nullptr;
    VkSemaphore semIn = VK_NULL_HANDLE, semOut = VK_NULL_HANDLE;
    uint64_t valIn = 0, valOut = 0;

    ComPtr<ID3D12Resource> d3dBufIn, d3dBufOut;
    HANDLE hBufIn = nullptr, hBufOut = nullptr;
    vkfp8::VkBuf vkIn{}, vkOut{};

    uint32_t curW = 0, curH = 0, passes = 1;
    std::set<uint32_t> skip;

    // Active frame job
    struct Job {
        uint64_t frameId = 0;
        uint32_t w = 0, h = 0;
        ID3D12Resource* color = nullptr;
        uint32_t colorState = 0;
        float transferStrength = 1.0f;
        float colorStrength = 1.0f;
        bool passthrough = false;
        uint64_t sigOutVal = 0;
    } activeJob{};

    double lastNetMs = 0.0;
    uint64_t lastFrameId = 0;
    bool hasTiming = false;

    ~VulkanCtx() {
        net.Ctx().dev ? vkDeviceWaitIdle(net.Ctx().dev) : VK_SUCCESS;
        DestroySharedBuffers();
        if (semIn) vkDestroySemaphore(net.Ctx().dev, semIn, nullptr);
        if (semOut) vkDestroySemaphore(net.Ctx().dev, semOut, nullptr);
        if (hFenceIn) CloseHandle(hFenceIn);
        if (hFenceOut) CloseHandle(hFenceOut);
        net.Shutdown();
    }

    void DestroySharedBuffers() {
        if (net.Ctx().dev) vkDeviceWaitIdle(net.Ctx().dev);
        net.Ctx().DestroyBuffer(vkIn);
        net.Ctx().DestroyBuffer(vkOut);
        if (hBufIn) { CloseHandle(hBufIn); hBufIn = nullptr; }
        if (hBufOut) { CloseHandle(hBufOut); hBufOut = nullptr; }
        d3dBufIn.Reset();
        d3dBufOut.Reset();
    }

    bool InitD3D() {
        D3D12_DESCRIPTOR_RANGE r[4]{};
        r[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        r[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
        r[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 2};
        r[3] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 3};

        D3D12_ROOT_PARAMETER rp[2]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants = {0, 0, 4};
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable = {4, r};

        D3D12_ROOT_SIGNATURE_DESC rsd{2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return false;
        if (FAILED(d3d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&rs)))) return false;

        auto compilePso = [&](const char* entry, ComPtr<ID3D12PipelineState>& out) -> bool {
            ComPtr<ID3DBlob> cs, cerr;
            if (FAILED(D3DCompile(kCodecHlsl, strlen(kCodecHlsl), nullptr, nullptr, nullptr, entry, "cs_5_0", 0, 0, &cs, &cerr))) {
                if (cerr) SetErr((const char*)cerr->GetBufferPointer());
                return false;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs.Get();
            pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            return SUCCEEDED(d3d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&out)));
        };
        if (!compilePso("CSEncode", psoEnc) || !compilePso("CSDecode", psoDec)) return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 4;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d3d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        descInc = d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        if (FAILED(d3d->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fenceIn)))) return false;
        if (FAILED(d3d->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fenceOut)))) return false;
        if (FAILED(d3d->CreateSharedHandle(fenceIn.Get(), nullptr, GENERIC_ALL, nullptr, &hFenceIn))) return false;
        if (FAILED(d3d->CreateSharedHandle(fenceOut.Get(), nullptr, GENERIC_ALL, nullptr, &hFenceOut))) return false;

        return net.Ctx().ImportD3D12Fence(hFenceIn, semIn) && net.Ctx().ImportD3D12Fence(hFenceOut, semOut);
    }

    bool EnsureSize(uint32_t w, uint32_t h) {
        if (curW == w && curH == h && d3dBufIn && d3dBufOut)
            return net.Resize(w, h, passes, skip);

        DestroySharedBuffers();
        auto mkShared = [&](uint64_t bytes, ComPtr<ID3D12Resource>& res, HANDLE& hOut, vkfp8::VkBuf& vkOutBuf) -> bool {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = bytes;
            rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.SampleDesc = {1, 0};
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd,
                                                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res))))
                return false;
            if (FAILED(d3d->CreateSharedHandle(res.Get(), nullptr, GENERIC_ALL, nullptr, &hOut))) return false;
            return net.Ctx().ImportD3D12SharedBuffer(hOut, bytes, vkOutBuf);
        };

        uint64_t inBytes = uint64_t(w) * h * 16;
        uint64_t outBytes = uint64_t(w) * h * 12;
        if (!mkShared(inBytes, d3dBufIn, hBufIn, vkIn) || !mkShared(outBytes, d3dBufOut, hBufOut, vkOut)) {
            SetErr("lmxxf_vulkan: failed to create shared D3D12<->Vulkan buffers");
            return false;
        }
        curW = w; curH = h;
        return net.Resize(w, h, passes, skip);
    }
};

static int32_t V_QueryCapabilities(LmxxfNrCapabilities* out) {
    if (!out) return LMXXF_NR_INVALID_ARGUMENT;
    std::memset(out, 0, sizeof(*out));
    out->struct_size = sizeof(*out);
    out->abi_version = LMXXF_NR_ABI_VERSION;
    out->supported = 1;
    out->device_id = 0x7550;
    std::snprintf(out->device_name, sizeof(out->device_name), "AMD Radeon RX 9070 (Vulkan FP8)");
    return LMXXF_NR_OK;
}

static int32_t V_Create(const LmxxfNrCreateInfo* ci, void** outCtx) {
    if (!ci || !outCtx || !ci->d3d12_device || !ci->d3d12_queue || !ci->assets_dir)
        return LMXXF_NR_INVALID_ARGUMENT;
    auto* c = new VulkanCtx();
    c->d3d = (ID3D12Device*)ci->d3d12_device;
    c->d3dQueue = (ID3D12CommandQueue*)ci->d3d12_queue;
    c->passes = ci->num_passes ? ci->num_passes : 1;

    std::wstring spvDir = DirOfSelf() + L"\\vulkan_fp8\\spv";
    if (!c->net.Init(c->d3d, ci->assets_dir, spvDir)) {
        SetErr("lmxxf_vulkan: VkNetwork::Init failed");
        delete c;
        return LMXXF_NR_UNAVAILABLE;
    }
    if (!c->InitD3D()) {
        delete c;
        return LMXXF_NR_UNAVAILABLE;
    }
    if (ci->max_width && ci->max_height) {
        c->EnsureSize(ci->max_width, ci->max_height);
    }
    *outCtx = c;
    return LMXXF_NR_OK;
}

static int32_t V_Destroy(void* ctx) {
    delete (VulkanCtx*)ctx;
    return LMXXF_NR_OK;
}

static int32_t V_PrepareSession(void*) { return LMXXF_NR_OK; }

static int32_t V_PrepareFrame(void* ctx, const up::FrameInfo* fi, LmxxfNrJob* job) {
    auto* c = (VulkanCtx*)ctx;
    if (!c || !fi || !job || !fi->color) return LMXXF_NR_INVALID_ARGUMENT;

    uint32_t w = (fi->color_width + 63u) & ~63u;
    uint32_t h = (fi->color_height + 63u) & ~63u;
    if (w == 0) w = fi->color_width;
    if (h == 0) h = fi->color_height;
    // Note: Keep exact dimensions if multiple of 32 (overlay passes padded 1920x1088, 2560x1472, 3840x2176)
    w = fi->color_width;
    h = fi->color_height;

    if (!c->EnsureSize(w, h)) return LMXXF_NR_UNAVAILABLE;

    c->activeJob.frameId = fi->frame_id;
    c->activeJob.w = w;
    c->activeJob.h = h;
    c->activeJob.color = (ID3D12Resource*)fi->color;
    c->activeJob.colorState = fi->color_state;
    c->activeJob.transferStrength = (fi->flags & LMXXF_NR_FRAME_FLAG_STRENGTH) ? fi->transfer_strength : 1.0f;
    c->activeJob.colorStrength = (fi->flags & LMXXF_NR_FRAME_FLAG_STRENGTH) ? fi->color_strength : 1.0f;
    c->activeJob.passthrough = (fi->flags & LMXXF_NR_FRAME_FLAG_CODEC_PASSTHROUGH) != 0;

    *job = &c->activeJob;
    return LMXXF_NR_OK;
}

static void Transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    cl->ResourceBarrier(1, &b);
}

static int32_t V_RecordInputs(void* ctx, void* jobPtr, void* clPtr) {
    auto* c = (VulkanCtx*)ctx;
    auto* j = (VulkanCtx::Job*)jobPtr;
    auto* cl = (ID3D12GraphicsCommandList*)clPtr;
    if (!c || !j || !cl) return LMXXF_NR_INVALID_ARGUMENT;
    if (j->passthrough) return LMXXF_NR_OK;

    auto cpuBase = c->heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE hSrvTex = {cpuBase.ptr + 0 * c->descInc};
    D3D12_CPU_DESCRIPTOR_HANDLE hUavIn  = {cpuBase.ptr + 1 * c->descInc};
    D3D12_CPU_DESCRIPTOR_HANDLE hSrvOut = {cpuBase.ptr + 2 * c->descInc};
    D3D12_CPU_DESCRIPTOR_HANDLE hUavTex = {cpuBase.ptr + 3 * c->descInc};

    c->d3d->CreateShaderResourceView(j->color, nullptr, hSrvTex);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavInDesc{};
    uavInDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uavInDesc.Format = DXGI_FORMAT_UNKNOWN;
    uavInDesc.Buffer = {0, j->w * j->h, 16, 0, D3D12_BUFFER_UAV_FLAG_NONE};
    c->d3d->CreateUnorderedAccessView(c->d3dBufIn.Get(), nullptr, &uavInDesc, hUavIn);

    D3D12_SHADER_RESOURCE_VIEW_DESC srvOutDesc{};
    srvOutDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvOutDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvOutDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvOutDesc.Buffer = {0, j->w * j->h * 3, 4, D3D12_BUFFER_SRV_FLAG_NONE};
    c->d3d->CreateShaderResourceView(c->d3dBufOut.Get(), &srvOutDesc, hSrvOut);
    c->d3d->CreateUnorderedAccessView(j->color, nullptr, nullptr, hUavTex);

    Transition(cl, j->color, (D3D12_RESOURCE_STATES)j->colorState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[] = {c->heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(c->rs.Get());
    cl->SetPipelineState(c->psoEnc.Get());
    struct { uint32_t w, h; float ts, cs; } cb{j->w, j->h, j->transferStrength, j->colorStrength};
    cl->SetComputeRoot32BitConstants(0, 4, &cb, 0);
    cl->SetComputeRootDescriptorTable(1, c->heap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch((j->w + 15) / 16, (j->h + 15) / 16, 1);

    D3D12_RESOURCE_BARRIER uavB{};
    uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uavB.UAV.pResource = c->d3dBufIn.Get();
    cl->ResourceBarrier(1, &uavB);
    Transition(cl, j->color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)j->colorState);
    return LMXXF_NR_OK;
}

static int32_t V_ExecuteAfterProducer(void* ctx, void* jobPtr, void* qPtr) {
    auto* c = (VulkanCtx*)ctx;
    auto* j = (VulkanCtx::Job*)jobPtr;
    auto* q = qPtr ? (ID3D12CommandQueue*)qPtr : c->d3dQueue;
    if (!c || !j || !q) return LMXXF_NR_INVALID_ARGUMENT;
    if (j->passthrough) return LMXXF_NR_OK;

    uint64_t waitV = ++c->valIn;
    uint64_t sigV = ++c->valOut;
    j->sigOutVal = sigV;
    q->Signal(c->fenceIn.Get(), waitV);

    auto t0 = std::chrono::high_resolution_clock::now();
    bool ok = c->net.Run(c->vkIn, c->vkOut, (uint32_t)j->frameId, c->semIn, waitV, c->semOut, sigV, nullptr);
    auto t1 = std::chrono::high_resolution_clock::now();
    if (!ok) {
        SetErr("lmxxf_vulkan: VkNetwork::Run failed");
        return LMXXF_NR_UNAVAILABLE;
    }
    q->Wait(c->fenceOut.Get(), sigV);
    c->lastNetMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    c->lastFrameId = j->frameId;
    c->hasTiming = true;
    return LMXXF_NR_OK;
}

static int32_t V_RecordOutputs(void* ctx, void* jobPtr, void* clPtr) {
    auto* c = (VulkanCtx*)ctx;
    auto* j = (VulkanCtx::Job*)jobPtr;
    auto* cl = (ID3D12GraphicsCommandList*)clPtr;
    if (!c || !j || !cl) return LMXXF_NR_INVALID_ARGUMENT;
    if (j->passthrough) return LMXXF_NR_OK;

    Transition(cl, j->color, (D3D12_RESOURCE_STATES)j->colorState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {c->heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(c->rs.Get());
    cl->SetPipelineState(c->psoDec.Get());
    struct { uint32_t w, h; float ts, cs; } cb{j->w, j->h, j->transferStrength, j->colorStrength};
    cl->SetComputeRoot32BitConstants(0, 4, &cb, 0);
    cl->SetComputeRootDescriptorTable(1, c->heap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch((j->w + 15) / 16, (j->h + 15) / 16, 1);

    D3D12_RESOURCE_BARRIER uavB{};
    uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uavB.UAV.pResource = j->color;
    cl->ResourceBarrier(1, &uavB);
    Transition(cl, j->color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (D3D12_RESOURCE_STATES)j->colorState);
    return LMXXF_NR_OK;
}

static int32_t V_CancelUnsubmitted(void*, void*) { return LMXXF_NR_OK; }
static int32_t V_Poll(void*, void*, uint32_t* st) { if (st) *st = 1; return LMXXF_NR_OK; }
static int32_t V_Retire(void*, void*) { return LMXXF_NR_OK; }
static int32_t V_ResetHistory(void*) { return LMXXF_NR_OK; }
static int32_t V_Drain(void* ctx) {
    auto* c = (VulkanCtx*)ctx;
    if (c && c->net.Ctx().dev) vkDeviceWaitIdle(c->net.Ctx().dev);
    return LMXXF_NR_OK;
}

static int32_t V_GetStatus(void* ctx, char* buf, uint32_t n) {
    auto* c = (VulkanCtx*)ctx;
    if (!c || !buf || !n) return LMXXF_NR_INVALID_ARGUMENT;
    std::snprintf(buf, n, "vulkan_fp8 %ux%u passes=%u act_mib=%.1f weight_mib=%.1f",
                  c->curW, c->curH, c->passes,
                  c->net.ActivationBytes() / (1024.0 * 1024.0),
                  c->net.WeightBytes() / (1024.0 * 1024.0));
    return LMXXF_NR_OK;
}

static int32_t V_GetLastError(char* buf, uint32_t n) {
    std::lock_guard<std::mutex> lk(g_errMu);
    if (buf && n) std::snprintf(buf, n, "%s", g_lastErr.c_str());
    return LMXXF_NR_OK;
}

static int32_t V_GetTimings(void* ctx, up::Timings* out) {
    auto* c = (VulkanCtx*)ctx;
    if (!c || !out) return LMXXF_NR_INVALID_ARGUMENT;
    out->valid = c->hasTiming ? 1u : 0u;
    out->network_ms = (float)c->lastNetMs;
    out->reserved = 0;
    out->frame_id = c->lastFrameId;
    return LMXXF_NR_OK;
}

} // namespace

extern "C" {

__declspec(dllexport) int32_t LmxxfNrGetApi(uint32_t abi, up::Api* out) {
    if (!out || abi != LMXXF_NR_ABI_VERSION) return LMXXF_NR_UNSUPPORTED_ABI;
    uint32_t sz = out->struct_size;
    if (sz < LMXXF_NR_API_V1_SIZE) return LMXXF_NR_INVALID_ARGUMENT;
    out->abi_version = LMXXF_NR_ABI_VERSION;
    out->QueryCapabilities = V_QueryCapabilities;
    out->Create = V_Create;
    out->Destroy = V_Destroy;
    out->PrepareSession = V_PrepareSession;
    out->PrepareFrame = V_PrepareFrame;
    out->RecordInputs = V_RecordInputs;
    out->EnqueueHip = V_ExecuteAfterProducer;
    out->RecordOutputs = V_RecordOutputs;
    out->ExecuteAfterProducer = V_ExecuteAfterProducer;
    out->CancelUnsubmitted = V_CancelUnsubmitted;
    out->Poll = V_Poll;
    out->Retire = V_Retire;
    out->ResetHistory = V_ResetHistory;
    out->Drain = V_Drain;
    out->GetStatus = V_GetStatus;
    out->GetLastError = V_GetLastError;
    if (sz >= sizeof(up::Api)) out->GetTimings = V_GetTimings;
    return LMXXF_NR_OK;
}

__declspec(dllexport) int32_t LmxxfNrSetPasses(void* ctx, uint32_t passes) {
    auto* c = (VulkanCtx*)ctx;
    if (!c) return LMXXF_NR_INVALID_ARGUMENT;
    c->passes = passes ? passes : 1;
    return LMXXF_NR_OK;
}

__declspec(dllexport) int32_t LmxxfNrSetDynamicSkip(void* ctx, const uint32_t* blocks, uint32_t count) {
    auto* c = (VulkanCtx*)ctx;
    if (!c) return LMXXF_NR_INVALID_ARGUMENT;
    c->skip.clear();
    if (blocks && count) c->skip.insert(blocks, blocks + count);
    return LMXXF_NR_OK;
}

} // extern "C"
