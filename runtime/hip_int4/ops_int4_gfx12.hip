#define __global__ __attribute__((global))
#define __shared__ __attribute__((shared))
#define __device__ __attribute__((device))

using i32x8 = int __attribute__((ext_vector_type(8)));
using fp16x8 = _Float16 __attribute__((ext_vector_type(8)));
using f32x8 = float __attribute__((ext_vector_type(8)));

__device__ __attribute__((always_inline)) static float d_fabs(float x) { return x < 0.0f ? -x : x; }
__device__ __attribute__((always_inline)) static float d_fmax(float a, float b) { return a > b ? a : b; }
__device__ __attribute__((always_inline)) static float d_clamp(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }

__device__ __attribute__((always_inline)) static float ffn_act(float x) {
    float gg = d_clamp(x, -4.0f, 4.0f);
    float q = d_fabs(gg) * (-0.055908203125f) + 0.447265625f;
    float poly = gg * q + 0.89453125f;
    return x * poly;
}

// ---------------------------------------------------------------------------
// 0. Native RDNA4 (gfx1201) W4A8 group_size=32 GEMM 64x64
//    Supports M > 65535*64 via gridDim.z
//    scaleA_g32 layout: [(K/32), M] float (coalesced per group)
//    scaleB_g32 layout: [(K/32), N] float (coalesced per group)
// ---------------------------------------------------------------------------
extern "C" __global__ void gemm_int4_g32_64x64(
    const unsigned int* __restrict__ A,
    const int* __restrict__ B_packed,
    float* __restrict__ C,
    const float* __restrict__ scaleA_g32,
    const float* __restrict__ scaleB_g32,
    unsigned int M,
    unsigned int N,
    unsigned int K)
{
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int wgX = __builtin_amdgcn_workgroup_id_x();
    unsigned int wgY = __builtin_amdgcn_workgroup_id_z() * 32768u + __builtin_amdgcn_workgroup_id_y();

    unsigned int bx = wgX * 64u;
    unsigned int by = wgY * 64u;
    if (by >= M || bx >= N) return;

    unsigned int sg = tid >> 5;
    unsigned int lane = tid & 31u;
    unsigned int sgX = sg & 1u;
    unsigned int sgY = sg >> 1;

    __shared__ unsigned int ldsA[64][5];
    __shared__ unsigned int ldsA_lo[64][5];
    __shared__ float ldsSa[64];

    f32x8 facc00 = {0,0,0,0,0,0,0,0};
    f32x8 facc01 = {0,0,0,0,0,0,0,0};
    f32x8 facc10 = {0,0,0,0,0,0,0,0};
    f32x8 facc11 = {0,0,0,0,0,0,0,0};

    unsigned int kWords = K >> 3;
    unsigned int k16Count = K >> 4;
    size_t planeWords = (size_t)M * kWords;

    unsigned int aRow0 = tid >> 2;
    unsigned int aColW = tid & 3u;
    unsigned int aRow1 = aRow0 + 32u;

    unsigned int nTile0 = (bx + sgX * 32u) >> 4;
    unsigned int nTile1 = nTile0 + 1u;

    unsigned int ldsRowBase0 = sgY * 32u + (lane & 15u);
    unsigned int ldsRowBase1 = ldsRowBase0 + 16u;
    unsigned int ldsKWord = lane >> 4;

    unsigned int cCol0 = bx + sgX * 32u + (lane & 15u);
    unsigned int cCol1 = cCol0 + 16u;
    unsigned int cRowBase0 = sgY * 32u + (lane >> 4) * 8u;
    unsigned int cRowBase1 = cRowBase0 + 16u;

    for (unsigned int k = 0; k < K; k += 32u) {
        unsigned int kw = k >> 3;
        unsigned int g = k >> 5;
        unsigned int gRow0 = by + aRow0;
        unsigned int gRow1 = by + aRow1;
        ldsA[aRow0][aColW]    = (gRow0 < M) ? A[gRow0 * kWords + kw + aColW] : 0u;
        ldsA[aRow1][aColW]    = (gRow1 < M) ? A[gRow1 * kWords + kw + aColW] : 0u;
        ldsA_lo[aRow0][aColW] = (gRow0 < M) ? A[planeWords + gRow0 * kWords + kw + aColW] : 0u;
        ldsA_lo[aRow1][aColW] = (gRow1 < M) ? A[planeWords + gRow1 * kWords + kw + aColW] : 0u;
        if (tid < 64u) {
            unsigned int gr = by + tid;
            ldsSa[tid] = (gr < M) ? scaleA_g32[(size_t)g * M + gr] : 0.0f;
        }
        __builtin_amdgcn_s_barrier();

        unsigned int k16 = k >> 4;
        int a0_h = (int)ldsA[ldsRowBase0][ldsKWord];
        int a1_h = (int)ldsA[ldsRowBase1][ldsKWord];
        int a0_l = (int)ldsA_lo[ldsRowBase0][ldsKWord];
        int a1_l = (int)ldsA_lo[ldsRowBase1][ldsKWord];
        int b0 = B_packed[(nTile0 * k16Count + k16) * 32u + lane];
        int b1 = B_packed[(nTile1 * k16Count + k16) * 32u + lane];

        i32x8 acc00_hi = {0,0,0,0,0,0,0,0}, acc00_lo = {0,0,0,0,0,0,0,0};
        i32x8 acc01_hi = {0,0,0,0,0,0,0,0}, acc01_lo = {0,0,0,0,0,0,0,0};
        i32x8 acc10_hi = {0,0,0,0,0,0,0,0}, acc10_lo = {0,0,0,0,0,0,0,0};
        i32x8 acc11_hi = {0,0,0,0,0,0,0,0}, acc11_lo = {0,0,0,0,0,0,0,0};

        acc00_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_h, true, b0, acc00_hi, false);
        acc01_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_h, true, b1, acc01_hi, false);
        acc10_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_h, true, b0, acc10_hi, false);
        acc11_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_h, true, b1, acc11_hi, false);

        acc00_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_l, true, b0, acc00_lo, false);
        acc01_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_l, true, b1, acc01_lo, false);
        acc10_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_l, true, b0, acc10_lo, false);
        acc11_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_l, true, b1, acc11_lo, false);

        int a0_h2 = (int)ldsA[ldsRowBase0][ldsKWord + 2u];
        int a1_h2 = (int)ldsA[ldsRowBase1][ldsKWord + 2u];
        int a0_l2 = (int)ldsA_lo[ldsRowBase0][ldsKWord + 2u];
        int a1_l2 = (int)ldsA_lo[ldsRowBase1][ldsKWord + 2u];
        int b0_2 = B_packed[(nTile0 * k16Count + k16 + 1u) * 32u + lane];
        int b1_2 = B_packed[(nTile1 * k16Count + k16 + 1u) * 32u + lane];

        acc00_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_h2, true, b0_2, acc00_hi, false);
        acc01_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_h2, true, b1_2, acc01_hi, false);
        acc10_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_h2, true, b0_2, acc10_hi, false);
        acc11_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_h2, true, b1_2, acc11_hi, false);

        acc00_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_l2, true, b0_2, acc00_lo, false);
        acc01_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_l2, true, b1_2, acc01_lo, false);
        acc10_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_l2, true, b0_2, acc10_lo, false);
        acc11_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_l2, true, b1_2, acc11_lo, false);

        float sb0 = (cCol0 < N) ? scaleB_g32[(size_t)g * N + cCol0] : 0.0f;
        float sb1 = (cCol1 < N) ? scaleB_g32[(size_t)g * N + cCol1] : 0.0f;

        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            float sa0 = ldsSa[cRowBase0 + (unsigned int)r];
            float sa1 = ldsSa[cRowBase1 + (unsigned int)r];
            facc00[r] += (float)(16 * acc00_hi[r] + acc00_lo[r]) * sa0 * sb0;
            facc01[r] += (float)(16 * acc01_hi[r] + acc01_lo[r]) * sa0 * sb1;
            facc10[r] += (float)(16 * acc10_hi[r] + acc10_lo[r]) * sa1 * sb0;
            facc11[r] += (float)(16 * acc11_hi[r] + acc11_lo[r]) * sa1 * sb1;
        }
        __builtin_amdgcn_s_barrier();
    }

    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        size_t rr0 = (size_t)by + cRowBase0 + (unsigned int)r;
        size_t rr1 = (size_t)by + cRowBase1 + (unsigned int)r;
        if (rr0 < M) {
            if (cCol0 < N) C[rr0 * N + cCol0] = facc00[r];
            if (cCol1 < N) C[rr0 * N + cCol1] = facc01[r];
        }
        if (rr1 < M) {
            if (cCol0 < N) C[rr1 * N + cCol0] = facc10[r];
            if (cCol1 < N) C[rr1 * N + cCol1] = facc11[r];
        }
    }
}

