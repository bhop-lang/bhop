/* Vulkan 1.1+/1.2 compute driver. Dynamically loads libvulkan.so.1 (Linux) or
 * vulkan-1.dll (Windows) at run time so compiling and running CPU code requires
 * no Vulkan headers or SDK. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void *vk_dlopen(void) { return (void *)LoadLibraryA("vulkan-1.dll"); }
static void *vk_dlsym(void *h, const char *s) { return (void *)GetProcAddress((HMODULE)h, s); }
static void vk_dlclose(void *h) { if (h) FreeLibrary((HMODULE)h); }
#else
#include <dlfcn.h>
static void *vk_dlopen(void) { return dlopen("libvulkan.so.1", RTLD_LOCAL | RTLD_NOW); }
static void *vk_dlsym(void *h, const char *s) { return dlsym(h, s); }
static void vk_dlclose(void *h) { if (h) dlclose(h); }
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "bhop_kernel_table.h"
#ifdef _WIN32
extern const BhopKernelEntry *bhop_kernel_table(size_t *);
static const BhopKernelEntry *bhop_vk_empty_table(size_t *n) { *n = 0; return NULL; }
#pragma comment(linker, "/alternatename:bhop_kernel_table=bhop_vk_empty_table")
#else
extern const BhopKernelEntry *bhop_kernel_table(size_t *) __attribute__((weak));
#endif

enum {
    VK_OK = 0,
    VK_ERR_SIZE = 1,
    VK_ERR_MISSING = 2,
    VK_ERR_UNAVAILABLE = 3,
    VK_ERR_COMPILE = 4,
    VK_ERR_MEMORY = 5,
    VK_ERR_LIMIT = 6,
    VK_ERR_OOB = 7,
    VK_ERR_CONV = 8,
    VK_ERR_ARITH = 9,
    VK_ERR_PANIC = 10,
    VK_ERR_NATIVE = 11
};

/* Minimal Vulkan 1.1 ABI types (64-bit LP64 / LLP64). */
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef int32_t  VkResult;
typedef void    *VkInstance;
typedef void    *VkPhysicalDevice;
typedef void    *VkDevice;
typedef void    *VkQueue;
typedef void    *VkCommandBuffer;
typedef uint64_t VkBuffer;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkShaderModule;
typedef uint64_t VkDescriptorSetLayout;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkPipeline;
typedef uint64_t VkPipelineCache;
typedef uint64_t VkDescriptorPool;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkCommandPool;
typedef uint64_t VkFence;
typedef uint64_t VkSemaphore;

#define VK_MAKE_VERSION(maj, min, pat) ((((uint32_t)(maj)) << 22) | (((uint32_t)(min)) << 12) | ((uint32_t)(pat)))
#define VK_WHOLE_SIZE (~(uint64_t)0)

enum {
    VK_STYPE_APPLICATION_INFO = 0,
    VK_STYPE_INSTANCE_CREATE_INFO = 1,
    VK_STYPE_DEVICE_QUEUE_CREATE_INFO = 2,
    VK_STYPE_DEVICE_CREATE_INFO = 3,
    VK_STYPE_SUBMIT_INFO = 4,
    VK_STYPE_MEMORY_ALLOCATE_INFO = 5,
    VK_STYPE_BUFFER_CREATE_INFO = 12,
    VK_STYPE_SHADER_MODULE_CREATE_INFO = 16,
    VK_STYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 18,
    VK_STYPE_COMPUTE_PIPELINE_CREATE_INFO = 29,
    VK_STYPE_PIPELINE_LAYOUT_CREATE_INFO = 30,
    VK_STYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32,
    VK_STYPE_DESCRIPTOR_POOL_CREATE_INFO = 33,
    VK_STYPE_DESCRIPTOR_SET_ALLOCATE_INFO = 34,
    VK_STYPE_WRITE_DESCRIPTOR_SET = 35,
    VK_STYPE_COMMAND_POOL_CREATE_INFO = 39,
    VK_STYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40,
    VK_STYPE_COMMAND_BUFFER_BEGIN_INFO = 42,
    VK_STYPE_MEMORY_BARRIER = 46,
    VK_STYPE_PHYSICAL_DEVICE_PROPERTIES_2 = 1000059001,
    VK_STYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES = 1000082000,
    VK_STYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES = 1000083000,
    VK_STYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES = 1000094000,
    VK_STYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES = 1000177000,
    VK_STYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES = 1000211000,
    VK_STYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES = 1000221000,
    VK_STYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES = 1000280000,
    VK_STYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR = 1000506000,
    VK_STYPE_PIPELINE_CACHE_CREATE_INFO = 17
};

enum {
    VK_QUEUE_COMPUTE_BIT = 0x00000002,
    VK_SHADER_STAGE_COMPUTE_BIT = 0x00000020,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 7,
    VK_PIPELINE_BIND_POINT_COMPUTE = 1,
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 0x00000001,
    VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x00000002,
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x00000020,
    VK_MEM_DEVICE_LOCAL_BIT = 0x00000001,
    VK_MEM_HOST_VISIBLE_BIT = 0x00000002,
    VK_MEM_HOST_COHERENT_BIT = 0x00000004,
    VK_CMD_POOL_RESET_BIT = 0x00000002,
    VK_CMD_BUF_ONE_TIME_SUBMIT_BIT = 0x00000001,
    VK_PIPELINE_STAGE_COMPUTE_BIT = 0x00000800,
    VK_ACCESS_SHADER_READ_BIT = 0x00000020,
    VK_ACCESS_SHADER_WRITE_BIT = 0x00000040,
    VK_DESC_POOL_FREE_SET_BIT = 0x00000001
};

enum {
    VK_DEV_OTHER = 0,
    VK_DEV_INTEGRATED = 1,
    VK_DEV_DISCRETE = 2,
    VK_DEV_VIRTUAL = 3,
    VK_DEV_CPU = 4
};

typedef struct {
    int32_t sType; const void *pNext;
    const char *pAppName; uint32_t appVer;
    const char *pEngineName; uint32_t engineVer;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    const VkApplicationInfo *pAppInfo;
    uint32_t layerCount; const char *const *ppLayers;
    uint32_t extCount; const char *const *ppExts;
} VkInstanceCreateInfo;

typedef struct {
    VkFlags queueFlags; uint32_t queueCount;
    uint32_t timestampValidBits; uint32_t minImageTransferGranularity[3];
} VkQueueFamilyProperties;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueFamilyIndex; uint32_t queueCount;
    const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t layerCount; const char *const *ppLayers;
    uint32_t extCount; const char *const *ppExts;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct {
    uint32_t propertyFlags; uint32_t heapIndex;
} VkMemoryType;

typedef struct {
    VkDeviceSize size; VkFlags flags;
} VkMemoryHeap;

typedef struct {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;

typedef struct {
    int32_t sType; void *pNext;
    uint32_t subgroupSize;
    VkFlags supportedStages;
    VkFlags supportedOperations;
    VkBool32 quadOperationsInAllStages;
} VkPhysicalDeviceSubgroupProperties;

typedef struct {
    int32_t sType; void *pNext;
    uint8_t props[824];
} VkPhysicalDeviceProperties2;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkDeviceSize size; VkFlags usage; uint32_t sharingMode;
    uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct {
    VkDeviceSize size; VkDeviceSize alignment; uint32_t memoryTypeBits;
} VkMemoryRequirements;

typedef struct {
    int32_t sType; const void *pNext;
    VkDeviceSize allocationSize; uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct {
    VkDeviceSize srcOffset; VkDeviceSize dstOffset; VkDeviceSize size;
} VkBufferCopy;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    size_t codeSize; const uint32_t *pCode;
} VkShaderModuleCreateInfo;

typedef struct {
    uint32_t constantID; uint32_t offset; size_t size;
} VkSpecializationMapEntry;

typedef struct {
    uint32_t mapEntryCount; const VkSpecializationMapEntry *pMapEntries;
    size_t dataSize; const void *pData;
} VkSpecializationInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkFlags stage; VkShaderModule module; const char *pName;
    const VkSpecializationInfo *pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;

typedef struct {
    uint32_t binding; uint32_t descriptorType; uint32_t descriptorCount;
    VkFlags stageFlags; const void *pImmutableSamplers;
} VkDescriptorSetLayoutBinding;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t bindingCount; const VkDescriptorSetLayoutBinding *pBindings;
} VkDescriptorSetLayoutCreateInfo;

typedef struct {
    VkFlags stageFlags; uint32_t offset; uint32_t size;
} VkPushConstantRange;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t setLayoutCount; const VkDescriptorSetLayout *pSetLayouts;
    uint32_t pushConstantRangeCount; const VkPushConstantRange *pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    VkPipelineShaderStageCreateInfo stage;
    VkPipelineLayout layout;
    VkPipeline basePipelineHandle; int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;

typedef struct {
    uint32_t type; uint32_t descriptorCount;
} VkDescriptorPoolSize;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    uint32_t maxSets; uint32_t poolSizeCount; const VkDescriptorPoolSize *pPoolSizes;
} VkDescriptorPoolCreateInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkDescriptorPool descriptorPool; uint32_t descriptorSetCount;
    const VkDescriptorSetLayout *pSetLayouts;
} VkDescriptorSetAllocateInfo;

typedef struct {
    VkBuffer buffer; VkDeviceSize offset; VkDeviceSize range;
} VkDescriptorBufferInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkDescriptorSet dstSet; uint32_t dstBinding; uint32_t dstArrayElement;
    uint32_t descriptorCount; uint32_t descriptorType;
    const void *pImageInfo; const VkDescriptorBufferInfo *pBufferInfo; const void *pTexelBufferView;
} VkWriteDescriptorSet;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkCommandPool commandPool; uint32_t level; uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef struct {
    int32_t sType; const void *pNext;
    uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores; const VkFlags *pWaitDstStageMask;
    uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount; const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;

typedef struct {
    int32_t sType; const void *pNext;
    VkFlags srcAccessMask; VkFlags dstAccessMask;
} VkMemoryBarrier;

typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} VkExtensionProperties;

typedef struct {
    int32_t sType; void *pNext;
    VkBool32 storageBuffer16BitAccess;
    VkBool32 uniformAndStorageBuffer16BitAccess;
    VkBool32 storagePushConstant16;
    VkBool32 storageInputOutput16;
} VkPhysicalDevice16BitStorageFeatures;

typedef struct {
    int32_t sType; void *pNext;
    VkBool32 shaderFloat16;
    VkBool32 shaderInt8;
} VkPhysicalDeviceShaderFloat16Int8Features;

typedef struct {
    int32_t sType; void *pNext;
    VkBool32 vulkanMemoryModel;
    VkBool32 vulkanMemoryModelDeviceScope;
    VkBool32 vulkanMemoryModelAvailabilityVisibilityChains;
} VkPhysicalDeviceVulkanMemoryModelFeatures;

typedef struct {
    int32_t sType; void *pNext;
    VkBool32 storageBuffer8BitAccess;
    VkBool32 uniformAndStorageBuffer8BitAccess;
    VkBool32 storagePushConstant8;
} VkPhysicalDevice8BitStorageFeatures;

typedef struct {
    int32_t sType; void *pNext;
    VkBool32 scalarBlockLayout;
} VkPhysicalDeviceScalarBlockLayoutFeatures;

typedef struct {
    int32_t sType; void *pNext;
    VkBool32 shaderIntegerDotProduct;
} VkPhysicalDeviceShaderIntegerDotProductFeatures;

typedef struct {
    int32_t sType; const void *pNext; VkFlags flags;
    size_t initialDataSize; const void *pInitialData;
} VkPipelineCacheCreateInfo;

typedef struct {
    int32_t sType; void *pNext;
    VkBool32 cooperativeMatrix;
    VkBool32 cooperativeMatrixRobustBufferAccess;
} VkPhysicalDeviceCooperativeMatrixFeaturesKHR;

typedef struct VkSlot {
    VkBuffer buf;
    VkDeviceMemory mem;
    size_t capacity;
} VkSlot;

typedef struct VkKernCacheEntry {
    char *name;
    size_t name_len;
    uint32_t wg[3];
    struct VkKern_s *k;
    uint64_t prof_ns;
    uint64_t prof_calls;
    struct VkKernCacheEntry *next;
} VkKernCacheEntry;

