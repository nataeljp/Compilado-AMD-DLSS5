#include <ncnn/net.h>
#include <ncnn/gpu.h>
#include <chrono>
#include <cstdio>
#include <vector>

int main() {
    if (ncnn::create_gpu_instance() != 0) {
        std::printf("create_gpu_instance failed\n");
        return 1;
    }
    int gpuCount = ncnn::get_gpu_count();
    std::printf("NCNN Vulkan GPUs: %d\n", gpuCount);
    for (int i = 0; i < gpuCount; ++i)
        std::printf("  [%d] %s\n", i, ncnn::get_gpu_info(i).device_name());
    std::fflush(stdout);

    ncnn::Net net;
    net.opt.use_vulkan_compute = true;
    net.opt.use_fp16_packed = true;
    net.opt.use_fp16_storage = true;
    net.opt.use_fp16_arithmetic = true;
    net.opt.use_cooperative_matrix = true;
    net.opt.use_winograd_convolution = true;
    net.opt.use_sgemm_convolution = true;
    net.set_vulkan_device(0);

    const char* pParam = "D:\\AI_Claude\\DLSS5-Overlay\\bin\\runtime\\ncnn\\span_opt.param";
    const char* pBin = "D:\\AI_Claude\\DLSS5-Overlay\\bin\\runtime\\ncnn\\span_opt.bin";
    int rp = net.load_param(pParam);
    int rb = net.load_model(pBin);
    if (rp != 0 || rb != 0) {
        std::printf("load_param=%d load_model=%d\n", rp, rb);
        std::fflush(stdout);
        return 2;
    }
    const char* inName = net.input_names()[0];
    const char* outName = net.output_names()[0];
    std::printf("Loaded SPAN: in=%s out=%s\n", inName, outName);
    std::fflush(stdout);

    auto bench = [&](int w, int h, int iters) {
        std::printf("bench %dx%d (GPU VkMat)...\n", w, h); std::fflush(stdout);
        ncnn::VkAllocator* blobAlloc = net.vulkan_device()->acquire_blob_allocator();
        ncnn::VkAllocator* stagAlloc = net.vulkan_device()->acquire_staging_allocator();
        ncnn::Mat inCpu(w, h, 3); inCpu.fill(0.5f);
        ncnn::VkMat outGpu;
        auto runOnce = [&]() {
            ncnn::VkCompute cmd(net.vulkan_device());
            ncnn::Extractor ex = net.create_extractor();
            ex.set_blob_vkallocator(blobAlloc);
            ex.set_workspace_vkallocator(blobAlloc);
            ex.set_staging_vkallocator(stagAlloc);
            ex.input("data", inCpu);
            ex.extract("output", outGpu, cmd);
            cmd.submit_and_wait();
        };
        for (int i = 0; i < 3; ++i) runOnce();
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < iters; ++i) runOnce();
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / iters;
        std::printf("ClearRealityV1 GPU-only %dx%d -> %dx%d: %.3f ms (%.1f FPS)\n", w, h, outGpu.w, outGpu.h, ms, 1000.0 / ms);
        std::fflush(stdout);
        net.vulkan_device()->reclaim_blob_allocator(blobAlloc);
        net.vulkan_device()->reclaim_staging_allocator(stagAlloc);
    };
    bench(480, 270, 30);  // -> 1080p
    bench(960, 540, 20);  // -> 4K

    ncnn::destroy_gpu_instance();
    return 0;
}