// ---------------------------------------------------------------------------
// 1. Native RDNA4 (gfx1201) W4A8 group_size=32 GEMM 32x32 (for N%64 != 0)
//    Supports M > 65535*32 via gridDim.z
// ---------------------------------------------------------------------------
extern "C" __global__ void gemm_int4_g32_32x32(
    const unsigned int* __restrict__ A,
    const int* __restrict__ B_packed,
    float* __restrict__ C,
    const float* __restrict__ scaleA_g32,
    const float* __restrict__ scaleB_g32,
    unsigned int M,
    unsigned int N,
    unsigned int K)
{
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int wgX = __builtin_amdgcn_workgroup_id_x();
    unsigned int wgY = __builtin_amdgcn_workgroup_id_z() * 32768u + __builtin_amdgcn_workgroup_id_y();

    unsigned int bx = wgX * 32u;
    unsigned int by = wgY * 32u;
    if (by >= M || bx >= N) return;

    unsigned int sg = tid >> 5;
    unsigned int lane = tid & 31u;

    __shared__ unsigned int ldsA[32][5];
    __shared__ unsigned int ldsA_lo[32][5];
    __shared__ float ldsSa[32];

    f32x8 facc0 = {0,0,0,0,0,0,0,0};
    f32x8 facc1 = {0,0,0,0,0,0,0,0};

    unsigned int kWords = K >> 3;
    unsigned int k16Count = K >> 4;
    size_t planeWords = (size_t)M * kWords;

    unsigned int aRow0 = tid >> 2;
    unsigned int aColW = tid & 3u;
    unsigned int aRow1 = aRow0 + 16u;

    unsigned int nTile0 = bx >> 4;
    unsigned int nTile1 = nTile0 + 1u;

    unsigned int ldsRow = sg * 16u + (lane & 15u);
    unsigned int ldsKWord = lane >> 4;

    unsigned int cCol0 = bx + (lane & 15u);
    unsigned int cCol1 = cCol0 + 16u;
    unsigned int cRowBase = sg * 16u + (lane >> 4) * 8u;

    for (unsigned int k = 0; k < K; k += 32u) {
        unsigned int kw = k >> 3;
        unsigned int g = k >> 5;
        unsigned int gRow0 = by + aRow0;
        unsigned int gRow1 = by + aRow1;
        ldsA[aRow0][aColW]    = (gRow0 < M) ? A[gRow0 * kWords + kw + aColW] : 0u;
        ldsA[aRow1][aColW]    = (gRow1 < M) ? A[gRow1 * kWords + kw + aColW] : 0u;
        ldsA_lo[aRow0][aColW] = (gRow0 < M) ? A[planeWords + gRow0 * kWords + kw + aColW] : 0u;
        ldsA_lo[aRow1][aColW] = (gRow1 < M) ? A[planeWords + gRow1 * kWords + kw + aColW] : 0u;
        if (tid < 32u) {
            unsigned int gr = by + tid;
            ldsSa[tid] = (gr < M) ? scaleA_g32[(size_t)g * M + gr] : 0.0f;
        }
        __builtin_amdgcn_s_barrier();

        unsigned int k16 = k >> 4;
        int a0_h = (int)ldsA[ldsRow][ldsKWord];
        int a0_l = (int)ldsA_lo[ldsRow][ldsKWord];
        int b0 = B_packed[(nTile0 * k16Count + k16) * 32u + lane];
        int b1 = B_packed[(nTile1 * k16Count + k16) * 32u + lane];

        i32x8 acc0_hi = {0,0,0,0,0,0,0,0}, acc0_lo = {0,0,0,0,0,0,0,0};
        i32x8 acc1_hi = {0,0,0,0,0,0,0,0}, acc1_lo = {0,0,0,0,0,0,0,0};

        acc0_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_h, true, b0, acc0_hi, false);
        acc1_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_h, true, b1, acc1_hi, false);
        acc0_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_l, true, b0, acc0_lo, false);
        acc1_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_l, true, b1, acc1_lo, false);

        int a1_h = (int)ldsA[ldsRow][ldsKWord + 2u];
        int a1_l = (int)ldsA_lo[ldsRow][ldsKWord + 2u];
        int b0_2 = B_packed[(nTile0 * k16Count + k16 + 1u) * 32u + lane];
        int b1_2 = B_packed[(nTile1 * k16Count + k16 + 1u) * 32u + lane];

        acc0_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_h, true, b0_2, acc0_hi, false);
        acc1_hi = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_h, true, b1_2, acc1_hi, false);
        acc0_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_l, true, b0_2, acc0_lo, false);
        acc1_lo = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_l, true, b1_2, acc1_lo, false);

        float sb0 = (cCol0 < N) ? scaleB_g32[(size_t)g * N + cCol0] : 0.0f;
        float sb1 = (cCol1 < N) ? scaleB_g32[(size_t)g * N + cCol1] : 0.0f;

        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            float sa = ldsSa[cRowBase + (unsigned int)r];
            facc0[r] += (float)(16 * acc0_hi[r] + acc0_lo[r]) * sa * sb0;
            facc1[r] += (float)(16 * acc1_hi[r] + acc1_lo[r]) * sa * sb1;
        }
        __builtin_amdgcn_s_barrier();
    }

    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        size_t rr = (size_t)by + cRowBase + (unsigned int)r;
        if (rr < M) {
            if (cCol0 < N) C[rr * N + cCol0] = facc0[r];
            if (cCol1 < N) C[rr * N + cCol1] = facc1[r];
        }
    }
}

extern "C" __global__ void gemm_f32_ref(
    const float* __restrict__ A,
    const float* __restrict__ B_rowMajor_outN_inK,
    float* __restrict__ C,
    unsigned int M,
    unsigned int N,
    unsigned int K)
{
    unsigned int col = __builtin_amdgcn_workgroup_id_x() * 16u + (__builtin_amdgcn_workitem_id_x() & 15u);
    unsigned int row = (__builtin_amdgcn_workgroup_id_z() * 32768u + __builtin_amdgcn_workgroup_id_y()) * 16u + (__builtin_amdgcn_workitem_id_x() >> 4);
    if (row >= M || col >= N) return;
    const float* a = A + (size_t)row * K;
    const float* b = B_rowMajor_outN_inK + (size_t)col * K;
    float acc = 0.0f;
    for (unsigned int k = 0u; k < K; ++k) acc += a[k] * b[k];
    C[(size_t)row * N + col] = acc;
}

