#include "vk_device.h"
#include <cstring>
#include <cstdio>

namespace vkfp8 {

bool VkCtx::InitFromD3D12(ID3D12Device* d3d) {
    if (!d3d) return false;
    LUID targetLuid = d3d->GetAdapterLuid();

    const char* instExts[] = {
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
    };
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "DLSS5VulkanFP8";
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 3;
    ici.ppEnabledExtensionNames = instExts;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return false;

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(inst, &count, nullptr);
    if (!count) return false;
    std::vector<VkPhysicalDevice> pds(count);
    vkEnumeratePhysicalDevices(inst, &count, pds.data());

    for (auto cand : pds) {
        VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
        vkGetPhysicalDeviceProperties2(cand, &p2);
        if (idp.deviceLUIDValid && std::memcmp(idp.deviceLUID, &targetLuid, sizeof(LUID)) == 0) {
            pd = cand;
            deviceName = p2.properties.deviceName;
            timestampPeriod = p2.properties.limits.timestampPeriod;
            break;
        }
    }
    if (pd == VK_NULL_HANDLE) return false;

    uint32_t qfc = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfc);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfc, qfs.data());
    qf = UINT32_MAX;
    for (uint32_t i = 0; i < qfc; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            qf = i; break;
        }
    }
    if (qf == UINT32_MAX) {
        for (uint32_t i = 0; i < qfc; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qf = i; break; }
        }
    }
    if (qf == UINT32_MAX) return false;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    dqci.queueFamilyIndex = qf;
    dqci.queueCount = 1;
    dqci.pQueuePriorities = &prio;

    const char* devExts[] = {
        VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
        VK_EXT_SHADER_FLOAT8_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
    };

    VkPhysicalDeviceShaderFloat8FeaturesEXT f8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    f8.shaderFloat8 = VK_TRUE;
    f8.shaderFloat8CooperativeMatrix = VK_TRUE;

    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, &f8};
    cm.cooperativeMatrix = VK_TRUE;

    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &cm};
    v12.shaderFloat16 = VK_TRUE;
    v12.shaderInt8 = VK_TRUE;
    v12.storageBuffer8BitAccess = VK_TRUE;
    v12.vulkanMemoryModel = VK_TRUE;
    v12.timelineSemaphore = VK_TRUE;

    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &v12};
    v13.synchronization2 = VK_TRUE;
    v13.subgroupSizeControl = VK_TRUE;
    v13.computeFullSubgroups = VK_TRUE;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dqci;
    dci.enabledExtensionCount = 4;
    dci.ppEnabledExtensionNames = devExts;
    if (vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) return false;

    fp8Supported = true;
    vkGetDeviceQueue(dev, qf, 0, &queue);
    pfnGetMemWin32 = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
        vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR"));
    pfnImportSemWin32 = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
        vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR"));

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = qf;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vkCreateCommandPool(dev, &cpci, nullptr, &cmdPool) != VK_SUCCESS) return false;

    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16384};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 4096;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &dps;
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    if (vkCreateDescriptorPool(dev, &dpci, nullptr, &descPool) != VK_SUCCESS) return false;

    return true;
}

void VkCtx::Shutdown() {
    if (dev) vkDeviceWaitIdle(dev);
    if (descPool) { vkDestroyDescriptorPool(dev, descPool, nullptr); descPool = VK_NULL_HANDLE; }
    if (cmdPool) { vkDestroyCommandPool(dev, cmdPool, nullptr); cmdPool = VK_NULL_HANDLE; }
    if (dev) { vkDestroyDevice(dev, nullptr); dev = VK_NULL_HANDLE; }
    if (inst) { vkDestroyInstance(inst, nullptr); inst = VK_NULL_HANDLE; }
}

uint32_t VkCtx::FindMemType(uint32_t bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    return UINT32_MAX;
}

bool VkCtx::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags memFlags, VkBuf& out) const {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(dev, &bci, nullptr, &out.buf) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(dev, out.buf, &mr);
    uint32_t mt = FindMemType(mr.memoryTypeBits, memFlags);
    if (mt == UINT32_MAX) { vkDestroyBuffer(dev, out.buf, nullptr); out.buf = VK_NULL_HANDLE; return false; }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(dev, &mai, nullptr, &out.mem) != VK_SUCCESS) {
        vkDestroyBuffer(dev, out.buf, nullptr); out.buf = VK_NULL_HANDLE; return false;
    }
    if (vkBindBufferMemory(dev, out.buf, out.mem, 0) != VK_SUCCESS) {
        DestroyBuffer(out); return false;
    }
    out.size = size;
    if (memFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        vkMapMemory(dev, out.mem, 0, size, 0, &out.mapped);
    return true;
}

void VkCtx::DestroyBuffer(VkBuf& b) const {
    if (b.mapped) { vkUnmapMemory(dev, b.mem); b.mapped = nullptr; }
    if (b.buf) { vkDestroyBuffer(dev, b.buf, nullptr); b.buf = VK_NULL_HANDLE; }
    if (b.mem) { vkFreeMemory(dev, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
    b.size = 0;
}

bool VkCtx::ImportD3D12SharedBuffer(HANDLE handle, VkDeviceSize size, VkBuf& out) const {
    if (!pfnGetMemWin32) return false;
    VkExternalMemoryBufferCreateInfo embci{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    embci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &embci};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(dev, &bci, nullptr, &out.buf) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(dev, out.buf, &mr);

    VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    if (pfnGetMemWin32(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, handle, &hprops) != VK_SUCCESS) {
        vkDestroyBuffer(dev, out.buf, nullptr); out.buf = VK_NULL_HANDLE; return false;
    }
    uint32_t mt = FindMemType(mr.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) mt = FindMemType(mr.memoryTypeBits & hprops.memoryTypeBits, 0);
    if (mt == UINT32_MAX) { vkDestroyBuffer(dev, out.buf, nullptr); out.buf = VK_NULL_HANDLE; return false; }

    VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dai.buffer = out.buf;

    VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
    imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    imi.handle = handle;

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(dev, &mai, nullptr, &out.mem) != VK_SUCCESS) {
        vkDestroyBuffer(dev, out.buf, nullptr); out.buf = VK_NULL_HANDLE; return false;
    }
    if (vkBindBufferMemory(dev, out.buf, out.mem, 0) != VK_SUCCESS) {
        DestroyBuffer(out); return false;
    }
    out.size = size;
    return true;
}

bool VkCtx::ImportD3D12Fence(HANDLE fenceHandle, VkSemaphore& outSem) const {
    if (!pfnImportSemWin32) return false;
    VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
    if (vkCreateSemaphore(dev, &sci, nullptr, &outSem) != VK_SUCCESS) return false;

    VkImportSemaphoreWin32HandleInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    isi.semaphore = outSem;
    isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    isi.handle = fenceHandle;
    if (pfnImportSemWin32(dev, &isi) != VK_SUCCESS) {
        vkDestroySemaphore(dev, outSem, nullptr); outSem = VK_NULL_HANDLE; return false;
    }
    return true;
}

} // namespace vkfp8
