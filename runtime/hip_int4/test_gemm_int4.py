import subprocess, pathlib, ctypes, os, time
import numpy as np

HERE = pathlib.Path(r'D:\AI_Claude\DLSS5-Overlay\runtime\hip_int4')
OUT_DIR = pathlib.Path(r'D:\AI_Claude\DLSS5-Overlay\bin\runtime\hip_int4')
OUT_DIR.mkdir(parents=True, exist_ok=True)
HSACO = OUT_DIR / 'gemm_int4_gfx12.hsaco'

subprocess.run([
    r'C:\Program Files\AMD\ROCm\7.1\bin\clang++.exe',
    '-x', 'hip', '--cuda-device-only', '--offload-arch=gfx1201',
    '-nogpuinc', '-nogpulib', '-fshort-wchar', '-O3',
    str(HERE / 'gemm_int4_gfx12.hip'), '-o', str(HSACO)
], check=True)
print('Compiled:', HSACO, HSACO.stat().st_size, 'bytes')

os.add_dll_directory(r'C:\Program Files\AMD\ROCm\7.1\bin')
hip = ctypes.CDLL(r'C:\Program Files\AMD\ROCm\7.1\bin\amdhip64_7.dll')
hip.hipInit(0); hip.hipSetDevice(0)
mod = ctypes.c_void_p(); fn = ctypes.c_void_p()
assert hip.hipModuleLoad(ctypes.byref(mod), str(HSACO).encode()) == 0
assert hip.hipModuleGetFunction(ctypes.byref(fn), mod, b'gemm_int4_64x64') == 0

def pack_a_int4(A_i4):
    # A_i4: [M, K] int8 in [-8, 7]
    M, K = A_i4.shape
    u = (A_i4.astype(np.int32) & 0xF).reshape(M, K // 8, 8)
    packed = np.zeros((M, K // 8), dtype=np.uint32)
    for b in range(8):
        packed |= (u[:, :, b].astype(np.uint32) << (4 * b))
    return packed

def pack_b_int4(B_i4):
    # B_i4: [K, N] int8 in [-8, 7] -> [N/16, K/16, 32] int32
    K, N = B_i4.shape
    # lane 0..15: k=0..7, lane 16..31: k=8..15; col = lane % 16
    B_t = B_i4.reshape(K // 16, 2, 8, N // 16, 16) # [k16, khalf, 8, n16, 16]
    B_t = B_t.transpose(3, 0, 1, 4, 2) # [n16, k16, 2, 16, 8]
    u = (B_t.astype(np.int32) & 0xF)
    packed = np.zeros((N // 16, K // 16, 2, 16), dtype=np.uint32)
    for b in range(8):
        packed |= (u[:, :, :, :, b].astype(np.uint32) << (4 * b))
    return packed.reshape(N // 16, K // 16, 32).view(np.int32)

# Correctness test 128x128x64
M, N, K = 128, 128, 64
rng = np.random.default_rng(42)
A_i4 = rng.integers(-7, 8, size=(M, K), dtype=np.int8)
B_i4 = rng.integers(-7, 8, size=(K, N), dtype=np.int8)
sA = rng.uniform(0.1, 1.0, size=(M,)).astype(np.float32)
sB = rng.uniform(0.1, 1.0, size=(N,)).astype(np.float32)

ref = (A_i4.astype(np.int32) @ B_i4.astype(np.int32)).astype(np.float32) * sA[:, None] * sB[None, :]
Ap = pack_a_int4(A_i4)
Bp = pack_b_int4(B_i4)

hip.hipMemcpy.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
hip.hipMalloc.argtypes = [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t]
hip.hipFree.argtypes = [ctypes.c_void_p]

def alloc_copy(arr):
    p = ctypes.c_void_p()
    hip.hipMalloc(ctypes.byref(p), arr.nbytes)
    hip.hipMemcpy(p, ctypes.c_void_p(arr.ctypes.data), arr.nbytes, 1)
    return p

dA = alloc_copy(Ap); dB = alloc_copy(Bp)
dC = ctypes.c_void_p(); hip.hipMalloc(ctypes.byref(dC), M * N * 4)
dsA = alloc_copy(sA); dsB = alloc_copy(sB)
cM, cN, cK = ctypes.c_uint32(M), ctypes.c_uint32(N), ctypes.c_uint32(K)
args = (ctypes.c_void_p * 8)(
    ctypes.addressof(dA), ctypes.addressof(dB), ctypes.addressof(dC),
    ctypes.addressof(dsA), ctypes.addressof(dsB),
    ctypes.addressof(cM), ctypes.addressof(cN), ctypes.addressof(cK)
)
res = hip.hipModuleLaunchKernel(fn, N//64, M//64, 1, 128, 1, 1, 0, None, args, None)
hip.hipDeviceSynchronize()
out = np.empty((M, N), dtype=np.float32)
hip.hipMemcpy(ctypes.c_void_p(out.ctypes.data), dC, out.nbytes, 2)
err = np.max(np.abs(out - ref))
print(f'Correctness 128x128x64: launch={res} max_err={err:.6f}')
for p in (dA, dB, dC, dsA, dsB): hip.hipFree(p)

# Benchmark 2048x4096x1024
M, N, K = 2048, 4096, 1024
Ap = np.zeros((M, K//8), dtype=np.uint32)
Bp = np.zeros((N//16, K//16, 32), dtype=np.int32)
sA = np.ones((M,), dtype=np.float32); sB = np.ones((N,), dtype=np.float32)
dA = alloc_copy(Ap); dB = alloc_copy(Bp)
dC = ctypes.c_void_p(); hip.hipMalloc(ctypes.byref(dC), M * N * 4)
dsA = alloc_copy(sA); dsB = alloc_copy(sB)
cM, cN, cK = ctypes.c_uint32(M), ctypes.c_uint32(N), ctypes.c_uint32(K)
args = (ctypes.c_void_p * 8)(
    ctypes.addressof(dA), ctypes.addressof(dB), ctypes.addressof(dC),
    ctypes.addressof(dsA), ctypes.addressof(dsB),
    ctypes.addressof(cM), ctypes.addressof(cN), ctypes.addressof(cK)
)
for _ in range(5):
    hip.hipModuleLaunchKernel(fn, N//64, M//64, 1, 128, 1, 1, 0, None, args, None)
hip.hipDeviceSynchronize()
t0 = time.perf_counter()
for _ in range(50):
    hip.hipModuleLaunchKernel(fn, N//64, M//64, 1, 128, 1, 1, 0, None, args, None)
hip.hipDeviceSynchronize()
dt = (time.perf_counter() - t0) / 50.0
tops = (2.0 * M * N * K) / dt / 1e12
print(f'Benchmark 2048x4096x1024: {dt*1000:.3f} ms | {tops:.2f} TOPS (INT4 WMMA)')
for p in (dA, dB, dC, dsA, dsB): hip.hipFree(p)