extern "C" __global__ void copy_act_f32(
    const float* __restrict__ inF32,
    float* __restrict__ outF32,
    unsigned int total,
    unsigned int mode)
{
    size_t idx = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    if (idx >= total) return;
    float v = inF32[idx];
    if (mode == 0u) v = ffn_act(v);
    outF32[idx] = v;
}

// ---------------------------------------------------------------------------
// 2. Per-group-32 dynamic quantize (A_hi + A_lo int8 + optional SmoothQuant / FFN act)
//    256 threads/WG = 8 Wave32s = 8 groups of 32 per WG (zero LDS, zero barriers!)
// ---------------------------------------------------------------------------
extern "C" __global__ void quantize_g32_int8(
    const float* __restrict__ inF32,
    unsigned int* __restrict__ outInt4,
    float* __restrict__ scaleA_g32,
    const float* __restrict__ smoothInv, // optional [K] multiplier (nullptr if none)
    unsigned int M,
    unsigned int K,
    unsigned int mode)
{
    unsigned int nG = K >> 5;
    size_t grpIdx = ((size_t)__builtin_amdgcn_workgroup_id_y() * 65535u + __builtin_amdgcn_workgroup_id_x()) * 8u
                  + (__builtin_amdgcn_workitem_id_x() >> 5);
    size_t totalG = (size_t)M * nG;
    if (grpIdx >= totalG) return;

    unsigned int row = (unsigned int)(grpIdx / nG);
    unsigned int g = (unsigned int)(grpIdx % nG);
    unsigned int lane = __builtin_amdgcn_workitem_id_x() & 31u;

    float v = inF32[(size_t)row * K + g * 32u + lane];
    if (mode == 0u) v = ffn_act(v);
    if (smoothInv) v *= smoothInv[g * 32u + lane];

    float gMax = d_fabs(v);
    #pragma unroll
    for (unsigned int off = 16u; off >= 1u; off >>= 1u) {
        int other = __builtin_amdgcn_ds_bpermute((int)((lane ^ off) << 2), __builtin_bit_cast(int, gMax));
        gMax = d_fmax(gMax, __builtin_bit_cast(float, other));
    }
    gMax = d_fmax(gMax, 1e-8f);

    float scale = gMax / 119.0f;
    float invScale = 119.0f / gMax;
    if (lane == 0u) scaleA_g32[(size_t)g * M + row] = scale;

    int q8 = (int)__builtin_rintf(d_clamp(v * invScale, -119.0f, 119.0f));
    int hi = (q8 + (q8 >= 0 ? 8 : -8)) / 16;
    hi = hi < -7 ? -7 : (hi > 7 ? 7 : hi);
    int lo = q8 - 16 * hi;
    lo = lo < -7 ? -7 : (lo > 7 ? 7 : lo);

    // Pack 8 nibbles across lanes [0..7], [8..15], [16..23], [24..31] using ds_bpermute (no LDS!)
    unsigned int pHi = (unsigned int)(hi & 0xF) << (4u * (lane & 7u));
    unsigned int pLo = (unsigned int)(lo & 0xF) << (4u * (lane & 7u));
    #pragma unroll
    for (unsigned int off = 1u; off <= 4u; off <<= 1u) {
        pHi |= (unsigned int)__builtin_amdgcn_ds_bpermute((int)((lane ^ off) << 2), (int)pHi);
        pLo |= (unsigned int)__builtin_amdgcn_ds_bpermute((int)((lane ^ off) << 2), (int)pLo);
    }
    if ((lane & 7u) == 0u) {
        unsigned int w = lane >> 3;
        unsigned int kWords = K >> 3;
        size_t planeWords = (size_t)M * kWords;
        size_t outIdx = (size_t)row * kWords + g * 4u + w;
        outInt4[outIdx] = pHi;
        outInt4[planeWords + outIdx] = pLo;
    }
}

// ---------------------------------------------------------------------------
// 3. Residual add: out[i] = acc[i] + res[i] * scale[c]
// ---------------------------------------------------------------------------
extern "C" __global__ void res_add_f32(
    const float* __restrict__ acc,
    const float* __restrict__ res,
    const float* __restrict__ scale,
    float* __restrict__ out,
    unsigned int M,
    unsigned int C)
{
    size_t idx4 = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    size_t total4 = ((size_t)M * C) >> 2;
    if (idx4 >= total4) return;
    unsigned int c4 = (unsigned int)((idx4 << 2) % C);
    using f4 = float __attribute__((ext_vector_type(4)));
    f4 a = ((const f4*)acc)[idx4];
    f4 r = ((const f4*)res)[idx4];
    f4 s = *(const f4*)(scale + c4);
    ((f4*)out)[idx4] = a + r * s;
}

// ---------------------------------------------------------------------------
// 4. QKV RMSNorm (exact match to qkv_rmsnorm_fp8.comp: sum of 32 squares, no /32)
// ---------------------------------------------------------------------------
extern "C" __global__ void qkv_rmsnorm_f32(
    float* __restrict__ qkv,
    const float* __restrict__ qScale,
    unsigned int M,
    unsigned int C)
{
    unsigned int nHeads = C >> 5;
    unsigned int idx = __builtin_amdgcn_workgroup_id_x();
    unsigned int tok = idx / nHeads;
    unsigned int hd = idx % nHeads;
    if (tok >= M) return;

    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int isK = tid >> 5;
    unsigned int c = tid & 31u;

    float* base = qkv + (size_t)tok * (3u * C) + isK * C + hd * 32u;
    float v = base[c];

    float ss = v * v;
    #pragma unroll
    for (unsigned int off = 16u; off >= 1u; off >>= 1u) {
        int other = __builtin_amdgcn_ds_bpermute((int)((c ^ off) << 2), __builtin_bit_cast(int, ss));
        ss += __builtin_bit_cast(float, other);
    }
    float inv = __builtin_amdgcn_rsqf(ss > 6.198883056640625e-5f ? ss : 6.198883056640625e-5f);
    if (isK == 0u) inv *= qScale[hd];
    base[c] = v * inv;
}

