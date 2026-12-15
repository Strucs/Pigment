/**
 * Copyright 2026 Angel-Leduc TA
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

// Private declarations for internal use. It must not be used in public headers.

#ifndef PIGMENT_INTERNAL_H
#define PIGMENT_INTERNAL_H

#include "alloc.h"
#include "structs.h"

#include <string.h>

#define P_VK_ENUMERATE_MAX_ATTEMPTS 4

/**
 * @brief Allocate and fill a Vulkan enumeration array with bounded retries.
 *
 * @param pigment Pigment instance.
 * @param result Receives VK_SUCCESS, VK_INCOMPLETE, or an error.
 * @param count Receives the number of elements written.
 * @param items Receives the allocated array. Must initially be NULL.
 * @param scope Allocation scope of the array.
 * @param call Vulkan enumeration call using count and items.
 *
 * @note result, count and items must be variables.
 * call is evaluated for the count query and the fill.
 * On the final VK_INCOMPLETE, the partial array is preserved.
 * The caller must free any returned array with P_FREE.
 * On error, items is NULL and count is zero.
 */
#define P_VK_ENUMERATE(pigment, result, count, items, scope, call)                                                                      \
    do                                                                                                                                  \
    {                                                                                                                                   \
        (items) = NULL;                                                                                                                 \
        (count) = 0;                                                                                                                    \
                                                                                                                                        \
        for(uint32_t _p_enum_attempt = 0; _p_enum_attempt < P_VK_ENUMERATE_MAX_ATTEMPTS; _p_enum_attempt++)                             \
        {                                                                                                                               \
            (result) = (call);                                                                                                          \
            if((result) != VK_SUCCESS || (count) == 0)                                                                                  \
            {                                                                                                                           \
                break;                                                                                                                  \
            }                                                                                                                           \
                                                                                                                                        \
            (items) = (__typeof__(items)) p_calloc_impl((pigment), (count), sizeof(*(items)), _Alignof(__typeof__(*(items))), (scope)); \
            if((items) == NULL)                                                                                                         \
            {                                                                                                                           \
                (result) = VK_ERROR_OUT_OF_HOST_MEMORY;                                                                                 \
                break;                                                                                                                  \
            }                                                                                                                           \
                                                                                                                                        \
            (result) = (call);                                                                                                          \
            if((result) != VK_INCOMPLETE || _p_enum_attempt + 1 == P_VK_ENUMERATE_MAX_ATTEMPTS)                                         \
            {                                                                                                                           \
                break;                                                                                                                  \
            }                                                                                                                           \
                                                                                                                                        \
            P_FREE(pigment, items);                                                                                                     \
            (items) = NULL;                                                                                                             \
        }                                                                                                                               \
                                                                                                                                        \
        if((result) != VK_SUCCESS && (result) != VK_INCOMPLETE)                                                                         \
        {                                                                                                                               \
            P_FREE(pigment, items);                                                                                                     \
            (items) = NULL;                                                                                                             \
            (count) = 0;                                                                                                                \
        }                                                                                                                               \
    }                                                                                                                                   \
    while(0)

VkPipelineStageFlags2 pipeline_stage_to_vk(PPipelineStage stages);
VkPipelineStageFlags legacy_pipeline_stages(VkPipelineStageFlags2 stages);

PResult create_compatible_render_pass(Pigment* pigment, uint32_t color_count, const VkFormat* formats, VkFormat depth_stencil_format, VkSampleCountFlagBits samples, uint32_t view_mask, VkRenderPass* out);
PBool begin_legacy_render_pass(Pigment* pigment, PCommandBuffer* cmd, const VkRenderingInfo* rendering, const PAttachmentRef* colors, const PAttachmentRef* depth_stencil);
PResult prepare_legacy_inheritance(Pigment* pigment, const VkCommandBufferInheritanceRenderingInfo* rendering, VkCommandBufferInheritanceInfo* inheritance, PResourceTracker** tracker);

VkPipelineBindPoint pipeline_bind_point_to_vk(PPipelineType type);
PBool validate_multiview(Pigment* pigment, uint32_t view_mask);
PBool shader_stages_to_vk(Pigment* pigment, PShaderStageFlags stages, VkShaderStageFlags* out);

static inline PBool name_in_list(const char* const* list, uint32_t count, const char* name)
{
    for(uint32_t i = 0; i < count; i++)
    {
        if(strcmp(list[i], name) == 0)
        {
            return P_TRUE;
        }
    }
    return P_FALSE;
}

static inline PBool extension_available(const VkExtensionProperties* available, uint32_t count, const char* name)
{
    for(uint32_t i = 0; i < count; i++)
    {
        if(strcmp(available[i].extensionName, name) == 0)
        {
            return P_TRUE;
        }
    }
    return P_FALSE;
}

static inline PBool format_has_depth(PFormat f)
{
    return f == P_FORMAT_D16_UNORM
           || f == P_FORMAT_D32_SFLOAT
           || f == P_FORMAT_D16_UNORM_S8_UINT
           || f == P_FORMAT_D24_UNORM_S8_UINT
           || f == P_FORMAT_D32_SFLOAT_S8_UINT;
}

