#pragma once
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <d3d12.h>
#include <vulkan/vulkan.h>
#include <cstdint>
#include <string>
#include <vector>

namespace vkfp8 {

struct VkBuf {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* mapped = nullptr;
};

struct VkCtx {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t qf = 0;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    float timestampPeriod = 1.0f;
    std::string deviceName;
    bool fp8Supported = false;

    PFN_vkGetMemoryWin32HandlePropertiesKHR pfnGetMemWin32 = nullptr;
    PFN_vkImportSemaphoreWin32HandleKHR pfnImportSemWin32 = nullptr;

    bool InitFromD3D12(ID3D12Device* d3d);
    void Shutdown();

    uint32_t FindMemType(uint32_t bits, VkMemoryPropertyFlags flags) const;
    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags memFlags, VkBuf& out) const;
    void DestroyBuffer(VkBuf& b) const;

    bool ImportD3D12SharedBuffer(HANDLE handle, VkDeviceSize size, VkBuf& out) const;
    bool ImportD3D12Fence(HANDLE fenceHandle, VkSemaphore& outSem) const;
};

} // namespace vkfp8