// ---------------------------------------------------------------------------
// 5. Swin 8x8 Window Attention using Native RDNA4 WMMA FP16!
//    Grid: wins * (C/32), Block: 128 threads = 4 Wave32 (each wave handles 16 query tokens!)
// ---------------------------------------------------------------------------
extern "C" __global__ void swin_attn_8x8_wmma(
    const float* __restrict__ qkv,
    const float* __restrict__ relBias,
    float* __restrict__ avOut,
    unsigned int wins,
    unsigned int C)
{
    unsigned int nHeads = C >> 5;
    unsigned int g = __builtin_amdgcn_workgroup_id_x();
    unsigned int win = g / nHeads;
    unsigned int hd = g % nHeads;
    if (win >= wins) return;

    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int sg = tid >> 5;     // 0..3 -> 16 query tokens each
    unsigned int lane = tid & 31u;

    __shared__ _Float16 sQ[64][33];
    __shared__ _Float16 sK[64][33];
    __shared__ _Float16 sV[64][33];
    __shared__ _Float16 sP[64][65];
    __shared__ float sScores[64][64];

    size_t tokBase = (size_t)win * 64u;
    // Cooperative load: 128 threads x 16 dims = 64 x 32 halfs
    for (unsigned int i = tid; i < 64u * 32u; i += 128u) {
        unsigned int t = i >> 5;
        unsigned int d = i & 31u;
        size_t gk = tokBase + t;
        sQ[t][d] = (_Float16)qkv[gk * (3u * C) + hd * 32u + d];
        sK[t][d] = (_Float16)qkv[gk * (3u * C) + C + hd * 32u + d];
        sV[t][d] = (_Float16)qkv[gk * (3u * C) + 2u * C + hd * 32u + d];
    }
    __builtin_amdgcn_s_barrier();

    // Each wave computes Q[qTile, 0..31] @ K^T[0..31, 0..63] -> 4 tiles of 16x16
    unsigned int qBase = sg * 16u;
    unsigned int qRowA = qBase + (lane & 15u);
    unsigned int kOff = (lane >> 4) * 8u;
    const float* rb = relBias + (size_t)hd * 4096u;

    for (unsigned int kt = 0u; kt < 4u; ++kt) {
        unsigned int kColB = kt * 16u + (lane & 15u);
        f32x8 acc = {0,0,0,0,0,0,0,0};
        #pragma unroll
        for (unsigned int ds = 0u; ds < 2u; ++ds) {
            fp16x8 a, b;
            unsigned int d0 = ds * 16u + kOff;
            #pragma unroll
            for (int r = 0; r < 8; ++r) {
                a[r] = sQ[qRowA][d0 + (unsigned int)r];
                b[r] = sK[kColB][d0 + (unsigned int)r];
            }
            acc = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32_gfx12(a, b, acc);
        }
        unsigned int cCol = kt * 16u + (lane & 15u);
        unsigned int cRowOff = (lane >> 4) * 8u;
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            unsigned int q = qBase + cRowOff + (unsigned int)r;
            sScores[q][cCol] = d_clamp(acc[r] + rb[q * 64u + cCol], -6.0f, 6.0f);
        }
    }
    __builtin_amdgcn_s_barrier();

    // Softmax: 128 threads handle 64 rows (2 threads per row, 32 keys per thread)
    unsigned int myRow = tid >> 1;
    unsigned int half = tid & 1u;
    float rmx = -1e30f;
    for (unsigned int k = half * 32u; k < (half + 1u) * 32u; ++k) {
        float v = sScores[myRow][k];
        if (v > rmx) rmx = v;
    }
    // Exchange max between the pair of threads for myRow using sScores? Store in sScores[myRow][half] after reading!
    __shared__ volatile float sPairMax[64][2];
    __shared__ volatile float sPairSum[64][2];
    sPairMax[myRow][half] = rmx;
    __builtin_amdgcn_s_barrier();
    float mx = d_fmax(sPairMax[myRow][0], sPairMax[myRow][1]);

    float rsum = 0.0f;
    for (unsigned int k = half * 32u; k < (half + 1u) * 32u; ++k) {
        float e = __builtin_exp2f((sScores[myRow][k] - mx) * 1.44269504f);
        sScores[myRow][k] = e;
        rsum += e;
    }
    sPairSum[myRow][half] = rsum;
    __builtin_amdgcn_s_barrier();
    float invSum = 1.0f / (sPairSum[myRow][0] + sPairSum[myRow][1]);
    for (unsigned int k = half * 32u; k < (half + 1u) * 32u; ++k) {
        sP[myRow][k] = (_Float16)(sScores[myRow][k] * invSum);
    }
    __builtin_amdgcn_s_barrier();

    // Now P[64, 64] @ V[64, 32] -> 2 tiles of 16x16 per wave (dTile = 0, 1)
    for (unsigned int dt = 0u; dt < 2u; ++dt) {
        unsigned int vColB = dt * 16u + (lane & 15u);
        f32x8 acc = {0,0,0,0,0,0,0,0};
        #pragma unroll
        for (unsigned int kt = 0u; kt < 4u; ++kt) {
            fp16x8 a, b;
            unsigned int k0 = kt * 16u + kOff;
            #pragma unroll
            for (int r = 0; r < 8; ++r) {
                a[r] = sP[qRowA][k0 + (unsigned int)r];
                b[r] = sV[k0 + (unsigned int)r][vColB];
            }
            acc = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32_gfx12(a, b, acc);
        }
        unsigned int cCol = dt * 16u + (lane & 15u);
        unsigned int cRowOff = (lane >> 4) * 8u;
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            unsigned int q = qBase + cRowOff + (unsigned int)r;
            avOut[(tokBase + q) * C + hd * 32u + cCol] = acc[r];
        }
    }
}

// ---------------------------------------------------------------------------
// 6. ViT Global Attention (C=1024, 32 heads x 32 dims)
// ---------------------------------------------------------------------------
extern "C" __global__ void vit_attn_f32(
    const float* __restrict__ qkv,
    float* __restrict__ avOut,
    unsigned int M)
{
    unsigned int wg = __builtin_amdgcn_workgroup_id_x();
    unsigned int nTokTiles = (M + 31u) >> 5;
    unsigned int hd = wg / nTokTiles;
    unsigned int tokTile = wg % nTokTiles;
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int qWave = tid >> 5;   // 0..1 -> 2 waves handle 2 tokens/iter? Better: 1 thread per (qOff? No, 32 threads per token -> 1 wave = 1 token, 4 waves = 4 tokens!)
    unsigned int lane = tid & 31u;

    __shared__ float sK[32][33];
    __shared__ float sV[32][33];

    // 4 waves (128 threads) process 4 queries per step over 8 steps = 32 queries per WG
    unsigned int qBase = tokTile * 32u;
    float qv[8], acc[8], mx[8], sum[8];
    #pragma unroll
    for (int i = 0; i < 8; ++i) {
        unsigned int tok = qBase + (unsigned int)i * 4u + qWave;
        qv[i] = (tok < M) ? qkv[(size_t)tok * 3072u + hd * 32u + lane] : 0.0f;
        acc[i] = 0.0f;
        mx[i] = -1e30f;
        sum[i] = 0.0f;
    }

    for (unsigned int kBase = 0u; kBase < M; kBase += 32u) {
        #pragma unroll
        for (int s = 0; s < 8; ++s) {
            unsigned int kr = (unsigned int)s * 4u + qWave;
            unsigned int kg = kBase + kr;
            if (kg < M) {
                sK[kr][lane] = qkv[(size_t)kg * 3072u + 1024u + hd * 32u + lane];
                sV[kr][lane] = qkv[(size_t)kg * 3072u + 2048u + hd * 32u + lane];
            }
        }
        __builtin_amdgcn_s_barrier();

        unsigned int kEnd = (kBase + 32u <= M) ? 32u : (M - kBase);
        for (unsigned int kr = 0u; kr < kEnd; ++kr) {
            float kd = sK[kr][lane];
            float vd = sV[kr][lane];
            #pragma unroll
            for (int i = 0; i < 8; ++i) {
                float sc = qv[i] * kd;
                #pragma unroll
                for (unsigned int off = 16u; off >= 1u; off >>= 1u) {
                    int other = __builtin_amdgcn_ds_bpermute((int)((lane ^ off) << 2), __builtin_bit_cast(int, sc));
                    sc += __builtin_bit_cast(float, other);
                }
                sc = d_clamp(sc, -3.0f, 3.0f);
                float newMx = sc > mx[i] ? sc : mx[i];
                float expOld = __builtin_exp2f((mx[i] - newMx) * 1.44269504f);
                float expNew = __builtin_exp2f((sc - newMx) * 1.44269504f);
                acc[i] = acc[i] * expOld + expNew * vd;
                sum[i] = sum[i] * expOld + expNew;
                mx[i] = newMx;
            }
        }
        __builtin_amdgcn_s_barrier();
    }

    #pragma unroll
    for (int i = 0; i < 8; ++i) {
        unsigned int tok = qBase + (unsigned int)i * 4u + qWave;
        if (tok < M) avOut[(size_t)tok * 1024u + hd * 32u + lane] = acc[i] / sum[i];
    }
}