static inline PBool format_has_stencil(PFormat f)
{
    return f == P_FORMAT_S8_UINT
           || f == P_FORMAT_D16_UNORM_S8_UINT
           || f == P_FORMAT_D24_UNORM_S8_UINT
           || f == P_FORMAT_D32_SFLOAT_S8_UINT;
}

static inline VkResolveModeFlagBits resolve_mode_to_vk(PResolveMode mode, PBool is_depth_stencil)
{
    if(mode == P_RESOLVE_MODE_AUTO)
    {
        return is_depth_stencil ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT;
    }

    return (VkResolveModeFlagBits) mode;
}

static inline VkAttachmentLoadOp load_op_to_vk(PLoadOp op)
{
    switch(op)
    {
        case P_LOAD_OP_LOAD:
            return VK_ATTACHMENT_LOAD_OP_LOAD;
        case P_LOAD_OP_DONT_CARE:
            return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        case P_LOAD_OP_CLEAR:
        default:
            return VK_ATTACHMENT_LOAD_OP_CLEAR;
    }
}

static inline VkAttachmentStoreOp store_op_to_vk(PStoreOp op, PBool has_resolve)
{
    if(op == P_STORE_OP_AUTO)
    {
        return has_resolve ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
    }
    if(op == P_STORE_OP_DONT_CARE)
    {
        return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    return VK_ATTACHMENT_STORE_OP_STORE;
}

/*
 * Pick the layout to transition into at the end of a render pass.
 *  - if user set ref->final_layout explicitly: use it.
 *  - else if the image is sampled: auto-transition to SHADER_READ_ONLY.
 *  - else: stay at current_layout (no transition needed).
 */
static inline PImageLayout pick_end_pass_layout(PImageLayout requested, PImage* img, PImageLayout current_layout)
{
    if(requested != P_IMAGE_LAYOUT_UNDEFINED)
    {
        return requested;
    }

    if(img != NULL && (img->vk_usage & VK_IMAGE_USAGE_SAMPLED_BIT))
    {
        return P_IMAGE_LAYOUT_SHADER_READ_ONLY;
    }

    return current_layout;
}

static inline void layout_to_dst_sync(PImageLayout layout, PPipelineStage* out_stage, PMemoryAccess* out_access)
{
    switch(layout)
    {
        case P_IMAGE_LAYOUT_SHADER_READ_ONLY:
            *out_stage  = P_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            *out_access = P_MEMORY_ACCESS_SHADER_SAMPLED_READ_BIT;
            return;
        case P_IMAGE_LAYOUT_TRANSFER_SRC:
            *out_stage  = P_PIPELINE_STAGE_TRANSFER_BIT;
            *out_access = P_MEMORY_ACCESS_TRANSFER_READ_BIT;
            return;
        case P_IMAGE_LAYOUT_TRANSFER_DST:
            *out_stage  = P_PIPELINE_STAGE_TRANSFER_BIT;
            *out_access = P_MEMORY_ACCESS_TRANSFER_WRITE_BIT;
            return;
        case P_IMAGE_LAYOUT_COLOR_ATTACHMENT:
            *out_stage  = P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            *out_access = P_MEMORY_ACCESS_COLOR_ATTACHMENT_READ_BIT | P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            return;
        case P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT:
            *out_stage  = P_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            *out_access = P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            return;
        case P_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY:
            *out_stage  = P_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            *out_access = P_MEMORY_ACCESS_SHADER_SAMPLED_READ_BIT;
            return;
        case P_IMAGE_LAYOUT_GENERAL:
        case P_IMAGE_LAYOUT_PRESENT:
        case P_IMAGE_LAYOUT_UNDEFINED:
        default:
            *out_stage  = P_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            *out_access = P_MEMORY_ACCESS_NONE;
            return;
    }
}

static inline PBool debug_names_active(const Pigment* pigment)
{
    return pigment != NULL && pigment->config.debug_names_enabled && pigment->config.debug_utils_enabled;
}

static inline void set_object_name(const Pigment* pigment, VkObjectType type, uint64_t handle, const char* name)
{
    if(!debug_names_active(pigment) || name == NULL || handle == 0 || vkSetDebugUtilsObjectNameEXT == NULL)
    {
        return;
    }

    VkDebugUtilsObjectNameInfoEXT info = {
        .sType        = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
        .objectType   = type,
        .objectHandle = handle,
        .pObjectName  = name,
    };

    vkSetDebugUtilsObjectNameEXT(pigment->device->logical_device, &info);
}

static inline uint32_t unique_queue_families(PDeviceQueue* const* queues, uint32_t count, uint32_t* out_families)
{
    uint32_t family_count = 0;
    for(uint32_t i = 0; i < count; i++)
    {
        if(queues[i] == NULL)
        {
            continue;
        }

        uint32_t family = queues[i]->family_index;
        PBool found     = P_FALSE;
        for(uint32_t j = 0; j < family_count; j++)
        {
            if(out_families[j] == family)
            {
                found = P_TRUE;
                break;
            }
        }

        if(!found)
        {
            out_families[family_count++] = family;
        }
    }
    return family_count;
}

static inline PBool frame_supports_queue_family(const PFrame* frame, uint32_t family, PQueueFlags required)
{
    const PSwapchainDesc* desc = &frame->renderer->desc;
    for(uint32_t i = 0; i < desc->shared_queue_count; i++)
    {
        if(desc->shared_queues[i]->family_index == family)
        {
            return (desc->shared_queues[i]->flags & required) == required;
        }
    }

    return P_FALSE;
}

// device.c
PDevice* create_device(Pigment* pigment);
void destroy_device(Pigment* pigment);
PBool find_graphics_family(Pigment* pigment, VkPhysicalDevice device, uint32_t* out_family);
PBool device_supports_surface(VkPhysicalDevice device, uint32_t family_index, VkSurfaceKHR surface);
PDeviceQueue* device_find_queue(PDevice* device, PQueueFlags required);
PResult device_wait_idle(Pigment* pigment);
void device_record_loss(Pigment* pigment, VkResult result);
PResult device_result(Pigment* pigment, VkResult result);

static inline uint64_t device_queue_acquire_value(PDeviceQueue* queue)
{
    return atomic_fetch_add_explicit(&queue->next_value, 1, memory_order_relaxed) + 1;
}

static inline uint64_t device_queue_current_value(PDeviceQueue* queue)
{
    return atomic_load_explicit(&queue->submitted_value, memory_order_relaxed);
}

static inline PBool pigment_has_swapchain_maintenance1(Pigment* pigment)
{
    if(pigment == NULL || pigment->device == NULL || pigment->device->extensions == NULL)
    {
        return P_FALSE;
    }
    return name_in_list((const char* const*) pigment->device->extensions->names, pigment->device->extensions->size, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)
           || name_in_list((const char* const*) pigment->device->extensions->names, pigment->device->extensions->size, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
}

// surface.c
PResult recreate_swapchain(Pigment* pigment, PWindowRenderer* renderer);
VkSampleCountFlags supported_sample_counts(Pigment* pigment);

// commands.c
void stamp_uses_submit(PCommandBuffer** cmds, uint32_t count, uint32_t queue_slot, uint64_t value);
PResult pigment_resource_tracker_init(Pigment* pigment, PResourceTracker* tracker);
void pigment_resource_tracker_destroy(Pigment* pigment, PResourceTracker* tracker);
PBool resource_tracker_idle(Pigment* pigment, const PResourceTracker* tracker);
void resource_tracker_retain(PResourceTracker* tracker);
void resource_tracker_release(Pigment* pigment, PResourceTracker* tracker);
void resource_tracker_add(PResourceTracker* tracker, PTrackedResource* resource);

// image.c
VkImageView create_image_view(Pigment* pigment, VkImage image, VkImageViewType view_type, VkFormat format, VkImageAspectFlags aspect_flags, uint32_t base_mip, uint32_t mip_count, uint32_t base_layer, uint32_t layer_count);
PResult create_vk_image(Pigment* pigment, PImage* image, uint32_t width, uint32_t height, VkImageTiling tiling, const PVkAllocationCreateInfo* alloc_info);
VkImageLayout image_layout_to_vk(PImageLayout layout);
void image_destroy_view_cache(Pigment* pigment, PImage* image);
PImageView* image_get_or_create_view(Pigment* pigment, PImage* image, const PImageViewDesc* desc);

// synchronization.c
PResult wait_acquisition(Pigment* pigment, PSync* sync, uint32_t slot, uint64_t timeout_ns);

// swapchain_event.c
PSwapchainCallbackList* create_swapchain_callback_list(Pigment* pigment);
void destroy_swapchain_callback_list(Pigment* pigment, PSwapchainCallbackList* list);
void dispatch_swapchain_recreate(Pigment* pigment, const PSwapchainRecreateEvent* event);

// deletion.c

typedef enum PDeletionMode {
    P_DELETION_NO_WAIT,
    P_DELETION_ALLOW_WAIT,
    P_DELETION_ALREADY_IDLE,
} PDeletionMode;

PDeletionQueue* create_deletion_queue(Pigment* pigment);
void destroy_deletion_queue(Pigment* pigment, PDeletionQueue* queue);
PBool drain_deletion_queue(Pigment* pigment, PDeletionMode mode, uint64_t* destroyed_count);
PDeletionNode* create_tracker_deletion(Pigment* pigment);
PDeletionNode* create_resource_deletion(Pigment* pigment);
void defer_destroy_node(Pigment* pigment, PDeletionNode* node, PDestroyFn destroy_fn, void* resource);
void require_device_idle_for_deletion(PResourceTracker* tracker);
void prepare_swapchain_deletion(PSwapchain* swapchain);

// allocator.c
PResult init_gpu_allocator(Pigment* pigment);
void destroy_gpu_allocator(Pigment* pigment);

// log.c
PResult pigment_log_init(Pigment* pigment);
void pigment_log_destroy(Pigment* pigment);

#endif