typedef struct {
    void *lib;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkCommandPool cmd_pool;
    VkCommandBuffer cmd;
    VkDescriptorPool desc_pool;
    VkDescriptorPool desc_pool_submit;
    VkPipelineCache pipe_cache;
    char pipe_cache_path[512];
    int pipe_cache_dirty;
    VkPhysicalDeviceMemoryProperties mem_props;
    char dev_name[256];
    uint32_t dev_type;
    uint32_t vendor_id;
    uint32_t subgroup_size;
    uint64_t min_sbo_align;
    int has_coop_mat;
    int has_f16;

    /* Session regions (StaticBuffer / DeviceBuffer) and workspace / host scratch slots. */
    VkSlot *regions;
    size_t region_cap;
    VkSlot *slots;
    size_t slot_cap;
    VkKernCacheEntry *kcache;
    VkBuffer dummy_buf;
    VkDeviceMemory dummy_mem;

    /* Persistent 4-byte host-visible status buffer for trap reporting. */
    VkBuffer status_buf;
    VkDeviceMemory status_mem;
    uint32_t *status_ptr;

    /* Reusable host-visible staging buffer for device-local transfers. */
    VkBuffer stage_buf;
    VkDeviceMemory stage_mem;
    void *stage_ptr;
    size_t stage_cap;

    /* Function pointers */
    void *(*GetInstanceProcAddr)(VkInstance, const char *);
    VkResult (*CreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
    void (*DestroyInstance)(VkInstance, const void *);
    VkResult (*EnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
    VkResult (*EnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);
    void (*GetPhysicalDeviceProperties)(VkPhysicalDevice, void *);
    void (*GetPhysicalDeviceProperties2)(VkPhysicalDevice, VkPhysicalDeviceProperties2 *);
    void (*GetPhysicalDeviceFeatures)(VkPhysicalDevice, void *);
    void (*GetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
    void (*GetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
    VkResult (*CreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
    void (*DestroyDevice)(VkDevice, const void *);
    void (*GetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
    VkResult (*QueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
    VkResult (*QueueWaitIdle)(VkQueue);
    VkResult (*CreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
    void (*DestroyBuffer)(VkDevice, VkBuffer, const void *);
    void (*GetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
    VkResult (*AllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
    void (*FreeMemory)(VkDevice, VkDeviceMemory, const void *);
    VkResult (*BindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
    VkResult (*MapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
    void (*UnmapMemory)(VkDevice, VkDeviceMemory);
    VkResult (*CreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
    void (*DestroyShaderModule)(VkDevice, VkShaderModule, const void *);
    VkResult (*CreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const void *, VkDescriptorSetLayout *);
    void (*DestroyDescriptorSetLayout)(VkDevice, VkDescriptorSetLayout, const void *);
    VkResult (*CreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *, VkPipelineLayout *);
    void (*DestroyPipelineLayout)(VkDevice, VkPipelineLayout, const void *);
    VkResult (*CreateComputePipelines)(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo *, const void *, VkPipeline *);
    void (*DestroyPipeline)(VkDevice, VkPipeline, const void *);
    VkResult (*CreatePipelineCache)(VkDevice, const VkPipelineCacheCreateInfo *, const void *, VkPipelineCache *);
    void (*DestroyPipelineCache)(VkDevice, VkPipelineCache, const void *);
    VkResult (*GetPipelineCacheData)(VkDevice, VkPipelineCache, size_t *, void *);
    VkResult (*CreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo *, const void *, VkDescriptorPool *);
    void (*DestroyDescriptorPool)(VkDevice, VkDescriptorPool, const void *);
    VkResult (*ResetDescriptorPool)(VkDevice, VkDescriptorPool, VkFlags);
    VkResult (*AllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *);
    VkResult (*FreeDescriptorSets)(VkDevice, VkDescriptorPool, uint32_t, const VkDescriptorSet *);
    void (*UpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *);
    VkResult (*CreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
    void (*DestroyCommandPool)(VkDevice, VkCommandPool, const void *);
    VkResult (*AllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
    VkResult (*ResetCommandBuffer)(VkCommandBuffer, VkFlags);
    VkResult (*BeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
    VkResult (*EndCommandBuffer)(VkCommandBuffer);
    void (*CmdBindPipeline)(VkCommandBuffer, uint32_t, VkPipeline);
    void (*CmdBindDescriptorSets)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *);
    void (*CmdPushConstants)(VkCommandBuffer, VkPipelineLayout, VkFlags, uint32_t, uint32_t, const void *);
    void (*CmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
    void (*CmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *);
    void (*CmdFillBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);
    void (*CmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const VkMemoryBarrier *, uint32_t, const void *, uint32_t, const void *);
} VkDev;

typedef struct {
    VkDev *dev;
    VkBuffer buf;
    VkDeviceMemory mem;
    size_t byte_size;
    size_t elem_count;
    int host_visible;
    void *mapped;
} VkBuf;

typedef struct VkKern_s {
    VkDev *dev;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkDescriptorSet dset;
    uint32_t num_buffers;
    uint32_t args_size;
    uint32_t pc_size;
    uint32_t wg[3];
    uint32_t grid_dims;
    uint32_t write_mask;
} VkKern;

static const BhopKernelEntry *find_kernel(const char *name, size_t len)
{
    if (!bhop_kernel_table) return NULL;
    size_t count = 0;
    const BhopKernelEntry *entries = bhop_kernel_table(&count);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(entries[i].target, "vulkan") == 0 &&
            strlen(entries[i].name) == len &&
            memcmp(entries[i].name, name, len) == 0) {
            return &entries[i];
        }
    }
    return NULL;
}

int bhop_vk_has_kernel(const uint8_t *name, size_t len)
{
    return find_kernel((const char *)name, len) != NULL ? 1 : 0;
}

static int find_mem_type(const VkDev *d, uint32_t type_bits, uint32_t req_flags)
{
    for (uint32_t i = 0; i < d->mem_props.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (d->mem_props.memoryTypes[i].propertyFlags & req_flags) == req_flags) {
            return (int)i;
        }
    }
    return -1;
}

static int create_raw_buffer(VkDev *d, size_t bytes, VkFlags usage, uint32_t mem_flags,
                             VkBuffer *out_buf, VkDeviceMemory *out_mem)
{
    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STYPE_BUFFER_CREATE_INFO;
    bci.size = bytes > 0 ? bytes : 4;
    bci.usage = usage;
    bci.sharingMode = 0; /* EXCLUSIVE */
    if (d->CreateBuffer(d->dev, &bci, NULL, out_buf) != 0) return VK_ERR_MEMORY;

    VkMemoryRequirements req;
    d->GetBufferMemoryRequirements(d->dev, *out_buf, &req);
    int mt = find_mem_type(d, req.memoryTypeBits, mem_flags);
    if (mt < 0) {
        d->DestroyBuffer(d->dev, *out_buf, NULL);
        *out_buf = 0;
        return VK_ERR_MEMORY;
    }

    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = (uint32_t)mt;
    if (d->AllocateMemory(d->dev, &mai, NULL, out_mem) != 0) {
        d->DestroyBuffer(d->dev, *out_buf, NULL);
        *out_buf = 0;
        return VK_ERR_MEMORY;
    }
    if (d->BindBufferMemory(d->dev, *out_buf, *out_mem, 0) != 0) {
        d->FreeMemory(d->dev, *out_mem, NULL);
        d->DestroyBuffer(d->dev, *out_buf, NULL);
        *out_buf = 0; *out_mem = 0;
        return VK_ERR_MEMORY;
    }
    return VK_OK;
}

static int ensure_staging(VkDev *d, size_t bytes)
{
    if (d->stage_cap >= bytes && d->stage_buf) return VK_OK;
    if (d->stage_buf) {
        if (d->stage_ptr) d->UnmapMemory(d->dev, d->stage_mem);
        d->DestroyBuffer(d->dev, d->stage_buf, NULL);
        d->FreeMemory(d->dev, d->stage_mem, NULL);
        d->stage_buf = 0; d->stage_mem = 0; d->stage_ptr = NULL; d->stage_cap = 0;
    }
    size_t cap = bytes < 4096 ? 4096 : bytes;
    /* Prefer HOST_CACHED | HOST_COHERENT so CPU readbacks (e.g. 16 MB multi-GPU
       pipeline activations) run at ~30 GB/s instead of ~150 MB/s uncached WC! */
    int rc = create_raw_buffer(d, cap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEM_HOST_VISIBLE_BIT | VK_MEM_HOST_COHERENT_BIT | 0x00000008u /* HOST_CACHED */,
                               &d->stage_buf, &d->stage_mem);
    if (rc != VK_OK) {
        rc = create_raw_buffer(d, cap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEM_HOST_VISIBLE_BIT | VK_MEM_HOST_COHERENT_BIT,
                               &d->stage_buf, &d->stage_mem);
    }
    if (rc != VK_OK) return rc;
    if (d->MapMemory(d->dev, d->stage_mem, 0, VK_WHOLE_SIZE, 0, &d->stage_ptr) != 0) {
        d->DestroyBuffer(d->dev, d->stage_buf, NULL);
        d->FreeMemory(d->dev, d->stage_mem, NULL);
        d->stage_buf = 0; d->stage_mem = 0;
        return VK_ERR_MEMORY;
    }
    d->stage_cap = cap;
    return VK_OK;
}

static int submit_copy(VkDev *d, VkBuffer src, VkBuffer dst, size_t bytes)
{
    d->ResetCommandBuffer(d->cmd, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
    if (d->BeginCommandBuffer(d->cmd, &bi) != 0) return VK_ERR_NATIVE;
    VkBufferCopy reg = { 0, 0, bytes };
    d->CmdCopyBuffer(d->cmd, src, dst, 1, &reg);

    if (d->EndCommandBuffer(d->cmd) != 0) return VK_ERR_NATIVE;
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &d->cmd;
    if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) return VK_ERR_NATIVE;
    if (d->QueueWaitIdle(d->queue) != 0) return VK_ERR_NATIVE;
    return VK_OK;
}

static int dev_score(uint32_t dev_type, const char *name)
{
    if (strstr(name, "Dozen") != NULL) return 1;
    switch (dev_type) {
    case VK_DEV_DISCRETE:   return 100;
    case VK_DEV_INTEGRATED: return 80;
    case VK_DEV_VIRTUAL:    return 50;
    case VK_DEV_CPU:        return 10;
    default:                return 5;
    }
}

void bhop_vk_release(VkKern *k);

void bhop_vk_close(VkDev *d)
{
    if (!d) return;
    if (d->dev) {
        const char *prof_env = getenv("BHOP_VK_PROFILE");
        if (prof_env && prof_env[0]) {
            fprintf(stderr, "=== BHOP_VK_PROFILE (%s) ===\n", d->dev_name);
            for (VkKernCacheEntry *pc = d->kcache; pc; pc = pc->next) {
                if (pc->prof_calls > 0) {
                    fprintf(stderr, "  %8.2f ms  (%5llu calls, %6.3f ms/call)  %s\n",
                            (double)pc->prof_ns / 1e6, (unsigned long long)pc->prof_calls,
                            (double)pc->prof_ns / 1e6 / (double)pc->prof_calls, pc->name);
                }
            }
        }
        VkKernCacheEntry *kc = d->kcache;
        while (kc) {
            VkKernCacheEntry *nx = kc->next;
            if (kc->k) bhop_vk_release(kc->k);
            free(kc->name);
            free(kc);
            kc = nx;
        }
        for (size_t i = 0; i < d->region_cap; i++) {
            if (d->regions[i].buf) d->DestroyBuffer(d->dev, d->regions[i].buf, NULL);
            if (d->regions[i].mem) d->FreeMemory(d->dev, d->regions[i].mem, NULL);
        }
        free(d->regions);
        for (size_t i = 0; i < d->slot_cap; i++) {
            if (d->slots[i].buf) d->DestroyBuffer(d->dev, d->slots[i].buf, NULL);
            if (d->slots[i].mem) d->FreeMemory(d->dev, d->slots[i].mem, NULL);
        }
        free(d->slots);
        if (d->dummy_buf) d->DestroyBuffer(d->dev, d->dummy_buf, NULL);
        if (d->dummy_mem) d->FreeMemory(d->dev, d->dummy_mem, NULL);
        if (d->stage_buf) {
            if (d->stage_ptr) d->UnmapMemory(d->dev, d->stage_mem);
            d->DestroyBuffer(d->dev, d->stage_buf, NULL);
            d->FreeMemory(d->dev, d->stage_mem, NULL);
        }
        if (d->status_buf) {
            if (d->status_ptr) d->UnmapMemory(d->dev, d->status_mem);
            d->DestroyBuffer(d->dev, d->status_buf, NULL);
            d->FreeMemory(d->dev, d->status_mem, NULL);
        }
        if (d->pipe_cache && d->DestroyPipelineCache) {
            if (d->pipe_cache_dirty && d->pipe_cache_path[0] && d->GetPipelineCacheData) {
                size_t csz = 0;
                if (d->GetPipelineCacheData(d->dev, d->pipe_cache, &csz, NULL) == 0 && csz > 0) {
                    void *cdata = malloc(csz);
                    if (cdata && d->GetPipelineCacheData(d->dev, d->pipe_cache, &csz, cdata) == 0) {
                        char tmp_path[528];
                        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", d->pipe_cache_path);
                        FILE *f = fopen(tmp_path, "wb");
                        if (f) {
                            if (fwrite(cdata, 1, csz, f) == csz) {
                                fclose(f);
                                rename(tmp_path, d->pipe_cache_path);
                            } else {
                                fclose(f);
                                remove(tmp_path);
                            }
                        }
                    }
                    free(cdata);
                }
            }
            d->DestroyPipelineCache(d->dev, d->pipe_cache, NULL);
        }
        if (d->desc_pool_submit) d->DestroyDescriptorPool(d->dev, d->desc_pool_submit, NULL);
        if (d->desc_pool) d->DestroyDescriptorPool(d->dev, d->desc_pool, NULL);
        if (d->cmd_pool) d->DestroyCommandPool(d->dev, d->cmd_pool, NULL);
        d->DestroyDevice(d->dev, NULL);
    }
    if (d->instance) d->DestroyInstance(d->instance, NULL);
    if (d->lib) vk_dlclose(d->lib);
    free(d);
}

/* mode: 0 = best GPU, 1 = CPU (llvmpipe), 2 = explicit physical device index */
int bhop_vk_open(int mode, uint32_t ordinal, VkDev **out_dev, uint32_t info[8])
{
    VkDev *d = (VkDev *)calloc(1, sizeof(VkDev));
    if (!d) return VK_ERR_MEMORY;

    d->lib = vk_dlopen();
    if (!d->lib) { free(d); return VK_ERR_UNAVAILABLE; }

    d->GetInstanceProcAddr = (void *(*)(VkInstance, const char *))vk_dlsym(d->lib, "vkGetInstanceProcAddr");
    if (!d->GetInstanceProcAddr) { bhop_vk_close(d); return VK_ERR_UNAVAILABLE; }

    d->CreateInstance = (VkResult (*)(const VkInstanceCreateInfo *, const void *, VkInstance *))d->GetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!d->CreateInstance) { bhop_vk_close(d); return VK_ERR_UNAVAILABLE; }

    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STYPE_APPLICATION_INFO;
    app.pAppName = "bhop";
    app.pEngineName = "bhop";
    app.apiVersion = VK_MAKE_VERSION(1, 2, 0);

    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STYPE_INSTANCE_CREATE_INFO;
    ici.pAppInfo = &app;
    if (d->CreateInstance(&ici, NULL, &d->instance) != 0) {
        bhop_vk_close(d);
        return VK_ERR_UNAVAILABLE;
    }

#define LOAD_I(f, sym) do { \
    *(void **)(&d->f) = d->GetInstanceProcAddr(d->instance, sym); \
    if (!d->f) { bhop_vk_close(d); return VK_ERR_UNAVAILABLE; } \
} while (0)

    LOAD_I(DestroyInstance, "vkDestroyInstance");
    LOAD_I(EnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
    LOAD_I(EnumerateDeviceExtensionProperties, "vkEnumerateDeviceExtensionProperties");
    LOAD_I(GetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
    LOAD_I(GetPhysicalDeviceProperties2, "vkGetPhysicalDeviceProperties2");
    LOAD_I(GetPhysicalDeviceFeatures, "vkGetPhysicalDeviceFeatures");
    LOAD_I(GetPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
    LOAD_I(GetPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties");
    LOAD_I(CreateDevice, "vkCreateDevice");
    LOAD_I(DestroyDevice, "vkDestroyDevice");
    LOAD_I(GetDeviceQueue, "vkGetDeviceQueue");
    LOAD_I(QueueSubmit, "vkQueueSubmit");
    LOAD_I(QueueWaitIdle, "vkQueueWaitIdle");
    LOAD_I(CreateBuffer, "vkCreateBuffer");
    LOAD_I(DestroyBuffer, "vkDestroyBuffer");
    LOAD_I(GetBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
    LOAD_I(AllocateMemory, "vkAllocateMemory");
    LOAD_I(FreeMemory, "vkFreeMemory");
    LOAD_I(BindBufferMemory, "vkBindBufferMemory");
    LOAD_I(MapMemory, "vkMapMemory");
    LOAD_I(UnmapMemory, "vkUnmapMemory");
    LOAD_I(CreateShaderModule, "vkCreateShaderModule");
    LOAD_I(DestroyShaderModule, "vkDestroyShaderModule");
    LOAD_I(CreateDescriptorSetLayout, "vkCreateDescriptorSetLayout");
    LOAD_I(DestroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout");
    LOAD_I(CreatePipelineLayout, "vkCreatePipelineLayout");
    LOAD_I(DestroyPipelineLayout, "vkDestroyPipelineLayout");
    LOAD_I(CreateComputePipelines, "vkCreateComputePipelines");
    LOAD_I(DestroyPipeline, "vkDestroyPipeline");
    LOAD_I(CreatePipelineCache, "vkCreatePipelineCache");
    LOAD_I(DestroyPipelineCache, "vkDestroyPipelineCache");
    LOAD_I(GetPipelineCacheData, "vkGetPipelineCacheData");
    LOAD_I(CreateDescriptorPool, "vkCreateDescriptorPool");
    LOAD_I(DestroyDescriptorPool, "vkDestroyDescriptorPool");
    LOAD_I(ResetDescriptorPool, "vkResetDescriptorPool");
    LOAD_I(AllocateDescriptorSets, "vkAllocateDescriptorSets");
    LOAD_I(FreeDescriptorSets, "vkFreeDescriptorSets");
    LOAD_I(UpdateDescriptorSets, "vkUpdateDescriptorSets");
    LOAD_I(CreateCommandPool, "vkCreateCommandPool");
    LOAD_I(DestroyCommandPool, "vkDestroyCommandPool");
    LOAD_I(AllocateCommandBuffers, "vkAllocateCommandBuffers");
    LOAD_I(ResetCommandBuffer, "vkResetCommandBuffer");
    LOAD_I(BeginCommandBuffer, "vkBeginCommandBuffer");
    LOAD_I(EndCommandBuffer, "vkEndCommandBuffer");
    LOAD_I(CmdBindPipeline, "vkCmdBindPipeline");
    LOAD_I(CmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    LOAD_I(CmdPushConstants, "vkCmdPushConstants");
    LOAD_I(CmdDispatch, "vkCmdDispatch");
    LOAD_I(CmdCopyBuffer, "vkCmdCopyBuffer");
    LOAD_I(CmdFillBuffer, "vkCmdFillBuffer");
    LOAD_I(CmdPipelineBarrier, "vkCmdPipelineBarrier");
#undef LOAD_I

    uint32_t dev_count = 0;
    if (d->EnumeratePhysicalDevices(d->instance, &dev_count, NULL) != 0 || dev_count == 0) {
        bhop_vk_close(d);
        return VK_ERR_UNAVAILABLE;
    }
    if (dev_count > 32) dev_count = 32;
    VkPhysicalDevice devs[32];
    if (d->EnumeratePhysicalDevices(d->instance, &dev_count, devs) != 0) {
        bhop_vk_close(d);
        return VK_ERR_UNAVAILABLE;
    }

    int chosen = -1;
    int best_score = -1;
    uint8_t props_raw[824];
    for (uint32_t i = 0; i < dev_count; i++) {
        memset(props_raw, 0, sizeof(props_raw));
        d->GetPhysicalDeviceProperties(devs[i], props_raw);
        uint32_t dtype = 0;
        memcpy(&dtype, props_raw + 16, 4);
        const char *dname = (const char *)(props_raw + 20);
        if (mode == 2) {
            if (i == ordinal) { chosen = (int)i; break; }
        } else if (mode == 1) {
            if (dtype == VK_DEV_CPU) { chosen = (int)i; break; }
        } else {
            int sc = dev_score(dtype, dname);
            if (sc > best_score) { best_score = sc; chosen = (int)i; }
        }
    }
    if (chosen < 0) {
        bhop_vk_close(d);
        return VK_ERR_UNAVAILABLE;
    }
    d->phys = devs[chosen];

    /* Query properties + subgroup properties. */
    VkPhysicalDeviceSubgroupProperties sg_props;
    memset(&sg_props, 0, sizeof(sg_props));
    sg_props.sType = VK_STYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    VkPhysicalDeviceProperties2 props2;
    memset(&props2, 0, sizeof(props2));
    props2.sType = VK_STYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &sg_props;
    d->GetPhysicalDeviceProperties2(d->phys, &props2);

    memcpy(&d->dev_type, props2.props + 16, 4);
    memcpy(d->dev_name, props2.props + 20, 255);
    d->dev_name[255] = '\0';

    uint32_t shared_bytes = 0, max_inv = 0, max_wg[3] = {0, 0, 0};
    memcpy(&shared_bytes, props2.props + 512, 4);
    memcpy(&max_inv, props2.props + 528, 4);
    memcpy(max_wg, props2.props + 532, 12);

    /* Find compute queue family. */
    uint32_t qf_count = 0;
    d->GetPhysicalDeviceQueueFamilyProperties(d->phys, &qf_count, NULL);
    if (qf_count == 0) { bhop_vk_close(d); return VK_ERR_UNAVAILABLE; }
    if (qf_count > 32) qf_count = 32;
    VkQueueFamilyProperties qfs[32];
    d->GetPhysicalDeviceQueueFamilyProperties(d->phys, &qf_count, qfs);
    int qfam = -1;
    for (uint32_t i = 0; i < qf_count; i++) {
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && qfs[i].queueCount > 0) {
            qfam = (int)i;
            break;
        }
    }
    if (qfam < 0) { bhop_vk_close(d); return VK_ERR_UNAVAILABLE; }
    d->qfam = (uint32_t)qfam;

    /* Enable shaderInt64, shaderInt16, and shaderFloat64 if supported. */
    uint8_t avail_feats[220];
    uint8_t enable_feats[220];
    memset(avail_feats, 0, sizeof(avail_feats));
    memset(enable_feats, 0, sizeof(enable_feats));
    d->GetPhysicalDeviceFeatures(d->phys, avail_feats);
    uint32_t has_i64 = 0, has_f64 = 0, has_i16 = 0;
    memcpy(&has_f64, avail_feats + 156, 4);
    memcpy(&has_i64, avail_feats + 160, 4);
    memcpy(&has_i16, avail_feats + 164, 4);
    if (has_f64) memcpy(enable_feats + 156, &has_f64, 4);
    if (has_i64) memcpy(enable_feats + 160, &has_i64, 4);
    if (has_i16) memcpy(enable_feats + 164, &has_i16, 4);
    memcpy(&d->min_sbo_align, props_raw + 624, 8);
    if (d->min_sbo_align < 16) d->min_sbo_align = 16;

    /* Query device extensions for optional f16 / i8 / scalar layout / cooperative matrix support. */
    int has_ext_16bit = 0, has_ext_8bit = 0, has_ext_f16i8 = 0, has_ext_vmm = 0, has_ext_coop = 0, has_ext_scalar = 0, has_ext_dot = 0;
    uint32_t ext_cnt = 0;
    if (d->EnumerateDeviceExtensionProperties(d->phys, NULL, &ext_cnt, NULL) == 0 && ext_cnt > 0) {
        VkExtensionProperties *exts = (VkExtensionProperties *)malloc(ext_cnt * sizeof(VkExtensionProperties));
        if (exts && d->EnumerateDeviceExtensionProperties(d->phys, NULL, &ext_cnt, exts) == 0) {
            for (uint32_t i = 0; i < ext_cnt; i++) {
                if (strcmp(exts[i].extensionName, "VK_KHR_16bit_storage") == 0) has_ext_16bit = 1;
                else if (strcmp(exts[i].extensionName, "VK_KHR_8bit_storage") == 0) has_ext_8bit = 1;
                else if (strcmp(exts[i].extensionName, "VK_KHR_shader_float16_int8") == 0) has_ext_f16i8 = 1;
                else if (strcmp(exts[i].extensionName, "VK_KHR_vulkan_memory_model") == 0) has_ext_vmm = 1;
                else if (strcmp(exts[i].extensionName, "VK_KHR_cooperative_matrix") == 0) has_ext_coop = 1;
                else if (strcmp(exts[i].extensionName, "VK_EXT_scalar_block_layout") == 0) has_ext_scalar = 1;
                else if (strcmp(exts[i].extensionName, "VK_KHR_shader_integer_dot_product") == 0) has_ext_dot = 1;
            }
        }
        free(exts);
    }

    const char *en_exts[10];
    uint32_t en_ext_cnt = 0;
    void *pnext = NULL;

    VkPhysicalDevice16BitStorageFeatures f16_store;
    memset(&f16_store, 0, sizeof(f16_store));
    f16_store.sType = VK_STYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
    f16_store.storageBuffer16BitAccess = 1;

    VkPhysicalDevice8BitStorageFeatures f8_store;
    memset(&f8_store, 0, sizeof(f8_store));
    f8_store.sType = VK_STYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES;
    f8_store.storageBuffer8BitAccess = 1;

    VkPhysicalDeviceShaderFloat16Int8Features f16_arith;
    memset(&f16_arith, 0, sizeof(f16_arith));
    f16_arith.sType = VK_STYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
    f16_arith.shaderFloat16 = 1;
    f16_arith.shaderInt8 = 1;

    VkPhysicalDeviceScalarBlockLayoutFeatures scalar_feat;
    memset(&scalar_feat, 0, sizeof(scalar_feat));
    scalar_feat.sType = VK_STYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES;
    scalar_feat.scalarBlockLayout = 1;

    VkPhysicalDeviceVulkanMemoryModelFeatures vmm_feat;
    memset(&vmm_feat, 0, sizeof(vmm_feat));
    vmm_feat.sType = VK_STYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES;
    vmm_feat.vulkanMemoryModel = 1;
    vmm_feat.vulkanMemoryModelDeviceScope = 1;

    VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop_feat;
    memset(&coop_feat, 0, sizeof(coop_feat));
    coop_feat.sType = VK_STYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
    coop_feat.cooperativeMatrix = 1;

    VkPhysicalDeviceShaderIntegerDotProductFeatures dot_feat;
    memset(&dot_feat, 0, sizeof(dot_feat));
    dot_feat.sType = VK_STYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES;
    dot_feat.shaderIntegerDotProduct = 1;

    if (has_ext_16bit && has_ext_f16i8) {
        en_exts[en_ext_cnt++] = "VK_KHR_16bit_storage";
        en_exts[en_ext_cnt++] = "VK_KHR_shader_float16_int8";
        f16_store.pNext = pnext; pnext = &f16_store;
        f16_arith.pNext = pnext; pnext = &f16_arith;
        d->has_f16 = 1;
    }
    if (has_ext_8bit) {
        en_exts[en_ext_cnt++] = "VK_KHR_8bit_storage";
        f8_store.pNext = pnext; pnext = &f8_store;
    }
    if (has_ext_scalar) {
        en_exts[en_ext_cnt++] = "VK_EXT_scalar_block_layout";
        scalar_feat.pNext = pnext; pnext = &scalar_feat;
    }
    if (has_ext_dot) {
        en_exts[en_ext_cnt++] = "VK_KHR_shader_integer_dot_product";
        dot_feat.pNext = pnext; pnext = &dot_feat;
    }
    if (has_ext_vmm) {
        en_exts[en_ext_cnt++] = "VK_KHR_vulkan_memory_model";
        vmm_feat.pNext = pnext; pnext = &vmm_feat;
        if (has_ext_coop) {
            en_exts[en_ext_cnt++] = "VK_KHR_cooperative_matrix";
            coop_feat.pNext = pnext; pnext = &coop_feat;
            d->has_coop_mat = 1;
        }
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci;
    memset(&dqci, 0, sizeof(dqci));
    dqci.sType = VK_STYPE_DEVICE_QUEUE_CREATE_INFO;
    dqci.queueFamilyIndex = d->qfam;
    dqci.queueCount = 1;
    dqci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STYPE_DEVICE_CREATE_INFO;
    dci.pNext = pnext;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dqci;
    dci.extCount = en_ext_cnt;
    dci.ppExts = en_exts;
    dci.pEnabledFeatures = enable_feats;
    if (d->CreateDevice(d->phys, &dci, NULL, &d->dev) != 0) {
        bhop_vk_close(d);
        return VK_ERR_UNAVAILABLE;
    }

    d->GetDeviceQueue(d->dev, d->qfam, 0, &d->queue);
    d->GetPhysicalDeviceMemoryProperties(d->phys, &d->mem_props);

    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_CMD_POOL_RESET_BIT;
    cpci.queueFamilyIndex = d->qfam;
    if (d->CreateCommandPool(d->dev, &cpci, NULL, &d->cmd_pool) != 0) {
        bhop_vk_close(d);
        return VK_ERR_MEMORY;
    }

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = d->cmd_pool;
    cbai.level = 0;
    cbai.commandBufferCount = 1;
    if (d->AllocateCommandBuffers(d->dev, &cbai, &d->cmd) != 0) {
        bhop_vk_close(d);
        return VK_ERR_MEMORY;
    }

    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192 };
    VkDescriptorPoolCreateInfo dpci;
    memset(&dpci, 0, sizeof(dpci));
    dpci.sType = VK_STYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.flags = VK_DESC_POOL_FREE_SET_BIT;
    dpci.maxSets = 1024;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &dps;
    if (d->CreateDescriptorPool(d->dev, &dpci, NULL, &d->desc_pool) != 0) {
        bhop_vk_close(d);
        return VK_ERR_MEMORY;
    }

    uint32_t vend_id = 0, dev_id = 0;
    memcpy(&vend_id, props2.props + 8, 4);
    memcpy(&dev_id, props2.props + 12, 4);
    d->vendor_id = vend_id;
    d->subgroup_size = sg_props.subgroupSize;
    if (d->CreatePipelineCache) {
        void *init_data = NULL;
        size_t init_sz = 0;
#ifndef _WIN32
        const char *home = getenv("HOME");
        if (home && home[0]) {
            char dir1[480], dir2[496];
            snprintf(dir1, sizeof(dir1), "%s/.cache", home);
            mkdir(dir1, 0755);
            snprintf(dir2, sizeof(dir2), "%s/.cache/bhop", home);
            mkdir(dir2, 0755);
            snprintf(d->pipe_cache_path, sizeof(d->pipe_cache_path),
                     "%s/vk_pipe_%04x_%04x.bin", dir2, vend_id, dev_id);
            FILE *f = fopen(d->pipe_cache_path, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long fsz = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (fsz > 0 && fsz < 64 * 1024 * 1024) {
                    init_data = malloc((size_t)fsz);
                    if (init_data && fread(init_data, 1, (size_t)fsz, f) == (size_t)fsz) {
                        init_sz = (size_t)fsz;
                    } else {
                        free(init_data); init_data = NULL;
                    }
                }
                fclose(f);
            }
        }
#endif
        VkPipelineCacheCreateInfo pcci;
        memset(&pcci, 0, sizeof(pcci));
        pcci.sType = VK_STYPE_PIPELINE_CACHE_CREATE_INFO;
        pcci.initialDataSize = init_sz;
        pcci.pInitialData = init_data;
        if (d->CreatePipelineCache(d->dev, &pcci, NULL, &d->pipe_cache) != 0 && init_data) {
            pcci.initialDataSize = 0;
            pcci.pInitialData = NULL;
            d->CreatePipelineCache(d->dev, &pcci, NULL, &d->pipe_cache);
        }
        free(init_data);
    }

    VkDescriptorPoolSize dps_sub = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 65536 };
    VkDescriptorPoolCreateInfo dpci_sub;
    memset(&dpci_sub, 0, sizeof(dpci_sub));
    dpci_sub.sType = VK_STYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci_sub.flags = 0;
    dpci_sub.maxSets = 8192;
    dpci_sub.poolSizeCount = 1;
    dpci_sub.pPoolSizes = &dps_sub;
    if (d->CreateDescriptorPool(d->dev, &dpci_sub, NULL, &d->desc_pool_submit) != 0) {
        bhop_vk_close(d);
        return VK_ERR_MEMORY;
    }
    if (create_raw_buffer(d, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEM_DEVICE_LOCAL_BIT, &d->dummy_buf, &d->dummy_mem) != VK_OK) {
        bhop_vk_close(d);
        return VK_ERR_MEMORY;
    }

    if (create_raw_buffer(d, 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                          VK_MEM_HOST_VISIBLE_BIT | VK_MEM_HOST_COHERENT_BIT,
                          &d->status_buf, &d->status_mem) != VK_OK) {
        bhop_vk_close(d);
        return VK_ERR_MEMORY;
    }
    if (d->MapMemory(d->dev, d->status_mem, 0, 4, 0, (void **)&d->status_ptr) != 0) {
        bhop_vk_close(d);
        return VK_ERR_MEMORY;
    }
    *d->status_ptr = 0;

    info[0] = max_wg[0];
    info[1] = max_wg[1];
    info[2] = max_wg[2];
    info[3] = max_inv;
    info[4] = shared_bytes;
    info[5] = (sg_props.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) ? 1u : 0u;
    info[6] = sg_props.subgroupSize;
    info[7] = d->dev_type;

    *out_dev = d;
    return VK_OK;
}

const char *bhop_vk_device_name(VkDev *d)
{
    return d ? d->dev_name : "";
}

int bhop_vk_has_coop_matrix(VkDev *d)
{
    return d ? d->has_coop_mat : 0;
}

int bhop_vk_available(void)
{
    VkDev *d = NULL;
    uint32_t info[8];
    if (bhop_vk_open(0, 0, &d, info) == VK_OK) {
        bhop_vk_close(d);
        return 1;
    }
    return 0;
}

int bhop_vk_buffer_create(VkDev *d, const uint8_t *init_data, size_t byte_size, size_t elem_count, VkBuf **out_buf)
{
    if (!d || byte_size == 0) return VK_ERR_SIZE;
    VkBuf *b = (VkBuf *)calloc(1, sizeof(VkBuf));
    if (!b) return VK_ERR_MEMORY;
    b->dev = d;
    b->byte_size = byte_size;
    b->elem_count = elem_count;

    VkFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    /* Prefer device-local VRAM on discrete GPUs; fall back to host-visible on UMA/llvmpipe. */
    int rc = VK_ERR_MEMORY;
    if (d->dev_type == VK_DEV_DISCRETE) {
        rc = create_raw_buffer(d, byte_size, usage, VK_MEM_DEVICE_LOCAL_BIT, &b->buf, &b->mem);
    }
    if (rc != VK_OK) {
        rc = create_raw_buffer(d, byte_size, usage, VK_MEM_HOST_VISIBLE_BIT | VK_MEM_HOST_COHERENT_BIT, &b->buf, &b->mem);
        if (rc != VK_OK) { free(b); return rc; }
        b->host_visible = 1;
        if (d->MapMemory(d->dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->mapped) != 0) {
            d->DestroyBuffer(d->dev, b->buf, NULL);
            d->FreeMemory(d->dev, b->mem, NULL);
            free(b);
            return VK_ERR_MEMORY;
        }
    }

    if (b->host_visible) {
        if (init_data) memcpy(b->mapped, init_data, byte_size);
        else memset(b->mapped, 0, byte_size);
    } else {
        rc = ensure_staging(d, byte_size);
        if (rc != VK_OK) {
            d->DestroyBuffer(d->dev, b->buf, NULL);
            d->FreeMemory(d->dev, b->mem, NULL);
            free(b);
            return rc;
        }
        if (init_data) memcpy(d->stage_ptr, init_data, byte_size);
        else memset(d->stage_ptr, 0, byte_size);
        rc = submit_copy(d, d->stage_buf, b->buf, byte_size);
        if (rc != VK_OK) {
            d->DestroyBuffer(d->dev, b->buf, NULL);
            d->FreeMemory(d->dev, b->mem, NULL);
            free(b);
            return rc;
        }
    }
    *out_buf = b;
    return VK_OK;
}

void bhop_vk_buffer_free(VkBuf *b)
{
    if (!b) return;
    VkDev *d = b->dev;
    if (b->mapped) d->UnmapMemory(d->dev, b->mem);
    if (b->buf) d->DestroyBuffer(d->dev, b->buf, NULL);
    if (b->mem) d->FreeMemory(d->dev, b->mem, NULL);
    free(b);
}

int bhop_vk_buffer_upload(VkBuf *b, const uint8_t *src, size_t byte_size)
{
    if (!b || !src || byte_size != b->byte_size) return VK_ERR_SIZE;
    if (b->host_visible) {
        memcpy(b->mapped, src, byte_size);
        return VK_OK;
    }
    int rc = ensure_staging(b->dev, byte_size);
    if (rc != VK_OK) return rc;
    memcpy(b->dev->stage_ptr, src, byte_size);
    return submit_copy(b->dev, b->dev->stage_buf, b->buf, byte_size);
}

int bhop_vk_buffer_download(VkBuf *b, uint8_t *dst, size_t byte_size)
{
    if (!b || !dst || byte_size != b->byte_size) return VK_ERR_SIZE;
    if (b->host_visible) {
        memcpy(dst, b->mapped, byte_size);
        return VK_OK;
    }
    int rc = ensure_staging(b->dev, byte_size);
    if (rc != VK_OK) return rc;
    rc = submit_copy(b->dev, b->buf, b->dev->stage_buf, byte_size);
    if (rc != VK_OK) return rc;
    memcpy(dst, b->dev->stage_ptr, byte_size);
    return VK_OK;
}

int bhop_vk_prepare(VkDev *d, const uint8_t *name, size_t len, const uint32_t wg[3], VkKern **out_k)
{
    if (!d) return VK_ERR_UNAVAILABLE;
    const BhopKernelEntry *e = find_kernel((const char *)name, len);
    if (!e) return VK_ERR_MISSING;
    if (e->source_len == 0 || (e->source_len % 4) != 0 || e->num_buffers > 16) return VK_ERR_COMPILE;

    VkKern *k = (VkKern *)calloc(1, sizeof(VkKern));
    if (!k) return VK_ERR_MEMORY;
    k->dev = d;
    k->num_buffers = e->num_buffers;
    k->args_size = e->args_size;
    uint32_t hdr_end = (16u + e->num_buffers * 4u + ((e->num_buffers + 3u) / 4u) * 4u + 7u) & ~7u;
    k->pc_size = (hdr_end + e->args_size + 3u) & ~3u;
    k->wg[0] = wg[0]; k->wg[1] = wg[1]; k->wg[2] = wg[2];
    k->grid_dims = e->grid_dims;
    /* Infer writable binding bitmask from SPIR-V OpDecorate Binding(33) & NonWritable(24). */
    k->write_mask = (k->num_buffers >= 32) ? 0xFFFFFFFFu : ((1u << k->num_buffers) - 1u);
    {
        const uint32_t *w = (const uint32_t *)e->source;
        size_t nw = e->source_len / 4;
        uint32_t bind_var[17];
        uint32_t nonw_vars[64];
        size_t n_nonw = 0;
        memset(bind_var, 0, sizeof(bind_var));
        size_t wi = 5;
        while (wi < nw) {
            uint32_t wc = w[wi] >> 16;
            uint32_t op = w[wi] & 0xFFFFu;
            if (wc == 0 || wi + wc > nw) break;
            if (op == 71u /* OpDecorate */) {
                if (wc >= 4 && w[wi + 2] == 33u /* Binding */) {
                    uint32_t bnum = w[wi + 3];
                    if (bnum >= 1 && bnum <= 16) bind_var[bnum] = w[wi + 1];
                } else if (wc >= 3 && w[wi + 2] == 24u /* NonWritable */) {
                    if (n_nonw < 64) nonw_vars[n_nonw++] = w[wi + 1];
                }
            } else if (op >= 19u && op <= 33u /* OpType* -> past decoration section */) {
                break;
            }
            wi += wc;
        }
        for (uint32_t bnum = 1; bnum <= k->num_buffers && bnum <= 16; bnum++) {
            uint32_t vid = bind_var[bnum];
            if (!vid) continue;
            for (size_t ni = 0; ni < n_nonw; ni++) {
                if (nonw_vars[ni] == vid) {
                    k->write_mask &= ~(1u << (bnum - 1u));
                    break;
                }
            }
        }
    }

    VkShaderModuleCreateInfo smci;
    memset(&smci, 0, sizeof(smci));
    smci.sType = VK_STYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = e->source_len;
    smci.pCode = (const uint32_t *)e->source;
    VkShaderModule sm = 0;
    if (d->CreateShaderModule(d->dev, &smci, NULL, &sm) != 0) {
        free(k);
        return VK_ERR_COMPILE;
    }

    VkDescriptorSetLayoutBinding bindings[17];
    memset(bindings, 0, sizeof(bindings));
    for (uint32_t i = 0; i <= k->num_buffers; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci;
    memset(&dslci, 0, sizeof(dslci));
    dslci.sType = VK_STYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = k->num_buffers + 1;
    dslci.pBindings = bindings;
    if (d->CreateDescriptorSetLayout(d->dev, &dslci, NULL, &k->dsl) != 0) {
        d->DestroyShaderModule(d->dev, sm, NULL);
        free(k);
        return VK_ERR_COMPILE;
    }

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, k->pc_size };
    VkPipelineLayoutCreateInfo plci;
    memset(&plci, 0, sizeof(plci));
    plci.sType = VK_STYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &k->dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (d->CreatePipelineLayout(d->dev, &plci, NULL, &k->layout) != 0) {
        d->DestroyDescriptorSetLayout(d->dev, k->dsl, NULL);
        d->DestroyShaderModule(d->dev, sm, NULL);
        free(k);
        return VK_ERR_COMPILE;
    }

    uint32_t spec_data[4] = {
        k->wg[0], k->wg[1], k->wg[2],
        (d->vendor_id == 0x10DEu && d->subgroup_size == 32u && d->has_coop_mat) ? 1u : 0u
    };
    VkSpecializationMapEntry spec_entries[4] = {
        { 0, 0, 4 },
        { 1, 4, 4 },
        { 2, 8, 4 },
        { 3, 12, 4 }
    };
    VkSpecializationInfo spec_info = { 4, spec_entries, 16, spec_data };

    VkComputePipelineCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.stage.pSpecializationInfo = &spec_info;
    cpci.layout = k->layout;
    VkResult res = d->CreateComputePipelines(d->dev, d->pipe_cache, 1, &cpci, NULL, &k->pipe);
    d->DestroyShaderModule(d->dev, sm, NULL);
    if (res != 0) {
        d->DestroyPipelineLayout(d->dev, k->layout, NULL);
        d->DestroyDescriptorSetLayout(d->dev, k->dsl, NULL);
        free(k);
        return VK_ERR_COMPILE;
    }
    d->pipe_cache_dirty = 1;

    VkDescriptorSetAllocateInfo dsai;
    memset(&dsai, 0, sizeof(dsai));
    dsai.sType = VK_STYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = d->desc_pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &k->dsl;
    if (d->AllocateDescriptorSets(d->dev, &dsai, &k->dset) != 0) {
        d->DestroyPipeline(d->dev, k->pipe, NULL);
        d->DestroyPipelineLayout(d->dev, k->layout, NULL);
        d->DestroyDescriptorSetLayout(d->dev, k->dsl, NULL);
        free(k);
        return VK_ERR_MEMORY;
    }

    *out_k = k;
    return VK_OK;
}

void bhop_vk_release(VkKern *k)
{
    if (!k) return;
    VkDev *d = k->dev;
    if (k->dset) d->FreeDescriptorSets(d->dev, d->desc_pool, 1, &k->dset);
    if (k->pipe) d->DestroyPipeline(d->dev, k->pipe, NULL);
    if (k->layout) d->DestroyPipelineLayout(d->dev, k->layout, NULL);
    if (k->dsl) d->DestroyDescriptorSetLayout(d->dev, k->dsl, NULL);
    free(k);
}

int bhop_vk_dispatch(VkKern *k, VkBuf *const *bufs, size_t nbufs,
                     const uint8_t *params, size_t params_len,
                     uint32_t gx, uint32_t gy, uint32_t gz,
                     uint32_t grid_x, uint32_t grid_y, uint32_t grid_z,
                     uint32_t iters)
{
    if (!k || nbufs != k->num_buffers || params_len != k->args_size) return VK_ERR_SIZE;
    if (iters == 0) iters = 1;
    VkDev *d = k->dev;

    /* Update descriptor bindings 0..num_buffers. */
    VkDescriptorBufferInfo dbis[17];
    VkWriteDescriptorSet writes[17];
    memset(writes, 0, sizeof(writes));
    dbis[0].buffer = d->status_buf;
    dbis[0].offset = 0;
    dbis[0].range = 4;
    writes[0].sType = VK_STYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = k->dset;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[0].pBufferInfo = &dbis[0];

    uint8_t pc[256];
    memset(pc, 0, sizeof(pc));
    memcpy(pc + 0, &grid_x, 4);
    memcpy(pc + 4, &grid_y, 4);
    memcpy(pc + 8, &grid_z, 4);

    for (uint32_t i = 0; i < k->num_buffers; i++) {
        if (!bufs[i]) return VK_ERR_SIZE;
        dbis[i + 1].buffer = bufs[i]->buf;
        dbis[i + 1].offset = 0;
        dbis[i + 1].range = VK_WHOLE_SIZE;
        writes[i + 1].sType = VK_STYPE_WRITE_DESCRIPTOR_SET;
        writes[i + 1].dstSet = k->dset;
        writes[i + 1].dstBinding = i + 1;
        writes[i + 1].descriptorCount = 1;
        writes[i + 1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i + 1].pBufferInfo = &dbis[i + 1];
        uint32_t blen = (uint32_t)bufs[i]->byte_size;
        memcpy(pc + 16 + i * 4, &blen, 4);
    }
    uint32_t hdr_end = (16u + k->num_buffers * 4u + ((k->num_buffers + 3u) / 4u) * 4u + 7u) & ~7u;
    if (params_len > 0) {
        memcpy(pc + hdr_end, params, params_len);
    }
    d->UpdateDescriptorSets(d->dev, k->num_buffers + 1, writes, 0, NULL);

    *d->status_ptr = 0;

    d->ResetCommandBuffer(d->cmd, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
    if (d->BeginCommandBuffer(d->cmd, &bi) != 0) return VK_ERR_NATIVE;

    d->CmdBindPipeline(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k->pipe);
    d->CmdBindDescriptorSets(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k->layout, 0, 1, &k->dset, 0, NULL);
    d->CmdPushConstants(d->cmd, k->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, k->pc_size, pc);

    VkMemoryBarrier bar;
    memset(&bar, 0, sizeof(bar));
    bar.sType = VK_STYPE_MEMORY_BARRIER;
    bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    for (uint32_t it = 0; it < iters; it++) {
        if (it > 0) {
            d->CmdPipelineBarrier(d->cmd, VK_PIPELINE_STAGE_COMPUTE_BIT, VK_PIPELINE_STAGE_COMPUTE_BIT,
                                  0, 1, &bar, 0, NULL, 0, NULL);
        }
        d->CmdDispatch(d->cmd, gx, gy, gz);
    }

    /* Make device writes to host-visible status buffer visible to the host. */
    VkMemoryBarrier host_bar;
    memset(&host_bar, 0, sizeof(host_bar));
    host_bar.sType = VK_STYPE_MEMORY_BARRIER;
    host_bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    host_bar.dstAccessMask = 0x00002000; /* VK_ACCESS_HOST_READ_BIT */
    d->CmdPipelineBarrier(d->cmd, VK_PIPELINE_STAGE_COMPUTE_BIT, 0x00004000 /* VK_PIPELINE_STAGE_HOST_BIT */,
                          0, 1, &host_bar, 0, NULL, 0, NULL);

    if (d->EndCommandBuffer(d->cmd) != 0) return VK_ERR_NATIVE;
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &d->cmd;
    if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) return VK_ERR_NATIVE;
    if (d->QueueWaitIdle(d->queue) != 0) return VK_ERR_NATIVE;

    uint32_t traps = *d->status_ptr;
    if (traps & 1u) return VK_ERR_OOB;
    if (traps & 2u) return VK_ERR_CONV;
    if (traps & 4u) return VK_ERR_ARITH;
    if (traps & 8u) return VK_ERR_PANIC;
    return VK_OK;
}

typedef struct {
    VkKern *k;
    VkBuf *bufs[8];
    uint32_t nbufs;
    uint32_t params_len;
    uint8_t params[128];
    uint32_t gx, gy, gz;
    uint32_t grid_x, grid_y, grid_z;
} VkBatchStep;

int bhop_vk_submit_batch(VkDev *d, const VkBatchStep *steps, size_t nsteps)
{
    if (!d) return VK_ERR_UNAVAILABLE;
    if (nsteps == 0) return VK_OK;

    /* Deduplicate descriptor sets by (kernel, buffer list) so ping-pong loops
     * like multi-stage FFT allocate only 2 descriptor sets for hundreds of steps. */
    enum { MAX_UNIQUE = 64 };
    struct {
        VkKern *k;
        VkBuf *bufs[8];
        uint32_t nbufs;
        VkDescriptorSet dset;
    } uniq[MAX_UNIQUE];
    uint32_t nuniq = 0;

    uint32_t *step_ds = (uint32_t *)malloc(nsteps * sizeof(uint32_t));
    if (!step_ds) return VK_ERR_MEMORY;

    int rc = VK_OK;
    for (size_t s = 0; s < nsteps; s++) {
        const VkBatchStep *st = &steps[s];
        if (!st->k || st->k->dev != d || st->nbufs != st->k->num_buffers || st->params_len != st->k->args_size) {
            rc = VK_ERR_SIZE;
            goto cleanup;
        }
        int found = -1;
        for (uint32_t u = 0; u < nuniq; u++) {
            if (uniq[u].k == st->k && uniq[u].nbufs == st->nbufs &&
                memcmp(uniq[u].bufs, st->bufs, st->nbufs * sizeof(VkBuf *)) == 0) {
                found = (int)u;
                break;
            }
        }
        if (found < 0) {
            if (nuniq >= MAX_UNIQUE) { rc = VK_ERR_LIMIT; goto cleanup; }
            VkDescriptorSetAllocateInfo dsai;
            memset(&dsai, 0, sizeof(dsai));
            dsai.sType = VK_STYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            dsai.descriptorPool = d->desc_pool;
            dsai.descriptorSetCount = 1;
            dsai.pSetLayouts = &st->k->dsl;
            VkDescriptorSet dset = 0;
            if (d->AllocateDescriptorSets(d->dev, &dsai, &dset) != 0) {
                rc = VK_ERR_MEMORY;
                goto cleanup;
            }
            VkDescriptorBufferInfo dbis[9];
            VkWriteDescriptorSet writes[9];
            memset(writes, 0, sizeof(writes));
            dbis[0].buffer = d->status_buf;
            dbis[0].offset = 0;
            dbis[0].range = 4;
            writes[0].sType = VK_STYPE_WRITE_DESCRIPTOR_SET;
            writes[0].dstSet = dset;
            writes[0].dstBinding = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[0].pBufferInfo = &dbis[0];
            for (uint32_t i = 0; i < st->nbufs; i++) {
                if (!st->bufs[i]) { rc = VK_ERR_SIZE; goto cleanup; }
                dbis[i + 1].buffer = st->bufs[i]->buf;
                dbis[i + 1].offset = 0;
                dbis[i + 1].range = VK_WHOLE_SIZE;
                writes[i + 1].sType = VK_STYPE_WRITE_DESCRIPTOR_SET;
                writes[i + 1].dstSet = dset;
                writes[i + 1].dstBinding = i + 1;
                writes[i + 1].descriptorCount = 1;
                writes[i + 1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[i + 1].pBufferInfo = &dbis[i + 1];
            }
            d->UpdateDescriptorSets(d->dev, st->nbufs + 1, writes, 0, NULL);
            uniq[nuniq].k = st->k;
            memcpy(uniq[nuniq].bufs, st->bufs, st->nbufs * sizeof(VkBuf *));
            uniq[nuniq].nbufs = st->nbufs;
            uniq[nuniq].dset = dset;
            found = (int)nuniq;
            nuniq++;
        }
        step_ds[s] = (uint32_t)found;
    }

    *d->status_ptr = 0;

    d->ResetCommandBuffer(d->cmd, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
    if (d->BeginCommandBuffer(d->cmd, &bi) != 0) { rc = VK_ERR_NATIVE; goto cleanup; }

    VkMemoryBarrier bar;
    memset(&bar, 0, sizeof(bar));
    bar.sType = VK_STYPE_MEMORY_BARRIER;
    bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    VkPipeline cur_pipe = 0;
    for (size_t s = 0; s < nsteps; s++) {
        const VkBatchStep *st = &steps[s];
        if (s > 0) {
            d->CmdPipelineBarrier(d->cmd, VK_PIPELINE_STAGE_COMPUTE_BIT, VK_PIPELINE_STAGE_COMPUTE_BIT,
                                  0, 1, &bar, 0, NULL, 0, NULL);
        }
        if (st->k->pipe != cur_pipe) {
            d->CmdBindPipeline(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, st->k->pipe);
            cur_pipe = st->k->pipe;
        }
        VkDescriptorSet dset = uniq[step_ds[s]].dset;
        d->CmdBindDescriptorSets(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, st->k->layout, 0, 1, &dset, 0, NULL);

        uint8_t pc[256];
        memset(pc, 0, sizeof(pc));
        memcpy(pc + 0, &st->grid_x, 4);
        memcpy(pc + 4, &st->grid_y, 4);
        memcpy(pc + 8, &st->grid_z, 4);
        for (uint32_t i = 0; i < st->nbufs; i++) {
            uint32_t blen = (uint32_t)st->bufs[i]->byte_size;
            memcpy(pc + 16 + i * 4, &blen, 4);
        }
        uint32_t hdr_end = (16u + st->nbufs * 4u + ((st->nbufs + 3u) / 4u) * 4u + 7u) & ~7u;
        if (st->params_len > 0) {
            memcpy(pc + hdr_end, st->params, st->params_len);
        }
        d->CmdPushConstants(d->cmd, st->k->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, st->k->pc_size, pc);
        d->CmdDispatch(d->cmd, st->gx, st->gy, st->gz);
    }

    VkMemoryBarrier host_bar;
    memset(&host_bar, 0, sizeof(host_bar));
    host_bar.sType = VK_STYPE_MEMORY_BARRIER;
    host_bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    host_bar.dstAccessMask = 0x00002000; /* VK_ACCESS_HOST_READ_BIT */
    d->CmdPipelineBarrier(d->cmd, VK_PIPELINE_STAGE_COMPUTE_BIT, 0x00004000,
                          0, 1, &host_bar, 0, NULL, 0, NULL);

    if (d->EndCommandBuffer(d->cmd) != 0) { rc = VK_ERR_NATIVE; goto cleanup; }
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &d->cmd;
    if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) { rc = VK_ERR_NATIVE; goto cleanup; }
    if (d->QueueWaitIdle(d->queue) != 0) { rc = VK_ERR_NATIVE; goto cleanup; }

    uint32_t traps = *d->status_ptr;
    if (traps & 1u) rc = VK_ERR_OOB;
    else if (traps & 2u) rc = VK_ERR_CONV;
    else if (traps & 4u) rc = VK_ERR_ARITH;
    else if (traps & 8u) rc = VK_ERR_PANIC;

cleanup:
    for (uint32_t u = 0; u < nuniq; u++) {
        if (uniq[u].dset) d->FreeDescriptorSets(d->dev, d->desc_pool, 1, &uniq[u].dset);
    }
    free(step_ds);
    return rc;
}

/* =========================================================================
 * PTX-compatible Session / StaticBuffer / DeviceBuffer / Batch Submit API
 * for `pkg/llmserve` (multi-GPU, chunked VRAM uploads, workspace scratch).
 * ========================================================================= */

typedef struct {
    const uint8_t *input;
    uint8_t *output;
    size_t len;
    size_t region;
    size_t offset;
    VkDev *owner;
    size_t workspace;
} VkTransfer;

typedef struct {
    const uint8_t *name;
    size_t name_len;
    const VkTransfer *buf;
    size_t count;
    const uint8_t *params;
    size_t size;
    uint32_t x, y, z;
    uint32_t shape[3];
} VkLaunch;

static int vk_enum_gpu_list(void *lib, VkInstance *out_inst,
                            void (**out_destroy)(VkInstance, const void *),
                            VkPhysicalDevice out_devs[32], uint32_t *out_n,
                            void (**out_get_props)(VkPhysicalDevice, void *),
                            void (**out_get_mem)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *))
{
    void *(*gipa)(VkInstance, const char *) = (void *(*)(VkInstance, const char *))vk_dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) return -1;
    VkResult (*ci)(const VkInstanceCreateInfo *, const void *, VkInstance *) =
        (VkResult (*)(const VkInstanceCreateInfo *, const void *, VkInstance *))gipa(NULL, "vkCreateInstance");
    if (!ci) return -1;
    VkApplicationInfo app; memset(&app, 0, sizeof(app));
    app.sType = VK_STYPE_APPLICATION_INFO; app.pAppName = "bhop"; app.pEngineName = "bhop";
    app.apiVersion = VK_MAKE_VERSION(1, 2, 0);
    VkInstanceCreateInfo ici; memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STYPE_INSTANCE_CREATE_INFO; ici.pAppInfo = &app;
    if (ci(&ici, NULL, out_inst) != 0) return -1;
    *out_destroy = (void (*)(VkInstance, const void *))gipa(*out_inst, "vkDestroyInstance");
    VkResult (*epd)(VkInstance, uint32_t *, VkPhysicalDevice *) =
        (VkResult (*)(VkInstance, uint32_t *, VkPhysicalDevice *))gipa(*out_inst, "vkEnumeratePhysicalDevices");
    *out_get_props = (void (*)(VkPhysicalDevice, void *))gipa(*out_inst, "vkGetPhysicalDeviceProperties");
    *out_get_mem = (void (*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *))gipa(*out_inst, "vkGetPhysicalDeviceMemoryProperties");
    if (!epd || !*out_get_props || !*out_get_mem) { (*out_destroy)(*out_inst, NULL); return -1; }
    uint32_t n = 0;
    if (epd(*out_inst, &n, NULL) != 0 || n == 0) { (*out_destroy)(*out_inst, NULL); return -1; }
    if (n > 32) n = 32;
    VkPhysicalDevice all[32];
    if (epd(*out_inst, &n, all) != 0) { (*out_destroy)(*out_inst, NULL); return -1; }
    uint32_t gpu_n = 0;
    uint8_t pr[824];
    for (uint32_t i = 0; i < n; i++) {
        memset(pr, 0, sizeof(pr));
        (*out_get_props)(all[i], pr);
        uint32_t dtype = 0; memcpy(&dtype, pr + 16, 4);
        if (dtype != VK_DEV_CPU) out_devs[gpu_n++] = all[i];
    }
    if (gpu_n == 0) {
        for (uint32_t i = 0; i < n; i++) out_devs[gpu_n++] = all[i];
    }
    *out_n = gpu_n;
    return 0;
}

uint32_t bhop_vk_device_count(void)
{
    void *lib = vk_dlopen();
    if (!lib) return 0;
    VkInstance inst = NULL;
    void (*destroy)(VkInstance, const void *) = NULL;
    void (*get_props)(VkPhysicalDevice, void *) = NULL;
    void (*get_mem)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *) = NULL;
    VkPhysicalDevice devs[32]; uint32_t n = 0;
    if (vk_enum_gpu_list(lib, &inst, &destroy, devs, &n, &get_props, &get_mem) != 0) {
        vk_dlclose(lib); return 0;
    }
    destroy(inst, NULL);
    vk_dlclose(lib);
    return n;
}

uint64_t bhop_vk_device_memory(uint32_t ordinal)
{
    void *lib = vk_dlopen();
    if (!lib) return 0;
    VkInstance inst = NULL;
    void (*destroy)(VkInstance, const void *) = NULL;
    void (*get_props)(VkPhysicalDevice, void *) = NULL;
    void (*get_mem)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *) = NULL;
    VkPhysicalDevice devs[32]; uint32_t n = 0;
    if (vk_enum_gpu_list(lib, &inst, &destroy, devs, &n, &get_props, &get_mem) != 0 || ordinal >= n) {
        if (inst && destroy) destroy(inst, NULL);
        vk_dlclose(lib); return 0;
    }
    VkPhysicalDeviceMemoryProperties mp;
    memset(&mp, 0, sizeof(mp));
    get_mem(devs[ordinal], &mp);
    uint64_t total = 0;
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) {
        if (mp.memoryHeaps[i].flags & VK_MEM_DEVICE_LOCAL_BIT) total += mp.memoryHeaps[i].size;
    }
    destroy(inst, NULL);
    vk_dlclose(lib);
    return total;
}

uint32_t bhop_vk_device_sm_count(uint32_t ordinal)
{
    void *lib = vk_dlopen();
    if (!lib) return 0;
    VkInstance inst = NULL;
    void (*destroy)(VkInstance, const void *) = NULL;
    void (*get_props)(VkPhysicalDevice, void *) = NULL;
    void (*get_mem)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *) = NULL;
    VkPhysicalDevice devs[32]; uint32_t n = 0;
    if (vk_enum_gpu_list(lib, &inst, &destroy, devs, &n, &get_props, &get_mem) != 0 || ordinal >= n) {
        if (inst && destroy) destroy(inst, NULL);
        vk_dlclose(lib); return 0;
    }
    void *(*gipa)(VkInstance, const char *) = (void *(*)(VkInstance, const char *))vk_dlsym(lib, "vkGetInstanceProcAddr");
    void (*get_props2)(VkPhysicalDevice, void *) =
        gipa ? (void (*)(VkPhysicalDevice, void *))gipa(inst, "vkGetPhysicalDeviceProperties2") : NULL;
    uint32_t sm_count = 0;
    if (get_props2) {
        /* VK_NV_shader_sm_builtins: VkPhysicalDeviceShaderSMBuiltinsPropertiesNV (sType = 1000154001) */
        struct { int32_t sType; void *pNext; uint32_t shaderSMCount; uint32_t shaderWarpsPerSM; } nv_sm;
        memset(&nv_sm, 0, sizeof(nv_sm));
        nv_sm.sType = 1000154001;
        VkPhysicalDeviceProperties2 p2;
        memset(&p2, 0, sizeof(p2));
        p2.sType = VK_STYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &nv_sm;
        get_props2(devs[ordinal], &p2);
        sm_count = nv_sm.shaderSMCount;
    }
    destroy(inst, NULL);
    vk_dlclose(lib);
    return sm_count;
}

int32_t bhop_vk_session_open_device(uint32_t ordinal, VkDev **out_dev)
{
    uint32_t info[8];
    int rc = bhop_vk_open(2, ordinal, out_dev, info);
    return rc == VK_OK ? 0 : -1;
}

int32_t bhop_vk_session_open(VkDev **out_dev)
{
    return bhop_vk_session_open_device(0, out_dev);
}

uint32_t bhop_vk_session_compute_capability(VkDev *d)
{
    if (!d) return 0;
    /* Report 80 when VK_KHR_cooperative_matrix is available (enables FP16/INT8
     * Tensor Core paths without requesting SM 8.9 PTX-only FP8 instructions). */
    return d->has_coop_mat ? 80u : 0u;
}

static int vk_slot_reserve(VkDev *d, VkSlot *sl, size_t need)
{
    if (need == 0) need = 256;
    if (sl->buf && sl->capacity >= need) return 0;
    if (sl->buf) {
        d->DestroyBuffer(d->dev, sl->buf, NULL);
        d->FreeMemory(d->dev, sl->mem, NULL);
        sl->buf = 0; sl->mem = 0; sl->capacity = 0;
    }
    size_t cap = (need + 255u) & ~(size_t)255u;
    int rc = create_raw_buffer(d, cap,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEM_DEVICE_LOCAL_BIT, &sl->buf, &sl->mem);
    if (rc != VK_OK) return 2;
    sl->capacity = cap;
    return 0;
}

static int vk_ensure_regions(VkDev *d, size_t *out_idx)
{
    for (size_t i = 1; i < d->region_cap; i++) {
        if (!d->regions[i].buf) { *out_idx = i; return 0; }
    }
    size_t ncap = d->region_cap ? d->region_cap * 2 : 64;
    VkSlot *nr = (VkSlot *)realloc(d->regions, ncap * sizeof(VkSlot));
    if (!nr) return 2;
    memset(nr + d->region_cap, 0, (ncap - d->region_cap) * sizeof(VkSlot));
    size_t idx = d->region_cap ? d->region_cap : 1;
    d->regions = nr;
    d->region_cap = ncap;
    *out_idx = idx;
    return 0;
}

static int vk_upload_chunked(VkDev *d, VkBuffer dst, size_t dst_off, const uint8_t *src, size_t len)
{
    const size_t CHUNK = 64u * 1024u * 1024u;
    size_t stage_sz = len < CHUNK ? len : CHUNK;
    if (ensure_staging(d, stage_sz) != VK_OK) return 2;
    size_t done = 0;
    while (done < len) {
        size_t n = len - done;
        if (n > CHUNK) n = CHUNK;
        memcpy(d->stage_ptr, src + done, n);
        d->ResetCommandBuffer(d->cmd, 0);
        VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof(bi));
        bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
        if (d->BeginCommandBuffer(d->cmd, &bi) != 0) return 5;
        VkBufferCopy reg = { 0, dst_off + done, n };
        d->CmdCopyBuffer(d->cmd, d->stage_buf, dst, 1, &reg);
        if (d->EndCommandBuffer(d->cmd) != 0) return 5;
        VkSubmitInfo si; memset(&si, 0, sizeof(si));
        si.sType = VK_STYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &d->cmd;
        if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) return 5;
        if (d->QueueWaitIdle(d->queue) != 0) return 5;
        done += n;
    }
    return 0;
}

static int vk_download_chunked(VkDev *d, VkBuffer src, size_t src_off, uint8_t *dst, size_t len)
{
    const size_t CHUNK = 64u * 1024u * 1024u;
    size_t stage_sz = len < CHUNK ? len : CHUNK;
    if (ensure_staging(d, stage_sz) != VK_OK) return 2;
    size_t done = 0;
    while (done < len) {
        size_t n = len - done;
        if (n > CHUNK) n = CHUNK;
        d->ResetCommandBuffer(d->cmd, 0);
        VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof(bi));
        bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
        if (d->BeginCommandBuffer(d->cmd, &bi) != 0) return 5;
        VkBufferCopy reg = { src_off + done, 0, n };
        d->CmdCopyBuffer(d->cmd, src, d->stage_buf, 1, &reg);
        if (d->EndCommandBuffer(d->cmd) != 0) return 5;
        VkSubmitInfo si; memset(&si, 0, sizeof(si));
        si.sType = VK_STYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &d->cmd;
        if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) return 5;
        if (d->QueueWaitIdle(d->queue) != 0) return 5;
        memcpy(dst + done, d->stage_ptr, n);
        done += n;
    }
    return 0;
}

int32_t bhop_vk_upload_static(VkDev *d, const uint8_t *data, size_t size, size_t *out_region)
{
    if (!d || !data || !size || !out_region) return -3;
    size_t idx = 0;
    int rc = vk_ensure_regions(d, &idx);
    if (rc) return rc;
    rc = vk_slot_reserve(d, &d->regions[idx], size);
    if (rc) return rc;
    rc = vk_upload_chunked(d, d->regions[idx].buf, 0, data, size);
    if (rc) {
        d->DestroyBuffer(d->dev, d->regions[idx].buf, NULL);
        d->FreeMemory(d->dev, d->regions[idx].mem, NULL);
        memset(&d->regions[idx], 0, sizeof(VkSlot));
        return rc;
    }
    *out_region = idx;
    return 0;
}

int32_t bhop_vk_zero_region(VkDev *d, size_t region, size_t offset, size_t len)
{
    if (!d || region == 0 || region >= d->region_cap || !d->regions[region].buf) return -3;
    if (len == 0) return 0;
    if (offset > d->regions[region].capacity || len > d->regions[region].capacity - offset) return -3;
    d->ResetCommandBuffer(d->cmd, 0);
    VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
    if (d->BeginCommandBuffer(d->cmd, &bi) != 0) return 5;
    size_t fill_off = offset & ~(size_t)3u;
    size_t fill_len = ((offset + len + 3u) & ~(size_t)3u) - fill_off;
    d->CmdFillBuffer(d->cmd, d->regions[region].buf, fill_off, fill_len, 0);
    if (d->EndCommandBuffer(d->cmd) != 0) return 5;
    VkSubmitInfo si; memset(&si, 0, sizeof(si));
    si.sType = VK_STYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &d->cmd;
    if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) return 5;
    if (d->QueueWaitIdle(d->queue) != 0) return 5;
    return 0;
}

int32_t bhop_vk_zeros(VkDev *d, size_t size, size_t *out_region)
{
    if (!d || !out_region) return -3;
    size_t idx = 0;
    int rc = vk_ensure_regions(d, &idx);
    if (rc) return rc;
    rc = vk_slot_reserve(d, &d->regions[idx], size ? size : 256);
    if (rc) return rc;
    if (size > 0) {
        rc = bhop_vk_zero_region(d, idx, 0, size);
        if (rc) return rc;
    }
    *out_region = idx;
    return 0;
}

void bhop_vk_drop_region(VkDev *d, size_t region)
{
    if (!d || region == 0 || region >= d->region_cap) return;
    if (d->regions[region].buf) d->DestroyBuffer(d->dev, d->regions[region].buf, NULL);
    if (d->regions[region].mem) d->FreeMemory(d->dev, d->regions[region].mem, NULL);
    memset(&d->regions[region], 0, sizeof(VkSlot));
}

int32_t bhop_vk_download_region(VkDev *d, size_t region, size_t offset, uint8_t *dst, size_t len)
{
    if (!d || region == 0 || region >= d->region_cap || !d->regions[region].buf) return -3;
    if (len == 0) return 0;
    if (offset > d->regions[region].capacity || len > d->regions[region].capacity - offset) return -3;
    return vk_download_chunked(d, d->regions[region].buf, offset, dst, len);
}

int32_t bhop_vk_upload_region(VkDev *d, size_t region, size_t offset, const uint8_t *src, size_t len)
{
    if (!d || region == 0 || region >= d->region_cap || !d->regions[region].buf) return -3;
    if (len == 0) return 0;
    if (offset > d->regions[region].capacity || len > d->regions[region].capacity - offset) return -3;
    return vk_upload_chunked(d, d->regions[region].buf, offset, src, len);
}

int32_t bhop_vk_copy_region(VkDev *d, size_t dst_region, size_t dst_off, size_t src_region, size_t src_off, size_t len)
{
    if (!d || dst_region == 0 || dst_region >= d->region_cap || !d->regions[dst_region].buf) return -3;
    if (src_region == 0 || src_region >= d->region_cap || !d->regions[src_region].buf) return -3;
    if (len == 0) return 0;
    d->ResetCommandBuffer(d->cmd, 0);
    VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
    if (d->BeginCommandBuffer(d->cmd, &bi) != 0) return 5;
    VkBufferCopy reg = { src_off, dst_off, len };
    d->CmdCopyBuffer(d->cmd, d->regions[src_region].buf, d->regions[dst_region].buf, 1, &reg);
    if (d->EndCommandBuffer(d->cmd) != 0) return 5;
    VkSubmitInfo si; memset(&si, 0, sizeof(si));
    si.sType = VK_STYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &d->cmd;
    if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) return 5;
    if (d->QueueWaitIdle(d->queue) != 0) return 5;
    return 0;
}

static VkKernCacheEntry *vk_get_cached_entry(VkDev *d, const uint8_t *name, size_t len, const uint32_t wg[3], int *out_rc)
{
    for (VkKernCacheEntry *kc = d->kcache; kc; kc = kc->next) {
        if (kc->name_len == len && memcmp(kc->name, name, len) == 0 &&
            kc->wg[0] == wg[0] && kc->wg[1] == wg[1] && kc->wg[2] == wg[2]) {
            *out_rc = 0;
            return kc;
        }
    }
    VkKern *k = NULL;
    int rc = bhop_vk_prepare(d, name, len, wg, &k);
    if (rc != VK_OK) {
        if (rc == VK_ERR_MISSING) *out_rc = -2;
        else *out_rc = 5;
        return NULL;
    }
    VkKernCacheEntry *ne = (VkKernCacheEntry *)calloc(1, sizeof(VkKernCacheEntry));
    ne->name = (char *)malloc(len + 1);
    memcpy(ne->name, name, len); ne->name[len] = 0;
    ne->name_len = len;
    ne->wg[0] = wg[0]; ne->wg[1] = wg[1]; ne->wg[2] = wg[2];
    ne->k = k;
    ne->next = d->kcache;
    d->kcache = ne;
    *out_rc = 0;
    return ne;
}

static uint64_t vk_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int vk_ensure_slots(VkDev *d, size_t need)
{
    if (need <= d->slot_cap) return 0;
    VkSlot *ns = (VkSlot *)realloc(d->slots, need * sizeof(VkSlot));
    if (!ns) return 2;
    memset(ns + d->slot_cap, 0, (need - d->slot_cap) * sizeof(VkSlot));
    d->slots = ns;
    d->slot_cap = need;
    return 0;
}

int32_t bhop_vk_submit(VkDev *d, const VkLaunch *launches, size_t count)
{
    if (!d || !count) return -3;
    const char *prof_env = getenv("BHOP_VK_PROFILE");
    int prof_mode = (prof_env && prof_env[0]) ? atoi(prof_env) : 0;
    VkKernCacheEntry **entries = (VkKernCacheEntry **)calloc(count, sizeof(VkKernCacheEntry *));
    VkKern **kerns = (VkKern **)calloc(count, sizeof(VkKern *));
    if (!kerns || !entries) { free(kerns); free(entries); return 2; }

    size_t bindings = 0, max_ws = 0, total_in = 0, total_out = 0;
    int rc = 0;
    for (size_t j = 0; j < count; j++) {
        const VkLaunch *l = &launches[j];
        if (!l->x || !l->y || !l->z) { free(kerns); free(entries); return (count == 1) ? 0 : -3; }
        uint32_t wg[3];
        if (l->shape[0]) {
            wg[0] = l->shape[0]; wg[1] = l->shape[1] ? l->shape[1] : 1; wg[2] = l->shape[2] ? l->shape[2] : 1;
        } else {
            wg[0] = 128; wg[1] = 1; wg[2] = 1;
        }
        entries[j] = vk_get_cached_entry(d, l->name, l->name_len, wg, &rc);
        if (!entries[j]) { free(kerns); free(entries); return rc; }
        kerns[j] = entries[j]->k;
        if (l->count != kerns[j]->num_buffers || l->size < kerns[j]->args_size || l->size > ((kerns[j]->args_size + 7u) & ~7u)) {
            free(kerns); free(entries); return -3;
        }
        bindings += l->count;
        for (size_t i = 0; i < l->count; i++) {
            const VkTransfer *t = &l->buf[i];
            if (t->workspace > max_ws) max_ws = t->workspace;
            if (t->input && t->len) total_in += (t->len + 15u) & ~(size_t)15u;
            if (t->output && t->len) total_out += (t->len + 15u) & ~(size_t)15u;
        }
    }

    size_t need_slots = 1 + 2 * (bindings > max_ws ? bindings : max_ws) + 2;
    if ((rc = vk_ensure_slots(d, need_slots))) { free(kerns); return rc; }

    /* Reserve workspace and host-transfer device buffers before recording. */
    size_t bind_idx = 0;
    for (size_t j = 0; j < count; j++) {
        for (size_t i = 0; i < launches[j].count; i++) {
            const VkTransfer *t = &launches[j].buf[i];
            if (t->region) {
                if (t->owner != d || t->region >= d->region_cap || !d->regions[t->region].buf) { free(kerns); return -3; }
            } else if (t->workspace) {
                size_t sl = 2 * t->workspace - 1;
                if ((rc = vk_slot_reserve(d, &d->slots[sl], t->offset + t->len))) { free(kerns); return rc; }
            } else if (t->len > 0) {
                size_t sl = 2 * (bind_idx + 1);
                if ((rc = vk_slot_reserve(d, &d->slots[sl], t->len))) { free(kerns); return rc; }
            }
            bind_idx++;
        }
    }

    size_t stage_need = total_in + total_out;
    if (stage_need > 0 && ensure_staging(d, stage_need) != VK_OK) { free(kerns); return 2; }

    /* Copy host inputs into staging buffer. */
    size_t in_off = 0;
    for (size_t j = 0; j < count; j++) {
        for (size_t i = 0; i < launches[j].count; i++) {
            const VkTransfer *t = &launches[j].buf[i];
            if (!t->region && t->input && t->len) {
                memcpy((uint8_t *)d->stage_ptr + in_off, t->input, t->len);
                in_off += (t->len + 15u) & ~(size_t)15u;
            }
        }
    }

    d->ResetDescriptorPool(d->dev, d->desc_pool_submit, 0);
    *d->status_ptr = 0;

    d->ResetCommandBuffer(d->cmd, 0);
    VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = VK_CMD_BUF_ONE_TIME_SUBMIT_BIT;
    if (d->BeginCommandBuffer(d->cmd, &bi) != 0) { free(kerns); return 5; }

    /* Record staging -> device copies for host inputs. */
    in_off = 0;
    bind_idx = 0;
    int any_in = 0;
    for (size_t j = 0; j < count; j++) {
        for (size_t i = 0; i < launches[j].count; i++) {
            const VkTransfer *t = &launches[j].buf[i];
            if (!t->region && t->input && t->len) {
                size_t sl = t->workspace ? (2 * t->workspace - 1) : (2 * (bind_idx + 1));
                size_t dst_off = t->workspace ? t->offset : 0;
                VkBufferCopy reg = { in_off, dst_off, t->len };
                d->CmdCopyBuffer(d->cmd, d->stage_buf, d->slots[sl].buf, 1, &reg);
                in_off += (t->len + 15u) & ~(size_t)15u;
                any_in = 1;
            }
            bind_idx++;
        }
    }
    if (any_in) {
        VkMemoryBarrier tb; memset(&tb, 0, sizeof(tb));
        tb.sType = VK_STYPE_MEMORY_BARRIER;
        tb.srcAccessMask = 0x00001000; /* TRANSFER_WRITE */
        tb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        d->CmdPipelineBarrier(d->cmd, 0x00001000 /* TRANSFER */, VK_PIPELINE_STAGE_COMPUTE_BIT,
                              0, 1, &tb, 0, NULL, 0, NULL);
    }

    VkMemoryBarrier cbar; memset(&cbar, 0, sizeof(cbar));
    cbar.sType = VK_STYPE_MEMORY_BARRIER;
    cbar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    cbar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    VkPipeline cur_pipe = 0;
    uint64_t align_mask = d->min_sbo_align - 1;
    typedef struct { VkBuffer buf; uint64_t lo; uint64_t hi; } VkBufSpan;
    VkBufSpan dirty_spans[64];
    VkBufSpan read_spans[64];
    size_t n_dirty = 0, n_read = 0;
    bind_idx = 0;
    for (size_t j = 0; j < count; j++) {
        const VkLaunch *l = &launches[j];
        VkKern *k = kerns[j];

        /* Sound RAW + WAW + WAR hazard detection: emit vkCmdPipelineBarrier only when
           dispatch j overlaps a buffer range written (or read, for WAR) since last barrier. */
        VkBufSpan cur_spans[16];
        int need_bar = 0;
        for (uint32_t i = 0; i < k->num_buffers; i++) {
            const VkTransfer *t = &l->buf[i];
            VkBuffer vbuf = d->dummy_buf;
            uint64_t boff = 0, blen = t->len;
            if (blen > 0) {
                if (t->region) { vbuf = d->regions[t->region].buf; boff = t->offset; }
                else if (t->workspace) { vbuf = d->slots[2 * t->workspace - 1].buf; boff = t->offset; }
                else { vbuf = d->slots[2 * (bind_idx + i + 1)].buf; boff = 0; }
            }
            cur_spans[i].buf = vbuf;
            cur_spans[i].lo = boff;
            cur_spans[i].hi = boff + (blen > 0 ? blen : 4u);
            if (blen == 0) continue;
            int is_wr = (int)((k->write_mask >> i) & 1u);
            for (size_t di = 0; di < n_dirty && !need_bar; di++) {
                if (dirty_spans[di].buf == vbuf && cur_spans[i].lo < dirty_spans[di].hi && dirty_spans[di].lo < cur_spans[i].hi) {
                    need_bar = 1;
                }
            }
            if (is_wr && !need_bar) {
                for (size_t ri = 0; ri < n_read; ri++) {
                    if (read_spans[ri].buf == vbuf && cur_spans[i].lo < read_spans[ri].hi && read_spans[ri].lo < cur_spans[i].hi) {
                        need_bar = 1;
                        break;
                    }
                }
            }
        }
        if (n_dirty + k->num_buffers > 64 || n_read + k->num_buffers > 64) {
            if (j > 0) need_bar = 1;
        }
        if (need_bar) {
            d->CmdPipelineBarrier(d->cmd, VK_PIPELINE_STAGE_COMPUTE_BIT, VK_PIPELINE_STAGE_COMPUTE_BIT,
                                  0, 1, &cbar, 0, NULL, 0, NULL);
            n_dirty = 0;
            n_read = 0;
        }
        for (uint32_t i = 0; i < k->num_buffers; i++) {
            if (l->buf[i].len == 0) continue;
            if ((k->write_mask >> i) & 1u) {
                if (n_dirty < 64) dirty_spans[n_dirty++] = cur_spans[i];
            } else {
                if (n_read < 64) read_spans[n_read++] = cur_spans[i];
            }
        }
        VkDescriptorSet dset = 0;
        VkDescriptorSetAllocateInfo dsai; memset(&dsai, 0, sizeof(dsai));
        dsai.sType = VK_STYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = d->desc_pool_submit;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &k->dsl;
        if (d->AllocateDescriptorSets(d->dev, &dsai, &dset) != 0) { free(kerns); return 2; }

        VkDescriptorBufferInfo dbis[17];
        VkWriteDescriptorSet writes[17];
        memset(writes, 0, sizeof(writes));
        dbis[0].buffer = d->status_buf; dbis[0].offset = 0; dbis[0].range = 4;
        writes[0].sType = VK_STYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = dset; writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1; writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[0].pBufferInfo = &dbis[0];

        uint32_t gx, gy, gz, grid_x, grid_y, grid_z;
        if (l->shape[0]) {
            gx = l->x; gy = l->y; gz = l->z;
            grid_x = gx * k->wg[0]; grid_y = gy * k->wg[1]; grid_z = gz * k->wg[2];
        } else {
            gx = (l->x + k->wg[0] - 1u) / k->wg[0]; gy = l->y; gz = l->z;
            grid_x = l->x; grid_y = l->y; grid_z = l->z;
        }

        uint8_t pc[256];
        memset(pc, 0, sizeof(pc));
        memcpy(pc + 0, &grid_x, 4);
        memcpy(pc + 4, &grid_y, 4);
        memcpy(pc + 8, &grid_z, 4);
        uint32_t base_pack_off = 16u + k->num_buffers * 4u;

        for (uint32_t i = 0; i < k->num_buffers; i++) {
            const VkTransfer *t = &l->buf[i];
            VkBuffer vbuf = d->dummy_buf;
            uint64_t boff = 0;
            uint64_t blen = t->len;
            if (blen > 0) {
                if (t->region) { vbuf = d->regions[t->region].buf; boff = t->offset; }
                else if (t->workspace) { vbuf = d->slots[2 * t->workspace - 1].buf; boff = t->offset; }
                else { vbuf = d->slots[2 * (bind_idx + 1)].buf; boff = 0; }
            }
            uint64_t aligned_off = boff & ~align_mask;
            uint32_t delta = (uint32_t)(boff - aligned_off);
            uint64_t range = blen > 0 ? ((delta + blen + 3u) & ~(uint64_t)3u) : 4u;
            dbis[i + 1].buffer = vbuf;
            dbis[i + 1].offset = aligned_off;
            dbis[i + 1].range = range;
            writes[i + 1].sType = VK_STYPE_WRITE_DESCRIPTOR_SET;
            writes[i + 1].dstSet = dset; writes[i + 1].dstBinding = i + 1;
            writes[i + 1].descriptorCount = 1; writes[i + 1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i + 1].pBufferInfo = &dbis[i + 1];

            uint32_t blen32 = (uint32_t)blen;
            memcpy(pc + 16u + i * 4u, &blen32, 4);
            pc[base_pack_off + i] = (uint8_t)(delta & 0xFFu);
            bind_idx++;
        }
        uint32_t hdr_end = (base_pack_off + ((k->num_buffers + 3u) / 4u) * 4u + 7u) & ~7u;
        if (k->args_size > 0 && l->params) {
            memcpy(pc + hdr_end, l->params, k->args_size);
        }
        d->UpdateDescriptorSets(d->dev, k->num_buffers + 1, writes, 0, NULL);

        if (k->pipe != cur_pipe) {
            d->CmdBindPipeline(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k->pipe);
            cur_pipe = k->pipe;
        }
        d->CmdBindDescriptorSets(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k->layout, 0, 1, &dset, 0, NULL);
        d->CmdPushConstants(d->cmd, k->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, k->pc_size, pc);
        d->CmdDispatch(d->cmd, gx, gy, gz);
        if (prof_mode >= 2) {
            if (d->EndCommandBuffer(d->cmd) != 0) { free(kerns); free(entries); return 5; }
            VkSubmitInfo psi; memset(&psi, 0, sizeof(psi));
            psi.sType = VK_STYPE_SUBMIT_INFO; psi.commandBufferCount = 1; psi.pCommandBuffers = &d->cmd;
            uint64_t pt0 = vk_now_ns();
            if (d->QueueSubmit(d->queue, 1, &psi, 0) != 0) { free(kerns); free(entries); return 5; }
            if (d->QueueWaitIdle(d->queue) != 0) { free(kerns); free(entries); return 5; }
            entries[j]->prof_ns += vk_now_ns() - pt0;
            entries[j]->prof_calls += 1;
            d->ResetCommandBuffer(d->cmd, 0);
            if (d->BeginCommandBuffer(d->cmd, &bi) != 0) { free(kerns); free(entries); return 5; }
            cur_pipe = 0;
        }
    }

    /* Record device -> staging copies for host outputs. */
    if (total_out > 0) {
        VkMemoryBarrier ob; memset(&ob, 0, sizeof(ob));
        ob.sType = VK_STYPE_MEMORY_BARRIER;
        ob.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ob.dstAccessMask = 0x00000800; /* TRANSFER_READ */
        d->CmdPipelineBarrier(d->cmd, VK_PIPELINE_STAGE_COMPUTE_BIT, 0x00001000 /* TRANSFER */,
                              0, 1, &ob, 0, NULL, 0, NULL);
        size_t out_off = total_in;
        bind_idx = 0;
        for (size_t j = 0; j < count; j++) {
            for (size_t i = 0; i < launches[j].count; i++) {
                const VkTransfer *t = &launches[j].buf[i];
                if (!t->region && t->output && t->len) {
                    size_t sl = 2 * (bind_idx + 1);
                    VkBufferCopy reg = { 0, out_off, t->len };
                    d->CmdCopyBuffer(d->cmd, d->slots[sl].buf, d->stage_buf, 1, &reg);
                    out_off += (t->len + 15u) & ~(size_t)15u;
                }
                bind_idx++;
            }
        }
    }

    VkMemoryBarrier hbar; memset(&hbar, 0, sizeof(hbar));
    hbar.sType = VK_STYPE_MEMORY_BARRIER;
    hbar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | 0x00001000;
    hbar.dstAccessMask = 0x00002000; /* HOST_READ */
    d->CmdPipelineBarrier(d->cmd, VK_PIPELINE_STAGE_COMPUTE_BIT | 0x00001000, 0x00004000 /* HOST */,
                          0, 1, &hbar, 0, NULL, 0, NULL);

    if (d->EndCommandBuffer(d->cmd) != 0) { free(kerns); return 5; }
    VkSubmitInfo si; memset(&si, 0, sizeof(si));
    si.sType = VK_STYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &d->cmd;
    if (d->QueueSubmit(d->queue, 1, &si, 0) != 0) { free(kerns); return 5; }
    if (d->QueueWaitIdle(d->queue) != 0) { free(kerns); return 5; }

    uint32_t traps = *d->status_ptr;
    if (traps != 0) {
        free(kerns);
        return -4;
    }

    if (total_out > 0) {
        size_t out_off = total_in;
        for (size_t j = 0; j < count; j++) {
            for (size_t i = 0; i < launches[j].count; i++) {
                const VkTransfer *t = &launches[j].buf[i];
                if (!t->region && t->output && t->len) {
                    memcpy(t->output, (uint8_t *)d->stage_ptr + out_off, t->len);
                    out_off += (t->len + 15u) & ~(size_t)15u;
                }
            }
        }
    }

    free(kerns);
    free(entries);
    return 0;
}