// ---------------------------------------------------------------------------
// W4A4 Native RDNA4 (gfx1201) Fast Kernels (group_size=32, 1x iu4 per k16)
// ---------------------------------------------------------------------------
extern "C" __global__ void quantize_g32_int4(
    const float* __restrict__ inF32,
    unsigned int* __restrict__ outInt4,
    float* __restrict__ scaleA_g32,
    const float* __restrict__ smoothInv,
    unsigned int M,
    unsigned int K,
    unsigned int mode)
{
    unsigned int nG = K >> 5;
    size_t grpIdx = ((size_t)__builtin_amdgcn_workgroup_id_y() * 65535u + __builtin_amdgcn_workgroup_id_x()) * 8u
                  + (__builtin_amdgcn_workitem_id_x() >> 5);
    size_t totalG = (size_t)M * nG;
    if (grpIdx >= totalG) return;

    unsigned int row = (unsigned int)(grpIdx / nG);
    unsigned int g = (unsigned int)(grpIdx % nG);
    unsigned int lane = __builtin_amdgcn_workitem_id_x() & 31u;

    float v = inF32[(size_t)row * K + g * 32u + lane];
    if (mode == 0u) v = ffn_act(v);
    if (smoothInv) v *= smoothInv[g * 32u + lane];

    float gMax = d_fabs(v);
    #pragma unroll
    for (unsigned int off = 16u; off >= 1u; off >>= 1u) {
        int other = __builtin_amdgcn_ds_bpermute((int)((lane ^ off) << 2), __builtin_bit_cast(int, gMax));
        gMax = d_fmax(gMax, __builtin_bit_cast(float, other));
    }
    gMax = d_fmax(gMax, 1e-8f);

    if (lane == 0u) scaleA_g32[(size_t)g * M + row] = gMax / 7.0f;

    int q4 = (int)__builtin_rintf(d_clamp(v * (7.0f / gMax), -7.0f, 7.0f));
    unsigned int p4 = (unsigned int)(q4 & 0xF) << (4u * (lane & 7u));
    #pragma unroll
    for (unsigned int off = 1u; off <= 4u; off <<= 1u) {
        p4 |= (unsigned int)__builtin_amdgcn_ds_bpermute((int)((lane ^ off) << 2), (int)p4);
    }
    if ((lane & 7u) == 0u) {
        unsigned int w = lane >> 3;
        outInt4[(size_t)row * (K >> 3) + g * 4u + w] = p4;
    }
}

extern "C" __global__ void gemm_int4_w4a4_g32_64x64(
    const unsigned int* __restrict__ A,
    const int* __restrict__ B_packed,
    float* __restrict__ C,
    const float* __restrict__ scaleA_g32,
    const float* __restrict__ scaleB_g32,
    unsigned int M,
    unsigned int N,
    unsigned int K)
{
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int wgX = __builtin_amdgcn_workgroup_id_x();
    unsigned int wgY = __builtin_amdgcn_workgroup_id_z() * 32768u + __builtin_amdgcn_workgroup_id_y();
    unsigned int bx = wgX * 64u, by = wgY * 64u;
    if (by >= M || bx >= N) return;

    unsigned int sg = tid >> 5, lane = tid & 31u, sgX = sg & 1u, sgY = sg >> 1;
    __shared__ unsigned int ldsA[64][5];
    __shared__ float ldsSa[64];

    f32x8 facc00 = {0,0,0,0,0,0,0,0}, facc01 = {0,0,0,0,0,0,0,0};
    f32x8 facc10 = {0,0,0,0,0,0,0,0}, facc11 = {0,0,0,0,0,0,0,0};

    unsigned int kWords = K >> 3, k16Count = K >> 4;
    unsigned int aRow0 = tid >> 2, aColW = tid & 3u, aRow1 = aRow0 + 32u;
    unsigned int nTile0 = (bx + sgX * 32u) >> 4, nTile1 = nTile0 + 1u;
    unsigned int ldsRow0 = sgY * 32u + (lane & 15u), ldsRow1 = ldsRow0 + 16u, ldsKW = lane >> 4;
    unsigned int cCol0 = bx + sgX * 32u + (lane & 15u), cCol1 = cCol0 + 16u;
    unsigned int cRow0 = sgY * 32u + (lane >> 4) * 8u, cRow1 = cRow0 + 16u;

    for (unsigned int k = 0; k < K; k += 32u) {
        unsigned int kw = k >> 3, g = k >> 5;
        unsigned int gRow0 = by + aRow0, gRow1 = by + aRow1;
        ldsA[aRow0][aColW] = (gRow0 < M) ? A[(size_t)gRow0 * kWords + kw + aColW] : 0u;
        ldsA[aRow1][aColW] = (gRow1 < M) ? A[(size_t)gRow1 * kWords + kw + aColW] : 0u;
        if (tid < 64u) {
            unsigned int gr = by + tid;
            ldsSa[tid] = (gr < M) ? scaleA_g32[(size_t)g * M + gr] : 0.0f;
        }
        __builtin_amdgcn_s_barrier();

        unsigned int k16 = k >> 4;
        int a0 = (int)ldsA[ldsRow0][ldsKW], a1 = (int)ldsA[ldsRow1][ldsKW];
        int b0 = B_packed[(nTile0 * k16Count + k16) * 32u + lane];
        int b1 = B_packed[(nTile1 * k16Count + k16) * 32u + lane];

        i32x8 acc00 = {0,0,0,0,0,0,0,0}, acc01 = {0,0,0,0,0,0,0,0};
        i32x8 acc10 = {0,0,0,0,0,0,0,0}, acc11 = {0,0,0,0,0,0,0,0};
        acc00 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b0, acc00, false);
        acc01 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b1, acc01, false);
        acc10 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b0, acc10, false);
        acc11 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b1, acc11, false);

        int a0_2 = (int)ldsA[ldsRow0][ldsKW + 2u], a1_2 = (int)ldsA[ldsRow1][ldsKW + 2u];
        int b0_2 = B_packed[(nTile0 * k16Count + k16 + 1u) * 32u + lane];
        int b1_2 = B_packed[(nTile1 * k16Count + k16 + 1u) * 32u + lane];
        acc00 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_2, true, b0_2, acc00, false);
        acc01 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_2, true, b1_2, acc01, false);
        acc10 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_2, true, b0_2, acc10, false);
        acc11 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_2, true, b1_2, acc11, false);

        float sb0 = (cCol0 < N) ? scaleB_g32[(size_t)g * N + cCol0] : 0.0f;
        float sb1 = (cCol1 < N) ? scaleB_g32[(size_t)g * N + cCol1] : 0.0f;
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            float sa0 = ldsSa[cRow0 + (unsigned int)r], sa1 = ldsSa[cRow1 + (unsigned int)r];
            facc00[r] += (float)acc00[r] * sa0 * sb0;
            facc01[r] += (float)acc01[r] * sa0 * sb1;
            facc10[r] += (float)acc10[r] * sa1 * sb0;
            facc11[r] += (float)acc11[r] * sa1 * sb1;
        }
        __builtin_amdgcn_s_barrier();
    }
    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        size_t rr0 = (size_t)by + cRow0 + (unsigned int)r, rr1 = (size_t)by + cRow1 + (unsigned int)r;
        if (rr0 < M) { if (cCol0 < N) C[rr0 * N + cCol0] = facc00[r]; if (cCol1 < N) C[rr0 * N + cCol1] = facc01[r]; }
        if (rr1 < M) { if (cCol0 < N) C[rr1 * N + cCol0] = facc10[r]; if (cCol1 < N) C[rr1 * N + cCol1] = facc11[r]; }
    }
}

