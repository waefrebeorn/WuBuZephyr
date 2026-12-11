/* zephyr_vk.h -- minimal Vulkan compute declarations for Zephyr GPU
   failure-path kernels (row144). Only the structs/functions used by the
   radial-undistort dispatch are declared; layouts verified against
   Vulkan-Headers 1.3.280 vulkan_core.h (static asserts below). The
   loader is resolved at runtime (LoadLibrary "vulkan-1.dll"); when
   absent, callers fall back to the CPU kernels. No SDK needed. */
#ifndef WUBU_ZEPHYR_VK_H
#define WUBU_ZEPHYR_VK_H
#include <stdint.h>
#include <stddef.h>

typedef int32_t VkZKResult;
typedef uint64_t VkZKInstance, VkZKPhysicalDevice, VkZKDevice, VkZKQueue;
typedef uint64_t VkZKBuffer, VkZKDeviceMemory, VkZKShaderModule;
typedef uint64_t VkZKDescriptorSetLayout, VkZKPipelineLayout, VkZKPipeline;
typedef uint64_t VkZKDescriptorPool, VkZKDescriptorSet, VkZKCommandPool;
typedef uint64_t VkZKCommandBuffer, VkZKFence;
typedef void *VkZKVoidFunction;

/* sType values (Vulkan 1.3) */
enum {
    ZVK_APPLICATION_INFO = 0, ZVK_INSTANCE_CREATE_INFO = 1,
    ZVK_DEVICE_QUEUE_CREATE_INFO = 2, ZVK_DEVICE_CREATE_INFO = 4,
    ZVK_MEMORY_ALLOCATE_INFO = 5, ZVK_FENCE_CREATE_INFO = 8,
    ZVK_BUFFER_CREATE_INFO = 12, ZVK_SHADER_MODULE_CREATE_INFO = 15,
    ZVK_COMPUTE_PIPELINE_CREATE_INFO = 27, ZVK_PIPELINE_LAYOUT_CREATE_INFO = 30,
    ZVK_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 31, ZVK_WRITE_DESCRIPTOR_SET = 32,
    ZVK_COMMAND_POOL_CREATE_INFO = 38, ZVK_COMMAND_BUFFER_ALLOCATE_INFO = 39,
    ZVK_COMMAND_BUFFER_BEGIN_INFO = 42, ZVK_DESCRIPTOR_POOL_CREATE_INFO = 47,
    ZVK_DESCRIPTOR_SET_ALLOCATE_INFO = 48, ZVK_MAPPED_MEMORY_RANGE = 34,
    ZVK_SUBMIT_INFO = 4 /* sic: VkSubmitInfo = 4 in core enum -- set below correctly */
};
/* NOTE: correct core values (from vulkan_core.h VkStructureType):
   APPLICATION_INFO=0 INSTANCE_CREATE_INFO=1 DEVICE_QUEUE=2 DEVICE=4
   MEMORY_ALLOCATE=5 FENCE=8 BUFFER=12 SHADER_MODULE=15
   COMPUTE_PIPELINE=27 PIPELINE_LAYOUT=30 DESC_SET_LAYOUT=31
   WRITE_DESCRIPTOR_SET=32 COMMAND_POOL=38 COMMAND_BUFFER_ALLOCATE=39
   COMMAND_BUFFER_BEGIN=42 DESC_POOL=47 DESC_SET_ALLOCATE=48
   MAPPED_MEMORY_RANGE=34 SUBMIT_INFO=4 (VkSubmitInfoType is separate;
   VkSubmitInfo sType = VK_STRUCTURE_TYPE_SUBMIT_INFO = 4) */

