/**
 * Copyright 2025-2026 Angel-Leduc TA
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "device.h"

#include "pigment_vk.h"
#include "queue.h"

#include "internal.h"

static const VkQueueFlags QUEUE_USEFUL_FLAGS = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;

static const PQueueRequest DEFAULT_QUEUE_REQUESTS[] = {
    {.required = P_QUEUE_GRAPHICS_BIT, .count = 1, .priority = 1.0f},
    { .required = P_QUEUE_COMPUTE_BIT, .count = 1, .priority = 1.0f},
    {.required = P_QUEUE_TRANSFER_BIT, .count = 1, .priority = 1.0f},
};

#define DEFAULT_QUEUE_REQUEST_COUNT (sizeof(DEFAULT_QUEUE_REQUESTS) / sizeof(DEFAULT_QUEUE_REQUESTS[0]))

typedef struct ResolvedQueue {
    uint32_t family;
    uint32_t queue_index_in_family;
    float priority;
} ResolvedQueue;

// The Vulkan structures may end with padding after their last feature bit.
#define FEATURE_SIZE(type, last) (offsetof(type, last) + sizeof(VkBool32))
#define VK11_FEATURE_SIZE FEATURE_SIZE(VkPhysicalDeviceVulkan11Features, shaderDrawParameters)
#define VK12_FEATURE_SIZE FEATURE_SIZE(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId)
#define VK13_FEATURE_SIZE FEATURE_SIZE(VkPhysicalDeviceVulkan13Features, maintenance4)

static const VkPhysicalDeviceFeatures PIGMENT_REQ_FEATURES = {
    .shaderSampledImageArrayDynamicIndexing = VK_TRUE,
};

typedef struct RequiredVulkan12Features {
    const char* extension;
    VkPhysicalDeviceVulkan12Features features;
} RequiredVulkan12Features;

// Pigment requires these Vulkan 1.2 features.
// On Vulkan 1.1, enable the extension listed for each entry.
static const RequiredVulkan12Features REQUIRED_VULKAN12_FEATURES[] = {
    {
     .extension = VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
     .features  = {
     .descriptorIndexing                           = VK_TRUE,
     .shaderSampledImageArrayNonUniformIndexing    = VK_TRUE,
     .descriptorBindingPartiallyBound              = VK_TRUE,
     .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
     .runtimeDescriptorArray                       = VK_TRUE,
     },
     },
    {
     .extension = VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
     .features  = {.bufferDeviceAddress = VK_TRUE},
     },
    {
     .extension = VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
     .features  = {.timelineSemaphore = VK_TRUE},
     },
};

enum {
    REQUIRED_VULKAN12_GROUP_COUNT = sizeof(REQUIRED_VULKAN12_FEATURES) / sizeof(*REQUIRED_VULKAN12_FEATURES),
};

// The Vulkan11 aggregate is itself a Vulkan 1.2 structure. Use the
// individual feature structures on a 1.1 device.
#define DEVICE_FEATURES_11(X)                           \
    X(storage16, storageBuffer16BitAccess)              \
    X(storage16, uniformAndStorageBuffer16BitAccess)    \
    X(storage16, storagePushConstant16)                 \
    X(storage16, storageInputOutput16)                  \
    X(multiview, multiview)                             \
    X(multiview, multiviewGeometryShader)               \
    X(multiview, multiviewTessellationShader)           \
    X(variable_pointers, variablePointersStorageBuffer) \
    X(variable_pointers, variablePointers)              \
    X(protected_memory, protectedMemory)                \
    X(ycbcr, samplerYcbcrConversion)                    \
    X(draw_parameters, shaderDrawParameters)

#define DEVICE_DESCRIPTOR_FEATURES(X)                               \
    X(indexing, shaderInputAttachmentArrayDynamicIndexing)          \
    X(indexing, shaderUniformTexelBufferArrayDynamicIndexing)       \
    X(indexing, shaderStorageTexelBufferArrayDynamicIndexing)       \
    X(indexing, shaderUniformBufferArrayNonUniformIndexing)         \
    X(indexing, shaderSampledImageArrayNonUniformIndexing)          \
    X(indexing, shaderStorageBufferArrayNonUniformIndexing)         \
    X(indexing, shaderStorageImageArrayNonUniformIndexing)          \
    X(indexing, shaderInputAttachmentArrayNonUniformIndexing)       \
    X(indexing, shaderUniformTexelBufferArrayNonUniformIndexing)    \
    X(indexing, shaderStorageTexelBufferArrayNonUniformIndexing)    \
    X(indexing, descriptorBindingUniformBufferUpdateAfterBind)      \
    X(indexing, descriptorBindingSampledImageUpdateAfterBind)       \
    X(indexing, descriptorBindingStorageImageUpdateAfterBind)       \
    X(indexing, descriptorBindingStorageBufferUpdateAfterBind)      \
    X(indexing, descriptorBindingUniformTexelBufferUpdateAfterBind) \
    X(indexing, descriptorBindingStorageTexelBufferUpdateAfterBind) \
    X(indexing, descriptorBindingUpdateUnusedWhilePending)          \
    X(indexing, descriptorBindingPartiallyBound)                    \
    X(indexing, descriptorBindingVariableDescriptorCount)           \
    X(indexing, runtimeDescriptorArray)

#define DEVICE_FEATURES_12(X)                    \
    DEVICE_DESCRIPTOR_FEATURES(X)                \
    X(address, bufferDeviceAddress)              \
    X(address, bufferDeviceAddressCaptureReplay) \
    X(address, bufferDeviceAddressMultiDevice)   \
    X(timeline, timelineSemaphore)

#define DEVICE_FEATURES_13(X)      \
    X(rendering, dynamicRendering) \
    X(sync2, synchronization2)     \
    X(maintenance4, maintenance4)

typedef struct DeviceFeatureChain {
    VkPhysicalDeviceFeatures2 features;
    VkPhysicalDeviceVulkan11Features vk11;
    VkPhysicalDeviceVulkan12Features vk12;
    VkPhysicalDeviceVulkan13Features vk13;
    VkPhysicalDevice16BitStorageFeatures storage16;
    VkPhysicalDeviceMultiviewFeatures multiview;
    VkPhysicalDeviceVariablePointersFeatures variable_pointers;
    VkPhysicalDeviceProtectedMemoryFeatures protected_memory;
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr;
    VkPhysicalDeviceShaderDrawParametersFeatures draw_parameters;
    VkPhysicalDeviceDescriptorIndexingFeatures indexing;
    VkPhysicalDeviceBufferDeviceAddressFeatures address;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline;
    VkPhysicalDeviceDynamicRenderingFeatures rendering;
    VkPhysicalDeviceSynchronization2Features sync2;
    VkPhysicalDeviceMaintenance4Features maintenance4;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dynamic_state;
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT dynamic_state2;
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh;
} DeviceFeatureChain;

static uint32_t device_api_version(Pigment* pigment, VkPhysicalDevice device)
{
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(device, &properties);
    return properties.apiVersion < pigment->instance->api_version ? properties.apiVersion : pigment->instance->api_version;
}

static PBool device_extension_enabled(const ExtensionList* extensions, const char* name)
{
    return name_in_list(extensions->names, extensions->size, name);
}

static void init_device_feature_chain(DeviceFeatureChain* chain, uint32_t version, const ExtensionList* extensions)
{
    chain->features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
#define ADD_FEATURE(member, type)                         \
    do                                                    \
    {                                                     \
        chain->member.sType   = VK_STRUCTURE_TYPE_##type; \
        chain->member.pNext   = chain->features.pNext;    \
        chain->features.pNext = &chain->member;           \
    }                                                     \
    while(0)

    if(version >= VK_API_VERSION_1_2)
    {
        ADD_FEATURE(vk11, PHYSICAL_DEVICE_VULKAN_1_1_FEATURES);
        ADD_FEATURE(vk12, PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    }
    else
    {
        ADD_FEATURE(storage16, PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES);
        ADD_FEATURE(multiview, PHYSICAL_DEVICE_MULTIVIEW_FEATURES);
        ADD_FEATURE(variable_pointers, PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES);
        ADD_FEATURE(protected_memory, PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES);
        ADD_FEATURE(ycbcr, PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES);
        ADD_FEATURE(draw_parameters, PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES);
        ADD_FEATURE(indexing, PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES);
        ADD_FEATURE(address, PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES);
        ADD_FEATURE(timeline, PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
    }

    if(version >= VK_API_VERSION_1_3)
    {
        ADD_FEATURE(vk13, PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    }
    else
    {
        if(device_extension_enabled(extensions, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME))
        {
            ADD_FEATURE(rendering, PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES);
        }
        if(device_extension_enabled(extensions, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME))
        {
            ADD_FEATURE(sync2, PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES);
        }
        if(device_extension_enabled(extensions, VK_KHR_MAINTENANCE_4_EXTENSION_NAME))
        {
            ADD_FEATURE(maintenance4, PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES);
        }
        if(device_extension_enabled(extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME))
        {
            ADD_FEATURE(dynamic_state, PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT);
        }
        if(device_extension_enabled(extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME))
        {
            ADD_FEATURE(dynamic_state2, PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT);
        }
    }

    if(device_extension_enabled(extensions, VK_EXT_MESH_SHADER_EXTENSION_NAME))
    {
        ADD_FEATURE(mesh, PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT);
    }
#undef ADD_FEATURE
}

static void query_device_features(VkPhysicalDevice device, uint32_t version, const ExtensionList* extensions, DeviceFeatureChain* chain)
{
    init_device_feature_chain(chain, version, extensions);
    vkGetPhysicalDeviceFeatures2(device, &chain->features);

    if(version < VK_API_VERSION_1_2)
    {
#define READ_EXTENSION_FEATURE(member, field) chain->vk11.field = chain->member.field;
        DEVICE_FEATURES_11(READ_EXTENSION_FEATURE)
#undef READ_EXTENSION_FEATURE

#define READ_EXTENSION_FEATURE(member, field) chain->vk12.field = chain->member.field;
        DEVICE_FEATURES_12(READ_EXTENSION_FEATURE)
#undef READ_EXTENSION_FEATURE
        // EXT_descriptor_indexing has no umbrella feature bit.
        chain->vk12.descriptorIndexing = VK_TRUE;
    }

    if(version < VK_API_VERSION_1_3)
    {
#define READ_EXTENSION_FEATURE(member, field) chain->vk13.field = chain->member.field;
        DEVICE_FEATURES_13(READ_EXTENSION_FEATURE)
#undef READ_EXTENSION_FEATURE
    }
}

static void enable_extension_features(DeviceFeatureChain* chain, uint32_t version)
{
    if(version < VK_API_VERSION_1_2)
    {
#define WRITE_EXTENSION_FEATURE(member, field) chain->member.field = chain->vk11.field;
        DEVICE_FEATURES_11(WRITE_EXTENSION_FEATURE)
#undef WRITE_EXTENSION_FEATURE

#define WRITE_EXTENSION_FEATURE(member, field) chain->member.field = chain->vk12.field;
        DEVICE_FEATURES_12(WRITE_EXTENSION_FEATURE)
#undef WRITE_EXTENSION_FEATURE
    }

    if(version < VK_API_VERSION_1_3)
    {
#define WRITE_EXTENSION_FEATURE(member, field) chain->member.field = chain->vk13.field;
        DEVICE_FEATURES_13(WRITE_EXTENSION_FEATURE)
#undef WRITE_EXTENSION_FEATURE
    }
}

static uint32_t compatibility_extensions(uint32_t version, const VkExtensionProperties* available, uint32_t available_count, const char** names)
{
    uint32_t count = 0;
    if(version < VK_API_VERSION_1_2)
    {
        for(size_t i = 0; i < REQUIRED_VULKAN12_GROUP_COUNT; i++)
        {
            names[count++] = REQUIRED_VULKAN12_FEATURES[i].extension;
        }
    }

    if(version < VK_API_VERSION_1_3)
    {
        if(extension_available(available, available_count, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)
           && (version >= VK_API_VERSION_1_2
               || (extension_available(available, available_count, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME)
                   && extension_available(available, available_count, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME))))
        {
            if(version < VK_API_VERSION_1_2)
            {
                names[count++] = VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME;
                names[count++] = VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME;
            }
            names[count++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
        }

        static const char* const optional[] = {
            VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
            VK_KHR_MAINTENANCE_4_EXTENSION_NAME,
            VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
            VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME,
        };

        for(size_t i = 0; i < sizeof(optional) / sizeof(*optional); i++)
        {
            if(extension_available(available, available_count, optional[i]))
            {
                names[count++] = optional[i];
            }
        }
    }

    return count;
}

// Keep Volk's existing dispatch scheme, using device-scoped extension
// entry points only when their core equivalents are unavailable.
static PBool load_compatibility_commands(Pigment* pigment, PDevice* device)
{
#define LOAD_COMMAND(name, suffix)                                                      \
    do                                                                                  \
    {                                                                                   \
        name = (PFN_##name) vkGetDeviceProcAddr(device->logical_device, #name #suffix); \
        if(name == NULL)                                                                \
        {                                                                               \
            PLOG_ERROR(pigment, "Missing Vulkan command %s.", #name #suffix);           \
            return P_FALSE;                                                             \
        }                                                                               \
    }                                                                                   \
    while(0)

    if(device->api_version < VK_API_VERSION_1_2)
    {
        LOAD_COMMAND(vkGetBufferDeviceAddress, KHR);
        LOAD_COMMAND(vkGetSemaphoreCounterValue, KHR);
        LOAD_COMMAND(vkWaitSemaphores, KHR);
    }

    if(device->api_version < VK_API_VERSION_1_3)
    {
        if(device->features[P_FEATURE_DYNAMIC_RENDERING])
        {
            LOAD_COMMAND(vkCmdBeginRendering, KHR);
            LOAD_COMMAND(vkCmdEndRendering, KHR);
        }

        if(device->features[P_FEATURE_SYNCHRONIZATION2])
        {
            LOAD_COMMAND(vkCmdPipelineBarrier2, KHR);
        }

        if(device->capabilities.extended_dynamic_state)
        {
            LOAD_COMMAND(vkCmdSetCullMode, EXT);
            LOAD_COMMAND(vkCmdSetFrontFace, EXT);
            LOAD_COMMAND(vkCmdSetViewportWithCount, EXT);
            LOAD_COMMAND(vkCmdSetScissorWithCount, EXT);
            LOAD_COMMAND(vkCmdSetDepthTestEnable, EXT);
            LOAD_COMMAND(vkCmdSetDepthWriteEnable, EXT);
            LOAD_COMMAND(vkCmdSetDepthCompareOp, EXT);
            LOAD_COMMAND(vkCmdSetDepthBoundsTestEnable, EXT);
            LOAD_COMMAND(vkCmdSetStencilTestEnable, EXT);
            LOAD_COMMAND(vkCmdSetStencilOp, EXT);
        }
        if(device->capabilities.extended_dynamic_state2)
        {
            LOAD_COMMAND(vkCmdSetDepthBiasEnable, EXT);
            LOAD_COMMAND(vkCmdSetRasterizerDiscardEnable, EXT);
        }
    }

#undef LOAD_COMMAND
    return P_TRUE;
}

enum {
    MAX_COMPAT_EXTENSIONS = REQUIRED_VULKAN12_GROUP_COUNT + 7
};

static PBool features10_supports(const VkPhysicalDeviceFeatures* req, const VkPhysicalDeviceFeatures* available);
static PBool features_chain_supports(const void* req, const void* available, size_t struct_size);
static void merge_features10_or(VkPhysicalDeviceFeatures* dst, const VkPhysicalDeviceFeatures* src, const VkPhysicalDeviceFeatures* available);
static void merge_features_chain_or(void* dst, const void* src, const void* available, size_t struct_size);
static PResult create_logical_device(Pigment* pigment, PDevice* device);
static uint32_t resolve_queue_requests(const VkQueueFamilyProperties* queue_families, uint32_t queue_families_count, const PQueueRequest* requests, uint32_t request_count, ResolvedQueue* resolved, uint32_t* requested_per_family, PQueueRange* ranges);
static PResult create_logical_device(Pigment* pigment, PDevice* device);

static inline uint32_t count_useful_bits(PQueueFlags flags)
{
    uint32_t count = 0;
    if(flags & P_QUEUE_GRAPHICS_BIT)
    {
        count++;
    }
    if(flags & P_QUEUE_COMPUTE_BIT)
    {
        count++;
    }
    if(flags & P_QUEUE_TRANSFER_BIT)
    {
        count++;
    }
    return count;
}

static inline PQueueFlags vk_to_pigment_queue_flags(VkQueueFlags flags)
{
    PQueueFlags out = 0;
    if(flags & VK_QUEUE_GRAPHICS_BIT)
    {
        out |= P_QUEUE_GRAPHICS_BIT;
    }
    if(flags & VK_QUEUE_COMPUTE_BIT)
    {
        out |= P_QUEUE_COMPUTE_BIT;
    }
    if(flags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
    {
        out |= P_QUEUE_TRANSFER_BIT;
    }
    return out;
}

static PBool features10_supports(const VkPhysicalDeviceFeatures* req, const VkPhysicalDeviceFeatures* available)
{
    if(req == NULL)
    {
        return P_TRUE;
    }
    const VkBool32* req_fields       = (const VkBool32*) req;
    const VkBool32* available_fields = (const VkBool32*) available;
    const size_t count               = sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32);
    for(size_t i = 0; i < count; i++)
    {
        if(req_fields[i] && !available_fields[i])
        {
            return P_FALSE;
        }
    }
    return P_TRUE;
}

static PBool features_chain_supports(const void* req, const void* available, size_t struct_size)
{
    if(req == NULL)
    {
        return P_TRUE;
    }
    const size_t header              = sizeof(VkBaseOutStructure);
    const VkBool32* req_fields       = (const VkBool32*) ((const char*) req + header);
    const VkBool32* available_fields = (const VkBool32*) ((const char*) available + header);
    const size_t count               = (struct_size - header) / sizeof(VkBool32);
    for(size_t i = 0; i < count; i++)
    {
        if(req_fields[i] && !available_fields[i])
        {
            return P_FALSE;
        }
    }
    return P_TRUE;
}

static void merge_features10_or(VkPhysicalDeviceFeatures* dst, const VkPhysicalDeviceFeatures* src, const VkPhysicalDeviceFeatures* available)
{
    if(src == NULL)
    {
        return;
    }
    VkBool32* dst_fields             = (VkBool32*) dst;
    const VkBool32* src_fields       = (const VkBool32*) src;
    const VkBool32* available_fields = available != NULL ? (const VkBool32*) available : NULL;
    const size_t count               = sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32);
    for(size_t i = 0; i < count; i++)
    {
        if(src_fields[i] && (available_fields == NULL || available_fields[i]))
        {
            dst_fields[i] = VK_TRUE;
        }
    }
}

static void merge_features_chain_or(void* dst, const void* src, const void* available, size_t struct_size)
{
    if(src == NULL)
    {
        return;
    }
    const size_t header              = sizeof(VkBaseOutStructure);
    VkBool32* dst_fields             = (VkBool32*) ((char*) dst + header);
    const VkBool32* src_fields       = (const VkBool32*) ((const char*) src + header);
    const VkBool32* available_fields = available != NULL ? (const VkBool32*) ((const char*) available + header) : NULL;
    const size_t count               = (struct_size - header) / sizeof(VkBool32);
    for(size_t i = 0; i < count; i++)
    {
        if(src_fields[i] && (available_fields == NULL || available_fields[i]))
        {
            dst_fields[i] = VK_TRUE;
        }
    }
}

static PBool is_suitable(Pigment* pigment, VkPhysicalDevice device, const ExtensionList* req_extensions, const PVkInitInfo* vk_init)
{
    uint32_t version = device_api_version(pigment, device);
    if(version < VK_API_VERSION_1_1)
    {
        PLOG_TRACE(pigment, "Device rejected: Vulkan 1.1 is required.");
        return P_FALSE;
    }

    uint32_t graphics_family = 0;
    if(!find_graphics_family(pigment, device, &graphics_family))
    {
        PLOG_TRACE(pigment, "Device rejected: no graphics queue family.");
        return P_FALSE;
    }

    VkExtensionProperties* available_extensions = NULL;
    uint32_t available_count                    = 0;

    VkResult result;
    P_VK_ENUMERATE(
        pigment,
        result,
        available_count,
        available_extensions,
        P_ALLOC_SCOPE_COMMAND,
        vkEnumerateDeviceExtensionProperties(device, NULL, &available_count, available_extensions)
    );

    PBool supported = P_FALSE;
    if(result != VK_SUCCESS)
    {
        goto FREE;
    }

    const char* compat_names[MAX_COMPAT_EXTENSIONS];
    ExtensionList compat = {
        .names = compat_names,
        .size  = compatibility_extensions(version, available_extensions, available_count, compat_names),
    };

    for(uint32_t i = 0; i < req_extensions->size + compat.size; i++)
    {
        const char* name = i < req_extensions->size ? req_extensions->names[i] : compat.names[i - req_extensions->size];
        if(!extension_available(available_extensions, available_count, name))
        {
            PLOG_TRACE(pigment, "Device rejected: missing required extension %s.", name);
            goto FREE;
        }
    }

    DeviceFeatureChain available = {0};
    query_device_features(device, version, &compat, &available);
    if(!features10_supports(&PIGMENT_REQ_FEATURES, &available.features.features))
    {
        PLOG_TRACE(pigment, "Device rejected: missing required Pigment features.");
        goto FREE;
    }
    for(size_t i = 0; i < REQUIRED_VULKAN12_GROUP_COUNT; i++)
    {
        if(!features_chain_supports(&REQUIRED_VULKAN12_FEATURES[i].features, &available.vk12, VK12_FEATURE_SIZE))
        {
            PLOG_TRACE(pigment, "Device rejected: missing required features from %s.", REQUIRED_VULKAN12_FEATURES[i].extension);
            goto FREE;
        }
    }

    if(vk_init != NULL
       && (!features10_supports(vk_init->req_features, &available.features.features)
           || !features_chain_supports(vk_init->req_features_11, &available.vk11, VK11_FEATURE_SIZE)
           || !features_chain_supports(vk_init->req_features_12, &available.vk12, VK12_FEATURE_SIZE)
           || !features_chain_supports(vk_init->req_features_13, &available.vk13, VK13_FEATURE_SIZE)))
    {
        PLOG_TRACE(pigment, "Device rejected: missing user-required features.");
        goto FREE;
    }

    supported = P_TRUE;

FREE:
    P_FREE(pigment, available_extensions);
    return supported;
}

static PResult pick_physical_device(Pigment* pigment, PDevice* device, const ExtensionList* req_extensions, const PVkInitInfo* vk_init)
{
    VkPhysicalDevice* devices = NULL;
    uint32_t devices_count    = 0;

    VkResult result;
    P_VK_ENUMERATE(
        pigment,
        result,
        devices_count,
        devices,
        P_ALLOC_SCOPE_COMMAND,
        vkEnumeratePhysicalDevices(pigment->instance->vulkan_instance, &devices_count, devices)
    );

    if(result != VK_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to enumerate physical devices (result: %d).", result);
        P_FREE(pigment, devices);
        return result == VK_ERROR_OUT_OF_HOST_MEMORY ? PIGMENT_ERROR_OUT_OF_MEMORY : PIGMENT_ERROR_VULKAN;
    }

    if(devices_count == 0)
    {
        PLOG_ERROR(pigment, "Failed to find GPUs compatible with Vulkan.");
        return PIGMENT_ERROR_VULKAN;
    }

    for(size_t i = 0; i < devices_count; i++)
    {
        if(is_suitable(pigment, devices[i], req_extensions, vk_init))
        {
            device->physical_device = devices[i];
            break;
        }
    }

    P_FREE(pigment, devices);

    if(device->physical_device == VK_NULL_HANDLE)
    {
        PLOG_ERROR(pigment, "Failed to find a suitable GPU.");
        return PIGMENT_ERROR_VULKAN;
    }

    VkPhysicalDeviceProperties device_properties;
    vkGetPhysicalDeviceProperties(device->physical_device, &device_properties);
    device->line_width_range[0]     = device_properties.limits.lineWidthRange[0];
    device->line_width_range[1]     = device_properties.limits.lineWidthRange[1];
    device->max_draw_indirect_count = device_properties.limits.maxDrawIndirectCount;
    device->max_viewports           = device_properties.limits.maxViewports;

    device->api_version = device_api_version(pigment, device->physical_device);
    PLOG_INFO(pigment, "GPU picked: %s (Vulkan %u.%u).", device_properties.deviceName, VK_API_VERSION_MAJOR(device->api_version), VK_API_VERSION_MINOR(device->api_version));

    return PIGMENT_SUCCESS;
}

PBool find_graphics_family(Pigment* pigment, VkPhysicalDevice device, uint32_t* out_family)
{
    uint32_t queue_families_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &queue_families_count, NULL);
    if(queue_families_count == 0)
    {
        return P_FALSE;
    }

    VkQueueFamilyProperties* queue_families = P_NEW_ARRAY_FOR_COMMAND(pigment, queue_families, queue_families_count);
    if(queue_families == NULL)
    {
        return P_FALSE;
    }

    vkGetPhysicalDeviceQueueFamilyProperties(device, &queue_families_count, queue_families);

    PBool found = P_FALSE;
    for(uint32_t i = 0; i < queue_families_count; i++)
    {
        if(queue_families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
        {
            *out_family = i;
            found       = P_TRUE;
            break;
        }
    }

    P_FREE(pigment, queue_families);
    return found;
}

PBool device_supports_surface(VkPhysicalDevice device, uint32_t family_index, VkSurfaceKHR surface)
{
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(device, family_index, surface, &supported);
    return supported ? P_TRUE : P_FALSE;
}

PDeviceQueue* device_find_queue(PDevice* device, PQueueFlags required)
{
    if(device == NULL)
    {
        return NULL;
    }

    PDeviceQueue* best  = NULL;
    uint32_t best_score = UINT32_MAX;
    for(uint32_t i = 0; i < device->queue_count; i++)
    {
        PQueueFlags flags = device->queues[i].flags;
        if((flags & required) != required)
        {
            continue;
        }

        uint32_t score = count_useful_bits(flags);

        // Prefer queues with the lowest score because the less bits set, the more specialized the queue is.
        if(score < best_score)
        {
            best_score = score;
            best       = &device->queues[i];
        }
    }
    return best;
}

PDeviceQueue* pigment_get_queue(Pigment* pigment, PQueueFlags required)
{
    if(pigment == NULL)
    {
        return NULL;
    }

    return device_find_queue(pigment->device, required);
}

uint32_t pigment_get_queue_count(Pigment* pigment)
{
    if(pigment == NULL || pigment->device == NULL)
    {
        return 0;
    }

    return pigment->device->queue_count;
}

PDeviceQueue* pigment_get_queue_at(Pigment* pigment, uint32_t index)
{
    if(pigment == NULL || pigment->device == NULL || index >= pigment->device->queue_count)
    {
        return NULL;
    }

    return &pigment->device->queues[index];
}

uint32_t pigment_request_queue_count(Pigment* pigment, uint32_t request_index)
{
    if(pigment == NULL || pigment->device == NULL || request_index >= pigment->device->queue_range_count)
    {
        return 0;
    }

    return pigment->device->queue_ranges[request_index].count;
}

PDeviceQueue* pigment_request_queue(Pigment* pigment, uint32_t request_index, uint32_t index)
{
    if(pigment == NULL || pigment->device == NULL || request_index >= pigment->device->queue_range_count)
    {
        return NULL;
    }

    PQueueRange range = pigment->device->queue_ranges[request_index];
    if(index >= range.count)
    {
        return NULL;
    }

    return &pigment->device->queues[range.offset + index];
}

uint64_t pigment_memory_budget(Pigment* pigment, PMemoryFlags flags)
{
    if(pigment == NULL || pigment->device == NULL)
    {
        return 0;
    }

    if(!pigment->device->features[P_FEATURE_MEMORY_BUDGET])
    {
        return UINT64_MAX;
    }

    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 props          = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &budget};
    vkGetPhysicalDeviceMemoryProperties2(pigment->device->physical_device, &props);

    VkMemoryPropertyFlags required = (VkMemoryPropertyFlags) flags;
    uint64_t total                 = 0;
    uint32_t counted_heaps         = 0;
    for(uint32_t i = 0; i < props.memoryProperties.memoryTypeCount; i++)
    {
        uint32_t heap = props.memoryProperties.memoryTypes[i].heapIndex;
        if((props.memoryProperties.memoryTypes[i].propertyFlags & required) == required && !(counted_heaps & (1U << heap)))
        {
            counted_heaps |= (1U << heap);
            total += budget.heapBudget[heap];
        }
    }
    return total;
}

PBool validate_multiview(Pigment* pigment, uint32_t view_mask)
{
    if(view_mask != 0 && !pigment->device->features[P_FEATURE_MULTIVIEW])
    {
        PLOG_ERROR(pigment, "A nonzero view mask requires P_FEATURE_MULTIVIEW.");
        return P_FALSE;
    }
    return P_TRUE;
}

PDeviceLimits pigment_device_limits(Pigment* pigment)
{
    PDeviceLimits limits = {0};
    if(pigment == NULL || pigment->device == NULL)
    {
        return limits;
    }

    VkPhysicalDeviceMeshShaderPropertiesEXT mesh_properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT};
    VkPhysicalDeviceDescriptorIndexingProperties indexing   = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES,
        .pNext = pigment->device->features[P_FEATURE_MESH_SHADER] ? &mesh_properties : NULL,
    };
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &indexing};
    vkGetPhysicalDeviceProperties2(pigment->device->physical_device, &props);

    const VkPhysicalDeviceLimits* core = &props.properties.limits;
    limits.max_viewports               = core->maxViewports;

    uint32_t set_images        = indexing.maxDescriptorSetUpdateAfterBindSampledImages;
    uint32_t stage_images      = indexing.maxPerStageDescriptorUpdateAfterBindSampledImages;
    uint32_t set_samplers      = indexing.maxDescriptorSetUpdateAfterBindSamplers;
    uint32_t stage_samplers    = indexing.maxPerStageDescriptorUpdateAfterBindSamplers;
    uint32_t set_storage_img   = indexing.maxDescriptorSetUpdateAfterBindStorageImages;
    uint32_t stage_storage_img = indexing.maxPerStageDescriptorUpdateAfterBindStorageImages;
    uint32_t set_storage_buf   = indexing.maxDescriptorSetUpdateAfterBindStorageBuffers;
    uint32_t stage_storage_buf = indexing.maxPerStageDescriptorUpdateAfterBindStorageBuffers;

    limits.max_sampled_images                = (set_images < stage_images) ? set_images : stage_images;
    limits.max_samplers                      = (set_samplers < stage_samplers) ? set_samplers : stage_samplers;
    limits.max_storage_images                = (set_storage_img < stage_storage_img) ? set_storage_img : stage_storage_img;
    limits.max_storage_buffers               = (set_storage_buf < stage_storage_buf) ? set_storage_buf : stage_storage_buf;
    limits.max_bound_descriptor_sets         = core->maxBoundDescriptorSets;
    limits.max_push_constants_size           = core->maxPushConstantsSize;
    limits.max_image_dimension_2d            = core->maxImageDimension2D;
    limits.max_color_attachments             = core->maxColorAttachments;
    limits.max_per_stage_resources           = indexing.maxPerStageUpdateAfterBindResources;
    limits.max_update_after_bind_descriptors = indexing.maxUpdateAfterBindDescriptorsInAllPools;
    limits.line_width_range[0]               = core->lineWidthRange[0];
    limits.line_width_range[1]               = core->lineWidthRange[1];
    limits.line_width_granularity            = core->lineWidthGranularity;
    limits.max_draw_indirect_count           = core->maxDrawIndirectCount;

    const VkPhysicalDeviceMeshShaderPropertiesEXT* mesh = &mesh_properties;

    if(pigment->device->features[P_FEATURE_TASK_SHADER])
    {
        limits.max_task_work_group_total_count         = mesh->maxTaskWorkGroupTotalCount;
        limits.max_task_work_group_invocations         = mesh->maxTaskWorkGroupInvocations;
        limits.max_task_payload_size                   = mesh->maxTaskPayloadSize;
        limits.max_task_shared_memory_size             = mesh->maxTaskSharedMemorySize;
        limits.max_task_payload_and_shared_memory_size = mesh->maxTaskPayloadAndSharedMemorySize;

        for(uint32_t i = 0; i < 3; i++)
        {
            limits.max_task_work_group_count[i] = mesh->maxTaskWorkGroupCount[i];
            limits.max_task_work_group_size[i]  = mesh->maxTaskWorkGroupSize[i];
        }
    }

    limits.max_mesh_work_group_total_count         = mesh->maxMeshWorkGroupTotalCount;
    limits.max_mesh_work_group_invocations         = mesh->maxMeshWorkGroupInvocations;
    limits.max_mesh_shared_memory_size             = mesh->maxMeshSharedMemorySize;
    limits.max_mesh_payload_and_shared_memory_size = mesh->maxMeshPayloadAndSharedMemorySize;
    limits.max_mesh_output_memory_size             = mesh->maxMeshOutputMemorySize;
    limits.max_mesh_payload_and_output_memory_size = mesh->maxMeshPayloadAndOutputMemorySize;
    limits.max_mesh_output_components              = mesh->maxMeshOutputComponents;
    limits.max_mesh_output_vertices                = mesh->maxMeshOutputVertices;
    limits.max_mesh_output_primitives              = mesh->maxMeshOutputPrimitives;
    limits.max_mesh_multiview_view_count           = mesh->maxMeshMultiviewViewCount;

    for(uint32_t i = 0; i < 3; i++)
    {
        limits.max_mesh_work_group_count[i] = mesh->maxMeshWorkGroupCount[i];
        limits.max_mesh_work_group_size[i]  = mesh->maxMeshWorkGroupSize[i];
    }

    return limits;
}

static uint32_t resolve_queue_requests(const VkQueueFamilyProperties* queue_families, uint32_t queue_families_count, const PQueueRequest* requests, uint32_t request_count, ResolvedQueue* resolved, uint32_t* requested_per_family, PQueueRange* ranges)
{
    uint32_t resolved_count = 0;
    for(uint32_t req_idx = 0; req_idx < request_count; req_idx++)
    {
        const PQueueRequest* request = &requests[req_idx];
        uint32_t want                = request->count > 0 ? request->count : 1;
        float priority               = request->priority > 0.0f ? request->priority : 1.0f;

        ranges[req_idx].offset = resolved_count;

        uint32_t got = 0;
        for(uint32_t slot = 0; slot < want; slot++)
        {
            uint32_t best_family = UINT32_MAX;
            uint32_t best_score  = UINT32_MAX;
            for(uint32_t family_idx = 0; family_idx < queue_families_count; family_idx++)
            {
                VkQueueFlags vk_flags      = queue_families[family_idx].queueFlags & QUEUE_USEFUL_FLAGS;
                PQueueFlags family_pigment = vk_to_pigment_queue_flags(vk_flags);
                if((family_pigment & request->required) != request->required)
                {
                    continue;
                }
                if(requested_per_family[family_idx] >= queue_families[family_idx].queueCount)
                {
                    continue;
                }
                uint32_t score = count_useful_bits(family_pigment);

                // Prefer queues with the lowest score because the less bits set, the more specialized the queue is.
                if(score < best_score)
                {
                    best_score  = score;
                    best_family = family_idx;
                }
            }

            if(best_family == UINT32_MAX)
            {
                break;
            }

            resolved[resolved_count].family                = best_family;
            resolved[resolved_count].queue_index_in_family = requested_per_family[best_family]++;
            resolved[resolved_count].priority              = priority;
            resolved_count++;
            got++;
        }

        ranges[req_idx].count = got;
    }

    return resolved_count;
}

static PResult create_logical_device(Pigment* pigment, PDevice* device)
{
    PResult result                          = PIGMENT_ERROR_OUT_OF_MEMORY;
    const PVkInitInfo* vk_init              = (const PVkInitInfo*) pigment->config.extra;
    VkDeviceQueueCreateInfo* queue_infos    = NULL;
    uint32_t* requested_per_family          = NULL;
    float* priority_pool                    = NULL;
    ResolvedQueue* resolved                 = NULL;
    VkQueueFamilyProperties* queue_families = NULL;
    uint32_t queue_families_count           = 0;

    vkGetPhysicalDeviceQueueFamilyProperties(device->physical_device, &queue_families_count, NULL);
    queue_families = P_NEW_ARRAY_FOR_COMMAND(pigment, queue_families, queue_families_count);
    if(queue_families == NULL)
    {
        goto ERROR;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(device->physical_device, &queue_families_count, queue_families);

    const PQueueRequest* user_requests = pigment->config.queue_requests;
    uint32_t request_count             = pigment->config.queue_request_count;
    PBool default_policy               = (user_requests == NULL || request_count == 0);
    if(default_policy)
    {
        user_requests = DEFAULT_QUEUE_REQUESTS;
        request_count = DEFAULT_QUEUE_REQUEST_COUNT;
    }

    uint32_t total_wanted = 0;
    for(uint32_t r = 0; r < request_count; r++)
    {
        total_wanted += user_requests[r].count > 0 ? user_requests[r].count : 1;
    }

    requested_per_family = P_NEW_ARRAY_FOR_COMMAND(pigment, requested_per_family, queue_families_count);
    priority_pool        = P_NEW_ARRAY_FOR_COMMAND(pigment, priority_pool, total_wanted);
    resolved             = P_NEW_ARRAY_FOR_COMMAND(pigment, resolved, total_wanted);
    queue_infos          = P_NEW_ARRAY_FOR_COMMAND(pigment, queue_infos, queue_families_count);
    device->queue_ranges = P_NEW_ARRAY_FOR_OBJECT(pigment, device->queue_ranges, request_count);
    if(requested_per_family == NULL || priority_pool == NULL || resolved == NULL || queue_infos == NULL || device->queue_ranges == NULL)
    {
        goto ERROR;
    }

    for(uint32_t i = 0; i < queue_families_count; i++)
    {
        requested_per_family[i] = 0;
    }

    uint32_t resolved_count = resolve_queue_requests(queue_families, queue_families_count, user_requests, request_count, resolved, requested_per_family, device->queue_ranges);
    if(resolved_count == 0)
    {
        PLOG_ERROR(pigment, "No requested queues could be resolved.");
        result = PIGMENT_ERROR_VULKAN;
        goto ERROR;
    }

    device->queue_range_count = request_count;

    uint32_t selected_count  = 0;
    uint32_t priority_offset = 0;
    for(uint32_t family_idx = 0; family_idx < queue_families_count; family_idx++)
    {
        if(requested_per_family[family_idx] == 0)
        {
            continue;
        }

        for(uint32_t i = 0; i < resolved_count; i++)
        {
            if(resolved[i].family == family_idx)
            {
                priority_pool[priority_offset + resolved[i].queue_index_in_family] = resolved[i].priority;
            }
        }

        queue_infos[selected_count] = (VkDeviceQueueCreateInfo) {
            .sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family_idx,
            .queueCount       = requested_per_family[family_idx],
            .pQueuePriorities = &priority_pool[priority_offset],
        };
        priority_offset += requested_per_family[family_idx];
        selected_count++;
    }

    DeviceFeatureChain available = {0};
    query_device_features(device->physical_device, device->api_version, device->extensions, &available);

    device->features[P_FEATURE_WIREFRAME_RASTERIZATION] = (PBool) available.features.features.fillModeNonSolid;
    device->features[P_FEATURE_WIDE_LINES]              = (PBool) available.features.features.wideLines;
    device->features[P_FEATURE_DEPTH_CLAMP]             = (PBool) available.features.features.depthClamp;
    device->features[P_FEATURE_DEPTH_BIAS_CLAMP]        = (PBool) available.features.features.depthBiasClamp;
    device->features[P_FEATURE_DEPTH_BOUNDS_TEST]       = (PBool) available.features.features.depthBounds;
    device->features[P_FEATURE_MULTI_VIEWPORT]          = (PBool) available.features.features.multiViewport;

    device->features[P_FEATURE_MULTIVIEW]             = (PBool) available.vk11.multiview;
    device->features[P_FEATURE_MESH_SHADER]           = (PBool) available.mesh.meshShader;
    device->features[P_FEATURE_TASK_SHADER]           = (PBool) (available.mesh.meshShader && available.mesh.taskShader);
    device->features[P_FEATURE_MULTIVIEW_MESH_SHADER] = (PBool) (available.vk11.multiview && available.mesh.meshShader && available.mesh.multiviewMeshShader);
    device->features[P_FEATURE_SAMPLE_RATE_SHADING]   = (PBool) available.features.features.sampleRateShading;
    device->features[P_FEATURE_INDEPENDENT_BLEND]     = (PBool) available.features.features.independentBlend;

    device->features[P_FEATURE_MULTI_DRAW_INDIRECT]          = (PBool) available.features.features.multiDrawIndirect;
    device->features[P_FEATURE_DRAW_INDIRECT_FIRST_INSTANCE] = (PBool) available.features.features.drawIndirectFirstInstance;
    device->features[P_FEATURE_DRAW_INDIRECT_COUNT]          = (PBool) available.vk12.drawIndirectCount;

    device->features[P_FEATURE_TEXTURE_COMPRESSION_BC]       = (PBool) available.features.features.textureCompressionBC;
    device->features[P_FEATURE_TEXTURE_COMPRESSION_ETC2]     = (PBool) available.features.features.textureCompressionETC2;
    device->features[P_FEATURE_TEXTURE_COMPRESSION_ASTC_LDR] = (PBool) available.features.features.textureCompressionASTC_LDR;

    device->features[P_FEATURE_HOST_IMAGE_COPY] = name_in_list((const char* const*) device->extensions->names, device->extensions->size, VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME);
    device->features[P_FEATURE_MEMORY_BUDGET]   = name_in_list((const char* const*) device->extensions->names, device->extensions->size, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);

    DeviceFeatureChain enabled = {0};
    init_device_feature_chain(&enabled, device->api_version, device->extensions);
    enabled.vk11.multiview                                 = available.vk11.multiview;
    enabled.vk12.drawIndirectCount                         = available.vk12.drawIndirectCount;
    enabled.vk12.descriptorBindingVariableDescriptorCount  = available.vk12.descriptorBindingVariableDescriptorCount;
    enabled.vk12.descriptorBindingUpdateUnusedWhilePending = available.vk12.descriptorBindingUpdateUnusedWhilePending;
    enabled.vk13.dynamicRendering                          = available.vk13.dynamicRendering;
    enabled.vk13.synchronization2                          = available.vk13.synchronization2;
    enabled.vk13.maintenance4                              = available.vk13.maintenance4;
    enabled.mesh.meshShader                                = device->features[P_FEATURE_MESH_SHADER];
    enabled.mesh.taskShader                                = device->features[P_FEATURE_TASK_SHADER];
    enabled.mesh.multiviewMeshShader                       = device->features[P_FEATURE_MULTIVIEW_MESH_SHADER];
    enabled.dynamic_state.extendedDynamicState             = available.dynamic_state.extendedDynamicState;
    enabled.dynamic_state2.extendedDynamicState2           = available.dynamic_state2.extendedDynamicState2;

    void* features_head = enabled.features.pNext;
    if(device->features[P_FEATURE_MESH_SHADER])
    {
        VkPhysicalDeviceMeshShaderPropertiesEXT mesh_properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT};

        VkPhysicalDeviceProperties2 properties = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &mesh_properties,
        };

        vkGetPhysicalDeviceProperties2(device->physical_device, &properties);

        device->mesh_limits = (PMeshShaderLimits) {
            .mesh.max_work_group_total_count = mesh_properties.maxMeshWorkGroupTotalCount,
            .mesh.max_work_group_count       = {
                                                mesh_properties.maxMeshWorkGroupCount[0],
                                                mesh_properties.maxMeshWorkGroupCount[1],
                                                mesh_properties.maxMeshWorkGroupCount[2],
                                                },
            .max_multiview_view_count = mesh_properties.maxMeshMultiviewViewCount,
        };

        if(device->features[P_FEATURE_TASK_SHADER])
        {
            device->mesh_limits.task = (PWorkGroupLimits) {
                .max_work_group_total_count = mesh_properties.maxTaskWorkGroupTotalCount,
                .max_work_group_count       = {
                                               mesh_properties.maxTaskWorkGroupCount[0],
                                               mesh_properties.maxTaskWorkGroupCount[1],
                                               mesh_properties.maxTaskWorkGroupCount[2],
                                               },
            };
        }
    }

    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR swapchain_maint1_features = {0};

    PBool enable_swapchain_maint1 = name_in_list((const char* const*) device->extensions->names, device->extensions->size, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)
                                    || name_in_list((const char* const*) device->extensions->names, device->extensions->size, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
    if(enable_swapchain_maint1)
    {
        swapchain_maint1_features.sType                 = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR;
        swapchain_maint1_features.swapchainMaintenance1 = VK_TRUE;
        swapchain_maint1_features.pNext                 = features_head;
        features_head                                   = &swapchain_maint1_features;
    }

    VkPhysicalDeviceHostImageCopyFeatures host_image_copy_features = {0};
    if(device->features[P_FEATURE_HOST_IMAGE_COPY])
    {
        host_image_copy_features.sType         = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES;
        host_image_copy_features.hostImageCopy = VK_TRUE;
        host_image_copy_features.pNext         = features_head;
        features_head                          = &host_image_copy_features;
    }

    enabled.features.pNext    = features_head;
    enabled.features.features = (VkPhysicalDeviceFeatures) {
        .samplerAnisotropy          = available.features.features.samplerAnisotropy,
        .fillModeNonSolid           = device->features[P_FEATURE_WIREFRAME_RASTERIZATION] ? VK_TRUE : VK_FALSE,
        .wideLines                  = device->features[P_FEATURE_WIDE_LINES] ? VK_TRUE : VK_FALSE,
        .depthClamp                 = device->features[P_FEATURE_DEPTH_CLAMP] ? VK_TRUE : VK_FALSE,
        .depthBiasClamp             = device->features[P_FEATURE_DEPTH_BIAS_CLAMP] ? VK_TRUE : VK_FALSE,
        .depthBounds                = device->features[P_FEATURE_DEPTH_BOUNDS_TEST] ? VK_TRUE : VK_FALSE,
        .multiViewport              = device->features[P_FEATURE_MULTI_VIEWPORT] ? VK_TRUE : VK_FALSE,
        .sampleRateShading          = device->features[P_FEATURE_SAMPLE_RATE_SHADING] ? VK_TRUE : VK_FALSE,
        .independentBlend           = device->features[P_FEATURE_INDEPENDENT_BLEND] ? VK_TRUE : VK_FALSE,
        .multiDrawIndirect          = device->features[P_FEATURE_MULTI_DRAW_INDIRECT] ? VK_TRUE : VK_FALSE,
        .drawIndirectFirstInstance  = device->features[P_FEATURE_DRAW_INDIRECT_FIRST_INSTANCE] ? VK_TRUE : VK_FALSE,
        .textureCompressionBC       = device->features[P_FEATURE_TEXTURE_COMPRESSION_BC] ? VK_TRUE : VK_FALSE,
        .textureCompressionETC2     = device->features[P_FEATURE_TEXTURE_COMPRESSION_ETC2] ? VK_TRUE : VK_FALSE,
        .textureCompressionASTC_LDR = device->features[P_FEATURE_TEXTURE_COMPRESSION_ASTC_LDR] ? VK_TRUE : VK_FALSE,
    };

    merge_features10_or(&enabled.features.features, &PIGMENT_REQ_FEATURES, NULL);
    for(size_t i = 0; i < REQUIRED_VULKAN12_GROUP_COUNT; i++)
    {
        merge_features_chain_or(&enabled.vk12, &REQUIRED_VULKAN12_FEATURES[i].features, NULL, VK12_FEATURE_SIZE);
    }

    if(vk_init != NULL)
    {
        merge_features10_or(&enabled.features.features, vk_init->req_features, NULL);
        merge_features10_or(&enabled.features.features, vk_init->opt_features, &available.features.features);

        merge_features_chain_or(&enabled.vk11, vk_init->req_features_11, NULL, VK11_FEATURE_SIZE);
        merge_features_chain_or(&enabled.vk11, vk_init->opt_features_11, &available.vk11, VK11_FEATURE_SIZE);

        merge_features_chain_or(&enabled.vk12, vk_init->req_features_12, NULL, VK12_FEATURE_SIZE);
        merge_features_chain_or(&enabled.vk12, vk_init->opt_features_12, &available.vk12, VK12_FEATURE_SIZE);

        merge_features_chain_or(&enabled.vk13, vk_init->req_features_13, NULL, VK13_FEATURE_SIZE);
        merge_features_chain_or(&enabled.vk13, vk_init->opt_features_13, &available.vk13, VK13_FEATURE_SIZE);
    }
    enable_extension_features(&enabled, device->api_version);

    device->features[P_FEATURE_SAMPLER_ANISOTROPY]                     = enabled.features.features.samplerAnisotropy;
    device->features[P_FEATURE_DESCRIPTOR_VARIABLE_COUNT]              = enabled.vk12.descriptorBindingVariableDescriptorCount;
    device->features[P_FEATURE_DESCRIPTOR_UPDATE_UNUSED_WHILE_PENDING] = enabled.vk12.descriptorBindingUpdateUnusedWhilePending;
    device->features[P_FEATURE_SYNCHRONIZATION2]                       = enabled.vk13.synchronization2;
    device->features[P_FEATURE_MAINTENANCE4]                           = enabled.vk13.maintenance4;
    device->capabilities                                               = (PDeviceCapabilities) {
        .extended_dynamic_state         = device->api_version >= VK_API_VERSION_1_3 || enabled.dynamic_state.extendedDynamicState,
        .extended_dynamic_state2        = device->api_version >= VK_API_VERSION_1_3 || enabled.dynamic_state2.extendedDynamicState2,
        .separate_depth_stencil_layouts = enabled.vk12.separateDepthStencilLayouts,
    };
    device->features[P_FEATURE_EXTENDED_DYNAMIC_STATE]   = device->capabilities.extended_dynamic_state;
    device->features[P_FEATURE_EXTENDED_DYNAMIC_STATE_2] = device->capabilities.extended_dynamic_state2;
    // Use classic passes when discard must be static, so those pipelines can be bound in passes with attachments.
    device->features[P_FEATURE_DYNAMIC_RENDERING]        = enabled.vk13.dynamicRendering && device->capabilities.extended_dynamic_state2;

    VkDeviceCreateInfo create_info = {
        .sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pQueueCreateInfos       = queue_infos,
        .queueCreateInfoCount    = selected_count,
        .pEnabledFeatures        = NULL,
        .pNext                   = &enabled.features,
        .enabledExtensionCount   = device->extensions->size,
        .ppEnabledExtensionNames = device->extensions->names
    };

    if(vk_init != NULL && vk_init->device_pnext_chain != NULL)
    {
        pigment_vk_append_pnext(&create_info, vk_init->device_pnext_chain);
    }

    result = PIGMENT_ERROR_VULKAN;
    if(vkCreateDevice(device->physical_device, &create_info, &pigment->vk_alloc, &(device->logical_device)) != VK_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create logical device.");
        goto ERROR;
    }
    volkLoadDevice(device->logical_device);
    if(!load_compatibility_commands(pigment, device))
    {
        goto ERROR;
    }

    device->queues = P_NEW_ARRAY_FOR_OBJECT(pigment, device->queues, resolved_count);
    if(device->queues == NULL)
    {
        result = PIGMENT_ERROR_OUT_OF_MEMORY;
        goto ERROR;
    }
    device->queue_count = resolved_count;

    for(uint32_t r = 0; r < resolved_count; r++)
    {
        PDeviceQueue* queue = &device->queues[r];
        queue->family_index = resolved[r].family;
        queue->slot         = r;
        queue->flags        = vk_to_pigment_queue_flags(queue_families[resolved[r].family].queueFlags & QUEUE_USEFUL_FLAGS);
        atomic_store_explicit(&queue->next_value, 0, memory_order_relaxed);
        atomic_store_explicit(&queue->submitted_value, 0, memory_order_relaxed);
        vkGetDeviceQueue(device->logical_device, resolved[r].family, resolved[r].queue_index_in_family, &queue->queue);

        VkSemaphoreTypeCreateInfo type_info = {
            .sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue  = 0,
        };
        VkSemaphoreCreateInfo sem_info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &type_info,
        };
        if(vkCreateSemaphore(device->logical_device, &sem_info, &pigment->vk_alloc, &queue->timeline) != VK_SUCCESS)
        {
            PLOG_ERROR(pigment, "Failed to create timeline semaphore for queue family %u.", resolved[r].family);
            for(uint32_t j = 0; j < r; j++)
            {
                vkDestroySemaphore(device->logical_device, device->queues[j].timeline, &pigment->vk_alloc);
            }
            P_FREE(pigment, device->queues);
            device->queues = NULL;
            result         = PIGMENT_ERROR_VULKAN;
            goto ERROR;
        }
    }

    PLOG_DEBUG(pigment, "Resolved %u queue%s:", device->queue_count, device->queue_count > 1 ? "s" : "");
    for(uint32_t i = 0; i < device->queue_count; i++)
    {
        PDeviceQueue* queue = &device->queues[i];
        PLOG_DEBUG(pigment, "  [%u] family=%u flags=%s%s%s.", i, queue->family_index, (queue->flags & P_QUEUE_GRAPHICS_BIT) ? "GRAPHICS " : "", (queue->flags & P_QUEUE_COMPUTE_BIT) ? "COMPUTE " : "", (queue->flags & P_QUEUE_TRANSFER_BIT) ? "TRANSFER" : "");
    }

    P_FREE(pigment, queue_infos);
    P_FREE(pigment, requested_per_family);
    P_FREE(pigment, priority_pool);
    P_FREE(pigment, resolved);
    P_FREE(pigment, queue_families);
    return PIGMENT_SUCCESS;

ERROR:
    if(device->logical_device != VK_NULL_HANDLE)
    {
        vkDestroyDevice(device->logical_device, &pigment->vk_alloc);
        device->logical_device = VK_NULL_HANDLE;
    }
    P_FREE(pigment, queue_infos);
    P_FREE(pigment, requested_per_family);
    P_FREE(pigment, priority_pool);
    P_FREE(pigment, resolved);
    P_FREE(pigment, queue_families);
    return result;
}

PDevice* create_device(Pigment* pigment)
{
    PDevice* device                             = NULL;
    ExtensionList req_extensions                = {0};
    VkExtensionProperties* available_extensions = NULL;
    uint32_t available_extension_count          = 0;
    const PVkInitInfo* vk_init                  = (const PVkInitInfo*) pigment->config.extra;

    static const char* default_req_extensions[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
    };
    const uint32_t default_req_count = sizeof(default_req_extensions) / sizeof(default_req_extensions[0]);

    PBool instance_has_surface_maint1 = (name_in_list((const char* const*) pigment->instance->extensions->names, pigment->instance->extensions->size, VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
                                         || name_in_list((const char* const*) pigment->instance->extensions->names, pigment->instance->extensions->size, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME))
                                        && name_in_list((const char* const*) pigment->instance->extensions->names, pigment->instance->extensions->size, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);

    const char* default_opt_extensions[MAX_COMPAT_EXTENSIONS + 4] = {0};
    uint32_t default_opt_count                                    = 0;
    default_opt_extensions[default_opt_count++]                   = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;

    device = P_NEW_FOR_OBJECT(pigment, device);
    if(device == NULL)
    {
        goto ERROR;
    }

    uint32_t max_req     = default_req_count + (vk_init != NULL ? vk_init->req_device_extensions_count : 0);
    req_extensions.names = P_NEW_ARRAY_FOR_COMMAND(pigment, req_extensions.names, max_req);
    if(req_extensions.names == NULL)
    {
        goto ERROR;
    }

    for(uint32_t i = 0; i < default_req_count; i++)
    {
        req_extensions.names[req_extensions.size++] = default_req_extensions[i];
    }
    if(vk_init != NULL)
    {
        for(uint32_t i = 0; i < vk_init->req_device_extensions_count; i++)
        {
            const char* name = vk_init->req_device_extensions[i];
            if(!name_in_list((const char* const*) req_extensions.names, req_extensions.size, name))
            {
                req_extensions.names[req_extensions.size++] = name;
            }
        }
    }

    if(pick_physical_device(pigment, device, &req_extensions, vk_init) != PIGMENT_SUCCESS)
    {
        goto ERROR;
    }

    VkResult result;
    P_VK_ENUMERATE(
        pigment,
        result,
        available_extension_count,
        available_extensions,
        P_ALLOC_SCOPE_COMMAND,
        vkEnumerateDeviceExtensionProperties(device->physical_device, NULL, &available_extension_count, available_extensions)
    );

    if(result != VK_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to enumerate device extensions (result: %d).", result);
        goto ERROR;
    }

    if(device->api_version >= VK_API_VERSION_1_2
       || extension_available(available_extensions, available_extension_count, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME))
    {
        VkPhysicalDeviceDriverProperties driver = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES
        };

        VkPhysicalDeviceProperties2 properties = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &driver,
        };

        vkGetPhysicalDeviceProperties2(device->physical_device, &properties);
        device->wait_idle_for_address_buffer_destruction = driver.driverID == VK_DRIVER_ID_MOLTENVK;
    }

    default_opt_count += compatibility_extensions(device->api_version, available_extensions, available_extension_count, default_opt_extensions + default_opt_count);
    if(device->api_version >= VK_API_VERSION_1_3)
    {
        default_opt_extensions[default_opt_count++] = VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME;
    }
    if(device->api_version >= VK_API_VERSION_1_2)
    {
        default_opt_extensions[default_opt_count++] = VK_EXT_MESH_SHADER_EXTENSION_NAME;
    }

    if(instance_has_surface_maint1)
    {
        if(extension_available(available_extensions, available_extension_count, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
        {
            default_opt_extensions[default_opt_count++] = VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
        }
        else if(extension_available(available_extensions, available_extension_count, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
        {
            default_opt_extensions[default_opt_count++] = VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
        }
    }

    PBool has_portability_subset = extension_available(available_extensions, available_extension_count, "VK_KHR_portability_subset");

    uint32_t max_final = req_extensions.size + default_opt_count + (vk_init != NULL ? vk_init->opt_device_extensions_count : 0) + (has_portability_subset ? 1 : 0);
    device->extensions = P_NEW_FOR_OBJECT(pigment, device->extensions);
    if(device->extensions == NULL)
    {
        goto ERROR;
    }
    device->extensions->names = P_NEW_ARRAY_FOR_OBJECT(pigment, device->extensions->names, max_final);
    if(device->extensions->names == NULL)
    {
        goto ERROR;
    }

    for(uint32_t i = 0; i < req_extensions.size; i++)
    {
        device->extensions->names[device->extensions->size++] = req_extensions.names[i];
    }

    if(has_portability_subset && !name_in_list((const char* const*) device->extensions->names, device->extensions->size, "VK_KHR_portability_subset"))
    {
        device->extensions->names[device->extensions->size++] = "VK_KHR_portability_subset";
    }

    for(uint32_t i = 0; i < default_opt_count; i++)
    {
        const char* name = default_opt_extensions[i];
        if(!extension_available(available_extensions, available_extension_count, name))
        {
            PLOG_INFO(pigment, "Optional device extension not available, skipping: %s.", name);
            continue;
        }
        if(!name_in_list((const char* const*) device->extensions->names, device->extensions->size, name))
        {
            device->extensions->names[device->extensions->size++] = name;
        }
    }

    if(vk_init != NULL)
    {
        for(uint32_t i = 0; i < vk_init->opt_device_extensions_count; i++)
        {
            const char* name = vk_init->opt_device_extensions[i];
            if(!extension_available(available_extensions, available_extension_count, name))
            {
                PLOG_WARN(pigment, "Optional device extension not available, skipping: %s.", name);
                continue;
            }
            if(!name_in_list((const char* const*) device->extensions->names, device->extensions->size, name))
            {
                device->extensions->names[device->extensions->size++] = name;
            }
        }
    }

    if(create_logical_device(pigment, device) != PIGMENT_SUCCESS)
    {
        goto ERROR;
    }

    P_FREE(pigment, req_extensions.names);
    P_FREE(pigment, available_extensions);
    return device;

ERROR:
    P_FREE(pigment, req_extensions.names);
    P_FREE(pigment, available_extensions);
    if(device != NULL)
    {
        if(device->extensions != NULL)
        {
            P_FREE(pigment, device->extensions->names);
        }
        P_FREE(pigment, device->extensions);
        P_FREE(pigment, device->queue_ranges);
        P_FREE(pigment, device);
    }
    return NULL;
}

void destroy_device(Pigment* pigment)
{
    PDevice* device = pigment->device;
    if(device == NULL)
    {
        return;
    }
    if(device->queues != NULL)
    {
        for(uint32_t i = 0; i < device->queue_count; i++)
        {
            if(device->queues[i].timeline != VK_NULL_HANDLE)
            {
                vkDestroySemaphore(device->logical_device, device->queues[i].timeline, &pigment->vk_alloc);
            }
        }
    }
    vkDestroyDevice(device->logical_device, &pigment->vk_alloc);
    if(device->extensions != NULL)
    {
        P_FREE(pigment, device->extensions->names);
    }
    P_FREE(pigment, device->extensions);
    P_FREE(pigment, device->queues);
    P_FREE(pigment, device->queue_ranges);
    P_FREE(pigment, device);
}

PBool pigment_device_lost(const Pigment* pigment)
{
    return pigment != NULL && atomic_load_explicit(&pigment->device_lost, memory_order_relaxed);
}

void device_record_loss(Pigment* pigment, VkResult result)
{
    if(result == VK_ERROR_DEVICE_LOST)
    {
        atomic_store_explicit(&pigment->device_lost, P_TRUE, memory_order_relaxed);
    }
}

PResult device_result(Pigment* pigment, VkResult result)
{
    device_record_loss(pigment, result);

    if(result == VK_ERROR_DEVICE_LOST)
    {
        return PIGMENT_ERROR_DEVICE_LOST;
    }

    return result == VK_SUCCESS ? PIGMENT_SUCCESS : PIGMENT_ERROR_VULKAN;
}

PResult device_wait_idle(Pigment* pigment)
{
    if(pigment == NULL || pigment->device == NULL)
    {
        return PIGMENT_SUCCESS;
    }

    VkResult result = vkDeviceWaitIdle(pigment->device->logical_device);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to wait for device (result: %d).", result);
    }

    return device_result(pigment, result);
}

VkInstance pigment_vk_instance(Pigment* pigment)
{
    return (pigment != NULL && pigment->instance != NULL) ? pigment->instance->vulkan_instance : VK_NULL_HANDLE;
}

VkDevice pigment_vk_device(Pigment* pigment)
{
    return (pigment != NULL && pigment->device != NULL) ? pigment->device->logical_device : VK_NULL_HANDLE;
}

VkPhysicalDevice pigment_vk_physical_device(Pigment* pigment)
{
    return (pigment != NULL && pigment->device != NULL) ? pigment->device->physical_device : VK_NULL_HANDLE;
}

VkQueue pigment_vk_queue(PDeviceQueue* queue)
{
    return (queue != NULL) ? queue->queue : VK_NULL_HANDLE;
}

uint32_t pigment_queue_family(PDeviceQueue* queue)
{
    return (queue != NULL) ? queue->family_index : UINT32_MAX;
}

PQueueFlags pigment_queue_flags(PDeviceQueue* queue)
{
    return (queue != NULL) ? queue->flags : 0;
}

PSampleCount pigment_get_max_sample_count(Pigment* pigment)
{
    if(pigment == NULL)
    {
        return P_SAMPLE_COUNT_1;
    }

    VkSampleCountFlags supported = supported_sample_counts(pigment);
    for(VkSampleCountFlagBits bit = VK_SAMPLE_COUNT_64_BIT; bit > VK_SAMPLE_COUNT_1_BIT; bit >>= 1)
    {
        if(supported & bit)
        {
            return (PSampleCount) bit;
        }
    }

    return P_SAMPLE_COUNT_1;
}

PBool pigment_supports_sample_count(Pigment* pigment, PSampleCount samples)
{
    if(pigment == NULL || samples == 0 || samples == P_SAMPLE_COUNT_1)
    {
        return P_TRUE;
    }
    return (supported_sample_counts(pigment) & (VkSampleCountFlagBits) samples) ? P_TRUE : P_FALSE;
}