extern "C" __global__ void gemm_int4_w4a4_g32_128x32(
    const unsigned int* __restrict__ A,
    const int* __restrict__ B_packed,
    float* __restrict__ C,
    const float* __restrict__ scaleA_g32,
    const float* __restrict__ scaleB_g32,
    unsigned int M,
    unsigned int N,
    unsigned int K)
{
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int wgY = __builtin_amdgcn_workgroup_id_z() * 32768u + __builtin_amdgcn_workgroup_id_y();
    unsigned int by = wgY * 128u;
    if (by >= M) return;

    unsigned int sg = tid >> 5, lane = tid & 31u;
    __shared__ unsigned int ldsA[128][5];
    __shared__ float ldsSa[128];

    f32x8 facc0 = {0,0,0,0,0,0,0,0}, facc1 = {0,0,0,0,0,0,0,0};
    f32x8 facc2 = {0,0,0,0,0,0,0,0}, facc3 = {0,0,0,0,0,0,0,0};

    unsigned int kWords = K >> 3, k16Count = K >> 4;
    unsigned int aRow0 = tid >> 2, aColW = tid & 3u;
    unsigned int ldsRow0 = sg * 32u + (lane & 15u), ldsRow1 = ldsRow0 + 16u, ldsKW = lane >> 4;
    unsigned int cCol0 = lane & 15u, cCol1 = cCol0 + 16u;
    unsigned int cRow0 = sg * 32u + (lane >> 4) * 8u, cRow1 = cRow0 + 16u;

    for (unsigned int k = 0; k < K; k += 32u) {
        unsigned int kw = k >> 3, g = k >> 5;
        #pragma unroll
        for (int p = 0; p < 4; ++p) {
            unsigned int ar = aRow0 + (unsigned int)p * 32u;
            unsigned int gr = by + ar;
            ldsA[ar][aColW] = (gr < M) ? A[(size_t)gr * kWords + kw + aColW] : 0u;
        }
        {
            unsigned int gr = by + tid;
            ldsSa[tid] = (gr < M) ? scaleA_g32[(size_t)g * M + gr] : 0.0f;
        }
        __builtin_amdgcn_s_barrier();

        unsigned int k16 = k >> 4;
        int a0 = (int)ldsA[ldsRow0][ldsKW], a1 = (int)ldsA[ldsRow1][ldsKW];
        int b0 = B_packed[(0u * k16Count + k16) * 32u + lane];
        int b1 = B_packed[(1u * k16Count + k16) * 32u + lane];

        i32x8 acc0 = {0,0,0,0,0,0,0,0}, acc1 = {0,0,0,0,0,0,0,0};
        i32x8 acc2 = {0,0,0,0,0,0,0,0}, acc3 = {0,0,0,0,0,0,0,0};
        acc0 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b0, acc0, false);
        acc1 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b1, acc1, false);
        acc2 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b0, acc2, false);
        acc3 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b1, acc3, false);

        int a0_2 = (int)ldsA[ldsRow0][ldsKW + 2u], a1_2 = (int)ldsA[ldsRow1][ldsKW + 2u];
        int b0_2 = B_packed[(0u * k16Count + k16 + 1u) * 32u + lane];
        int b1_2 = B_packed[(1u * k16Count + k16 + 1u) * 32u + lane];
        acc0 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_2, true, b0_2, acc0, false);
        acc1 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_2, true, b1_2, acc1, false);
        acc2 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_2, true, b0_2, acc2, false);
        acc3 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_2, true, b1_2, acc3, false);

        float sb0 = scaleB_g32[(size_t)g * 32u + cCol0], sb1 = scaleB_g32[(size_t)g * 32u + cCol1];
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            float sa0 = ldsSa[cRow0 + (unsigned int)r], sa1 = ldsSa[cRow1 + (unsigned int)r];
            facc0[r] += (float)acc0[r] * sa0 * sb0;
            facc1[r] += (float)acc1[r] * sa0 * sb1;
            facc2[r] += (float)acc2[r] * sa1 * sb0;
            facc3[r] += (float)acc3[r] * sa1 * sb1;
        }
        __builtin_amdgcn_s_barrier();
    }
    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        size_t rr0 = (size_t)by + cRow0 + (unsigned int)r, rr1 = (size_t)by + cRow1 + (unsigned int)r;
        if (rr0 < M) { C[rr0 * 32u + cCol0] = facc0[r]; C[rr0 * 32u + cCol1] = facc1[r]; }
        if (rr1 < M) { C[rr1 * 32u + cCol0] = facc2[r]; C[rr1 * 32u + cCol1] = facc3[r]; }
    }
}

extern "C" __global__ void vit_gather_grid_f32(
    const float* __restrict__ inF32,
    float* __restrict__ outF32,
    unsigned int w64,
    unsigned int h64,
    unsigned int vw,
    unsigned int vh,
    unsigned int inverse)
{
    size_t idx = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    unsigned int tokens = vw * vh;
    if (idx >= (size_t)tokens * 1024u) return;
    unsigned int t = (unsigned int)(idx >> 10);
    unsigned int c = (unsigned int)(idx & 1023u);
    unsigned int raster = (t & ~15u) | ((t & 1u) << 3) | ((t & 14u) >> 1);
    unsigned int ch = (c & ~31u) | ((c & 1u) << 1) | ((c & 2u) >> 1) | ((c & 4u) << 2) | ((c & 24u) >> 1);
    unsigned int gx = raster % vw;
    unsigned int gy = raster / vw;
    if (inverse == 0u) {
        outF32[idx] = (gx < w64 && gy < h64) ? inF32[((size_t)gy * w64 + gx) * 1024u + ch] : 0.0f;
    } else {
        if (gx < w64 && gy < h64) outF32[((size_t)gy * w64 + gx) * 1024u + ch] = inF32[idx];
    }
}

extern "C" __global__ void collect_act_absmax_f32(
    const float* __restrict__ inF32,
    unsigned int* __restrict__ outAbsMaxU32,
    unsigned int M,
    unsigned int K,
    unsigned int mode)
{
    size_t idx = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    size_t total = (size_t)M * K;
    if (idx >= total) return;
    float v = inF32[idx];
    if (mode == 0u) v = ffn_act(v);
    unsigned int mag = __builtin_bit_cast(unsigned int, d_fabs(v));
    unsigned int k = (unsigned int)(idx % K);
    __atomic_fetch_max(&outAbsMaxU32[k], mag, __ATOMIC_RELAXED);
}