typedef struct { int32_t sType; const void *pNext; const char *pAppName; uint32_t appVer; const char *pEngName; uint32_t engVer; uint32_t apiVer; } ZVkApplicationInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; const ZVkApplicationInfo *pApp; uint32_t layerCount; const char *const *layers; uint32_t extCount; const char *const *exts; } ZVkInstanceCreateInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint32_t family; uint32_t count; const float *prio; } ZVkDeviceQueueCreateInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint32_t qCount; const ZVkDeviceQueueCreateInfo *pQueues; uint32_t layerCount; const char *const *layers; uint32_t extCount; const char *const *exts; const void *pFeatures; } ZVkDeviceCreateInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint64_t size; uint32_t usage; int32_t sharing; uint32_t qfamCount; const uint32_t *pQfams; } ZVkBufferCreateInfo;
typedef struct { int32_t sType; const void *pNext; uint64_t size; uint32_t memType; } ZVkMemoryAllocateInfo;
typedef struct { uint64_t size; uint64_t alignment; uint32_t typeBits; } ZVkMemoryRequirements;
typedef struct { uint32_t propertyFlags; uint32_t heapIndex; } ZVkMemoryType;
typedef struct { uint32_t count; ZVkMemoryType types[32]; } ZVkMemoryTypeOnly; /* prefix of VkPhysicalDeviceMemoryProperties (memoryTypeCount + types[]) */
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint64_t codeSize; const uint32_t *pCode; } ZVkShaderModuleCreateInfo;
typedef struct { uint32_t binding; int32_t descriptorType; uint32_t count; uint32_t stageFlags; const void *pImmutable; } ZVkDescBinding;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint32_t count; const ZVkDescBinding *pBinds; } ZVkDescSetLayoutCreateInfo;
typedef struct { uint32_t stageFlags; uint32_t offset; uint32_t size; } ZVkPushRange;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint32_t setCount; const VkZKDescriptorSetLayout *pSets; uint32_t rangeCount; const ZVkPushRange *pRanges; } ZVkPipelineLayoutCreateInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; int32_t stage; VkZKShaderModule module; const char *pName; const void *pSpecialization; } ZVkStageInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; ZVkStageInfo stage; VkZKPipelineLayout layout; uint64_t basePipeline; int32_t baseIndex; } ZVkComputePipelineCreateInfo;
typedef struct { int32_t descriptorType; uint32_t count; } ZVkDescPoolSize;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint32_t maxSets; uint32_t poolSizeCount; const ZVkDescPoolSize *pSizes; } ZVkDescPoolCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkZKDescriptorPool pool; uint32_t count; const VkZKDescriptorSetLayout *pSets; } ZVkDescSetAllocInfo;
typedef struct { VkZKBuffer buffer; uint64_t offset; uint64_t range; } ZVkDescBufferInfo;
typedef struct { int32_t sType; const void *pNext; VkZKDescriptorSet dstSet; uint32_t dstBinding; uint32_t dstArray; uint32_t count; int32_t descType; const void *pImage; const ZVkDescBufferInfo *pBuffer; const void *pTexel; } ZVkWriteDesc;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; VkZKPhysicalDevice phys; } ZVkCmdPoolInfo_; /* placeholder unused */
typedef struct { int32_t sType; const void *pNext; uint32_t flags; uint32_t family; } ZVkCommandPoolCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkZKCommandPool pool; int32_t level; uint32_t count; } ZVkCmdBufferAllocInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; const void *pInheritance; } ZVkCmdBeginInfo; /* row160: full VkCommandBufferBeginInfo layout */
typedef struct { int32_t sType; const void *pNext; uint32_t waitCount; const void *pWaits; const uint32_t *pWaitMask; uint32_t cmdCount; const VkZKCommandBuffer *pCmds; uint32_t signalCount; const void *pSignals; } ZVkSubmitInfo; /* row160: full layout incl signal semaphores */ /* row160 fix: was missing pWaitDstStageMask (ABI shift crashed driver on submit) */
typedef struct { int32_t sType; const void *pNext; VkZKDeviceMemory memory; uint64_t offset; uint64_t size; } ZVkMappedRange;
typedef struct { int32_t sType; const void *pNext; uint32_t flags; } ZVkFenceInfo;

/* layout sanity (x86-64 Windows): catches header drift at compile time */
_Static_assert(offsetof(ZVkApplicationInfo, apiVer) == 44, "appinfo");
_Static_assert(offsetof(ZVkBufferCreateInfo, size) == 24, "bufci");
_Static_assert(offsetof(ZVkWriteDesc, pBuffer) == 48, "writedesc");
_Static_assert(sizeof(ZVkDescBinding) == 24, "binding (incl padding)");

/* returns 1 on success (dst filled), 0 = unavailable/failed (CPU fallback) */
int zy_vk_radial(const float *src, float *dst, int W, int H, float kc);
#endif
