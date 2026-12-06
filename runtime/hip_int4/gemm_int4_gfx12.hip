#define __global__ __attribute__((global))
#define __shared__ __attribute__((shared))

using i32x8 = int __attribute__((ext_vector_type(8)));

// Native RDNA 4 (gfx1201) INT4 WMMA GEMM: C[M, N] = (A_int4[M, K] * B_packed[N/16, K/16, 32]) * scaleA[M] * scaleB[N]
// Block: 128 threads = 4 Wave32 subgroups (2x2 tiles of 32x32 -> 64x64 output tile)
// K must be a multiple of 32.
extern "C" __global__ void gemm_int4_64x64(
    const unsigned int* __restrict__ A,
    const int* __restrict__ B_packed,
    float* __restrict__ C,
    const float* __restrict__ scaleA,
    const float* __restrict__ scaleB,
    unsigned int M,
    unsigned int N,
    unsigned int K)
{
    unsigned int tid = __builtin_amdgcn_workitem_id_x();
    unsigned int wgX = __builtin_amdgcn_workgroup_id_x();
    unsigned int wgY = __builtin_amdgcn_workgroup_id_y();

    unsigned int sg = tid >> 5;
    unsigned int lane = tid & 31u;
    unsigned int sgX = sg & 1u;
    unsigned int sgY = sg >> 1;

    unsigned int bx = wgX * 64u;
    unsigned int by = wgY * 64u;

    __shared__ unsigned int ldsA[64][5]; // 64 rows x 4 uint32 (32 int4) + 1 pad

    i32x8 acc00 = {0,0,0,0,0,0,0,0};
    i32x8 acc01 = {0,0,0,0,0,0,0,0};
    i32x8 acc10 = {0,0,0,0,0,0,0,0};
    i32x8 acc11 = {0,0,0,0,0,0,0,0};

    unsigned int kWords = K >> 3;
    unsigned int k16Count = K >> 4;

    // Cooperative load mapping for A: 128 threads load 64x4 = 256 uint32 (2 per thread)
    unsigned int aRow0 = tid >> 2;          // 0..31
    unsigned int aColW = tid & 3u;          // 0..3
    unsigned int aRow1 = aRow0 + 32u;       // 32..63

    unsigned int nTile0 = (bx + sgX * 32u) >> 4;
    unsigned int nTile1 = nTile0 + 1u;

    unsigned int ldsRowBase0 = sgY * 32u + (lane & 15u);
    unsigned int ldsRowBase1 = ldsRowBase0 + 16u;
    unsigned int ldsKWord = lane >> 4; // 0 or 1

    for (unsigned int k = 0; k < K; k += 32u) {
        unsigned int kw = k >> 3;
        unsigned int gRow0 = by + aRow0;
        unsigned int gRow1 = by + aRow1;
        ldsA[aRow0][aColW] = (gRow0 < M) ? A[gRow0 * kWords + kw + aColW] : 0u;
        ldsA[aRow1][aColW] = (gRow1 < M) ? A[gRow1 * kWords + kw + aColW] : 0u;

        __builtin_amdgcn_s_barrier();

        unsigned int k16 = k >> 4;

        // k_sub = 0 (first 16)
        int a0 = (int)ldsA[ldsRowBase0][ldsKWord];
        int a1 = (int)ldsA[ldsRowBase1][ldsKWord];
        int b0 = B_packed[(nTile0 * k16Count + k16) * 32u + lane];
        int b1 = B_packed[(nTile1 * k16Count + k16) * 32u + lane];

        acc00 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b0, acc00, false);
        acc01 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0, true, b1, acc01, false);
        acc10 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b0, acc10, false);
        acc11 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1, true, b1, acc11, false);

        // k_sub = 1 (second 16)
        int a0_2 = (int)ldsA[ldsRowBase0][ldsKWord + 2u];
        int a1_2 = (int)ldsA[ldsRowBase1][ldsKWord + 2u];
        int b0_2 = B_packed[(nTile0 * k16Count + k16 + 1u) * 32u + lane];
        int b1_2 = B_packed[(nTile1 * k16Count + k16 + 1u) * 32u + lane];

        acc00 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_2, true, b0_2, acc00, false);
        acc01 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a0_2, true, b1_2, acc01, false);
        acc10 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_2, true, b0_2, acc10, false);
        acc11 = __builtin_amdgcn_wmma_i32_16x16x16_iu4_w32_gfx12(true, a1_2, true, b1_2, acc11, false);

        __builtin_amdgcn_s_barrier();
    }

    unsigned int cCol0 = bx + sgX * 32u + (lane & 15u);
    unsigned int cCol1 = cCol0 + 16u;
    unsigned int cRowBase0 = by + sgY * 32u + (lane >> 4) * 8u;
    unsigned int cRowBase1 = cRowBase0 + 16u;

    float sb0 = (cCol0 < N) ? scaleB[cCol0] : 0.0f;
    float sb1 = (cCol1 < N) ? scaleB[cCol1] : 0.0f;

    for (int r = 0; r < 8; ++r) {
        unsigned int rr0 = cRowBase0 + (unsigned int)r;
        unsigned int rr1 = cRowBase1 + (unsigned int)r;
        if (rr0 < M) {
            float sa0 = scaleA[rr0];
            if (cCol0 < N) C[rr0 * N + cCol0] = (float)acc00[r] * sa0 * sb0;
            if (cCol1 < N) C[rr0 * N + cCol1] = (float)acc01[r] * sa0 * sb1;
        }
        if (rr1 < M) {
            float sa1 = scaleA[rr1];
            if (cCol0 < N) C[rr1 * N + cCol0] = (float)acc10[r] * sa1 * sb0;
            if (cCol1 < N) C[rr1 * N + cCol1] = (float)acc11[r] * sa1 * sb1;
        }
    }
}