extern "C" __global__ void gemm_int4_w4a4_g32_32x32(
    const unsigned int* __restrict__ A,
    const int* __restrict__ B_packed,
    float* __restrict__ C,
    const float* __restrict__ scaleA_g32,
    const float* __restrict__ scaleB_g32,
    unsigned int M,
    unsigned int N,
    unsigned int K)
{
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int wgX = __builtin_amdgcn_workgroup_id_x();
    unsigned int wgY = __builtin_amdgcn_workgroup_id_z() * 32768u + __builtin_amdgcn_workgroup_id_y();
    unsigned int bx = wgX * 32u, by = wgY * 32u;
    if (by >= M || bx >= N) return;

    unsigned int sg = tid >> 5, lane = tid & 31u;
    __shared__ unsigned int ldsA[32][5];
    __shared__ float ldsSa[32];
    f32x8 facc0 = {0,0,0,0,0,0,0,0}, facc1 = {0,0,0,0,0,0,0,0};

    unsigned int kWords = K >> 3, k16Count = K >> 4;
    unsigned int aRow0 = tid >> 2, aColW = tid & 3u, aRow1 = aRow0 + 16u;
    unsigned int nTile0 = bx >> 4, nTile1 = nTile0 + 1u;
    unsigned int ldsRow = sg * 16u + (lane & 15u), ldsKW = lane >> 4;
    unsigned int cCol0 = bx + (lane & 15u), cCol1 = cCol0 + 16u;
    unsigned int cRowBase = sg * 16u + (lane >> 4) * 8u;

    for (unsigned int k = 0; k < K; k += 32u) {
        unsigned int kw = k >> 3, g = k >> 5;
        unsigned int gRow0 = by + aRow0, gRow1 = by + aRow1;
        ldsA[aRow0][aColW] = (gRow0 < M) ? A[(size_t)gRow0 * kWords + kw + aColW] : 0u;
        ldsA[aRow1][aColW] = (gRow1 < M) ? A[(size_t)gRow1 * kWords + kw + aColW] : 0u;
        if (tid < 32u) {
            unsigned int gr = by + tid;
            ldsSa[tid] = (gr < M) ? scaleA_g32[(size_t)g * M + gr] : 0.0f;
        }
        __builtin_amdgcn_s_barrier();

        unsigned int k16 = k >> 4;
        int a0 = (int)ldsA[ldsRow][ldsKW], a1 = (int)ldsA[ldsRow][ldsKW + 2u];
        int b0 = B_packed[(nTile0 * k16Count + k16) * 32u + lane];
        int b1 = B_packed[(nTile1 * k16Count + k16) * 32u + lane];
        int b0_2 = B_packed[(nTile0 * k16Count + k16 + 1u) * 32u + lane];
        int b1_2 = B_packed[(nTile1 * k16Count + k16 + 1u) * 32u + lane];

        i32x8 acc0 = {0,0,0,0,0,0,0,0}, acc1 = {0,0,0,0,0,0,0,0};
        acc0 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b0, acc0, false);
        acc1 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b1, acc1, false);
        acc0 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b0_2, acc0, false);
        acc1 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b1_2, acc1, false);

        float sb0 = (cCol0 < N) ? scaleB_g32[(size_t)g * N + cCol0] : 0.0f;
        float sb1 = (cCol1 < N) ? scaleB_g32[(size_t)g * N + cCol1] : 0.0f;
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            float sa = ldsSa[cRowBase + (unsigned int)r];
            facc0[r] += (float)acc0[r] * sa * sb0;
            facc1[r] += (float)acc1[r] * sa * sb1;
        }
        __builtin_amdgcn_s_barrier();
    }
    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        size_t rr = (size_t)by + cRowBase + (unsigned int)r;
        if (rr < M) { if (cCol0 < N) C[rr * N + cCol0] = facc0[r]; if (cCol1 < N) C[rr * N + cCol1] = facc1[r]; }
    }
}

extern "C" __global__ void mse_sum_f32(
    const float* __restrict__ refF32,
    const float* __restrict__ candF32,
    float* __restrict__ outPartial,
    unsigned int count)
{
    size_t idx = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    float err = 0.0f;
    if (idx < count) {
        float d = refF32[idx] - candF32[idx];
        err = d * d;
    }
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int lane = tid & 31u;
    #pragma unroll
    for (unsigned int off = 16u; off >= 1u; off >>= 1u) {
        int o = __builtin_amdgcn_ds_bpermute((int)((lane ^ off) << 2), __builtin_bit_cast(int, err));
        err += __builtin_bit_cast(float, o);
    }
    __shared__ float sW[8];
    if (lane == 0u) sW[tid >> 5] = err;
    __builtin_amdgcn_s_barrier();
    if (tid == 0u) {
        float t = 0.0f;
        for (int i = 0; i < 8; ++i) t += sW[i];
        outPartial[__builtin_amdgcn_workgroup_id_x()] = t;
    }
}

extern "C" __global__ void vit_gather_f32(
    const float* __restrict__ inF32,
    float* __restrict__ outF32,
    unsigned int tokens,
    unsigned int inverse)
{
    size_t idx = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    unsigned int padTok = (tokens + 15u) & ~15u;
    if (idx >= (size_t)padTok * 1024u) return;
    unsigned int t = (unsigned int)(idx >> 10);
    unsigned int c = (unsigned int)(idx & 1023u);
    unsigned int raster = (t & ~15u) | ((t & 1u) << 3) | ((t & 14u) >> 1);
    unsigned int ch = (c & ~31u) | ((c & 1u) << 1) | ((c & 2u) >> 1) | ((c & 4u) << 2) | ((c & 24u) >> 1);
    if (inverse == 0u) {
        outF32[idx] = (raster < tokens) ? inF32[(size_t)raster * 1024u + ch] : 0.0f;
    } else {
        if (raster < tokens) outF32[(size_t)raster * 1024u + ch] = inF32[idx];
    }
}

// ---------------------------------------------------------------------------
// 7. Prefix embed & Spatial Ops
// ---------------------------------------------------------------------------
__device__ __attribute__((always_inline)) static unsigned int pcg_u(unsigned int s) {
    unsigned int w = ((s >> ((s >> 28u) + 4u)) ^ s) * 0x108ef2d9u;
    return (w >> 22u) ^ w;
}
__device__ __attribute__((always_inline)) static float pcg_uniform(unsigned int s) {
    unsigned int w = ((s >> ((s >> 28u) + 4u)) ^ s) * 0x108ef2d9u;
    return (float)(((w >> 30u) ^ (w >> 8u)) + 1u) * 5.9604644775390625e-8f;
}

extern "C" __global__ void prefix_embed_f32(
    const float* __restrict__ rgba,
    const float* __restrict__ wMat,
    float* __restrict__ out,
    unsigned int W,
    unsigned int H,
    unsigned int seed)
{
    size_t p = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    size_t pixels = (size_t)W * H;
    if (p >= pixels) return;
    unsigned int x = (unsigned int)(p % W);
    unsigned int y = (unsigned int)(p / W);

    unsigned int h = pcg_u((x * 0x8da6b343u) ^ (y * 0xd8163841u) ^ (seed * 0x9e3779b9u) ^ 0x243f6a88u);
    float a = pcg_uniform(h * 0xcaa5b80du + 0x21dd796bu);
    float b = pcg_uniform(h * 0x2c9277b5u + 0xac564b05u);
    float c = pcg_uniform(h * 0x83232c31u + 0x3463e0acu);
    float d = pcg_uniform(h * 0xfa6dc5f9u + 0x4712a88eu);
    float r0 = __builtin_sqrtf(-2.0f * __builtin_log2f(a) * 0.69314718f);
    float r1 = __builtin_sqrtf(-2.0f * __builtin_log2f(b) * 0.69314718f);
    float ct = 6.283185307179586f * c;
    float dt = 6.283185307179586f * d;
    float g0 = r0 * __builtin_cosf(ct);
    float g1 = r1 * __builtin_cosf(dt);
    float g2 = r1 * __builtin_sinf(dt);

    float red   = (rgba[p * 4u + 0u] - 0.5f) * 0.125f;
    float green = (rgba[p * 4u + 1u] - 0.5f) * 0.125f;
    float blue  = (rgba[p * 4u + 2u] - 0.5f) * 0.125f;

    float f[16];
    f[0] = g1; f[1] = g2; f[2] = green; f[3] = blue;
    f[4] = g0; f[5] = 1.0f; f[6] = 0.0078125f; f[7] = 1.0f;
    f[8] = red; f[9] = green; f[10] = 1.0f; f[11] = 1.0f;
    f[12] = blue; f[13] = red; f[14] = 1.0f; f[15] = 0.0f;

    float* o = out + p * 32u;
    for (int col = 0; col < 32; ++col) {
        float acc = 0.0f;
        const float* w = wMat + col * 16;
        #pragma unroll
        for (int k = 0; k < 16; ++k) acc += f[k] * w[k];
        o[col] = acc;
    }
}

extern "C" __global__ void spatial_ops_f32(
    const float* __restrict__ bufA,
    const float* __restrict__ bufB,
    const float* __restrict__ bufS,
    float* __restrict__ bufOut,
    const float* __restrict__ bufRGBA,
    float* __restrict__ bufRGB,
    unsigned int mode,
    unsigned int w,
    unsigned int h,
    unsigned int ww,
    unsigned int hh,
    unsigned int sx,
    unsigned int sy,
    unsigned int C,
    unsigned int scaleOff)
{
    using f4 = float __attribute__((ext_vector_type(4)));
    size_t idx = (size_t)__builtin_amdgcn_workgroup_id_x() * 256u + __builtin_amdgcn_workitem_id_x();
    if (mode == 5u) {
        size_t pixels = (size_t)w * h;
        if (idx >= pixels) return;
        for (unsigned int ch = 0u; ch < 3u; ++ch) {
            float acc = 0.0f;
            const float* a = bufA + idx * 32u;
            const float* s = bufS + scaleOff + ch * 32u;
            #pragma unroll
            for (unsigned int k = 0u; k < 32u; ++k) acc += a[k] * s[k];
            float outVal = acc * 0.25f + bufRGBA[idx * 4u + ch];
            bufRGB[idx * 3u + ch] = outVal < 0.0f ? 0.0f : (outVal > 1.0f ? 1.0f : outVal);
        }
        return;
    }
    unsigned int C4 = C >> 2;
    const f4* a4 = (const f4*)bufA;
    const f4* b4 = (const f4*)bufB;
    const f4* s4 = (const f4*)bufS;
    f4* o4 = (f4*)bufOut;
    if (mode == 0u) {
        size_t total4 = (size_t)ww * hh * C4;
        if (idx >= total4) return;
        unsigned int u = (unsigned int)idx;
        unsigned int c4 = u % C4;
        unsigned int tok = u / C4;
        unsigned int win = tok >> 6;
        unsigned int t = tok & 63u;
        unsigned int ww3 = ww >> 3;
        unsigned int wx = (win % ww3) * 8u + (t & 7u);
        unsigned int wy = (win / ww3) * 8u + (t >> 3);
        if (wx < sx || wy < sy || wx >= sx + w || wy >= sy + h) {
            o4[idx] = (f4){0.0f, 0.0f, 0.0f, 0.0f};
            return;
        }
        unsigned int rx = wx - sx, ry = wy - sy;
        o4[idx] = a4[((size_t)(scaleOff + ry) * w + rx) * C4 + c4];
    } else if (mode == 1u) {
        size_t total4 = (size_t)w * h * C4;
        if (idx >= total4) return;
        unsigned int u = (unsigned int)idx;
        unsigned int c4 = u % C4;
        unsigned int p = u / C4;
        unsigned int rx = p % w, ry = p / w;
        unsigned int wx = rx + sx, wy = ry + sy;
        unsigned int win = (wy >> 3) * (ww >> 3) + (wx >> 3);
        unsigned int t = (wy & 7u) * 8u + (wx & 7u);
        o4[((size_t)(scaleOff + ry) * w + rx) * C4 + c4] = a4[((size_t)win * 64u + t) * C4 + c4];
    } else if (mode == 2u) {
        size_t total4 = (size_t)w * h * C4;
        if (idx >= total4) return;
        unsigned int u = (unsigned int)idx;
        unsigned int c4 = u % C4;
        unsigned int p = u / C4;
        unsigned int ix = (p % w) * 2u, iy = (p / w) * 2u;
        f4 s = a4[((size_t)iy * ww + ix) * C4 + c4]
             + a4[((size_t)iy * ww + ix + 1u) * C4 + c4]
             + a4[((size_t)(iy + 1u) * ww + ix) * C4 + c4]
             + a4[((size_t)(iy + 1u) * ww + ix + 1u) * C4 + c4];
        o4[idx] = s * 0.25f;
    } else if (mode == 3u) {
        size_t total4 = (size_t)w * h * C4;
        if (idx >= total4) return;
        unsigned int u = (unsigned int)idx;
        unsigned int c4 = u % C4;
        unsigned int p = u / C4;
        unsigned int ox = p % w, oy = p / w;
        unsigned int ix = (ox >> 1) < ww ? (ox >> 1) : (ww - 1u);
        unsigned int iy = (oy >> 1) < hh ? (oy >> 1) : (hh - 1u);
        f4 up = a4[((size_t)iy * ww + ix) * C4 + c4];
        f4 sk = b4[idx] * s4[(scaleOff >> 2) + c4];
        o4[idx] = up + sk;
    } else if (mode == 4u) {
        size_t total4 = (size_t)w * h * 8u;
        if (idx >= total4) return;
        unsigned int c4 = (unsigned int)(idx & 7u);
        unsigned int sc4 = scaleOff >> 2;
        o4[idx] = a4[idx] * s4[sc4 + c4] + b4[idx] * s4[sc4 + 8u + c4];
    } else if (mode == 6u) {
        size_t total4 = (size_t)w * h * 8u;
        if (idx >= total4) return;
        unsigned int c4 = (unsigned int)(idx & 7u);
        size_t p = idx >> 3;
        unsigned int ox = (unsigned int)(p % w), oy = (unsigned int)(p / w);
        unsigned int ix = (ox >> 1) < ww ? (ox >> 1) : (ww - 1u);
        unsigned int iy = (oy >> 1) < hh ? (oy >> 1) : (hh - 1u);
        f4 up = a4[((size_t)iy * ww + ix) * 8u + c4];
        unsigned int sc4 = scaleOff >> 2;
        o4[idx] = up * s4[sc4 + c4] + b4[idx] * s4[sc4 + 8u + c4];
    }
}
