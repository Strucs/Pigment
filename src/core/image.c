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

#include "image.h"

#include "commands.h"
#include "deletion.h"

#include "internal.h"

#include <stdio.h>

#define PIGMENT_VIEW_CACHE_INITIAL_CAPACITY 4

typedef struct PImageResources {
    VkImage image;
    PVkAllocation* allocation;
    PImageViewCache view_cache;
    PResourceTracker* tracker;
} PImageResources;

static void destroy_image_immediate(Pigment* pigment, void* resource);
static void destroy_image_resources(Pigment* pigment, void* resource);
static void translate_image_type(PImageType type, VkImageType* out_image_type, VkImageCreateFlags* out_flags);
static VkImageUsageFlags translate_usage(PImageUsage usage);
static VkImageAspectFlags compute_aspect(VkFormat format, PImageUsage usage);
static PResult validate_host_mapped(Pigment* pigment, PImage* image, PImageType type);
static PResult allocate_resources(Pigment* pigment, PImage* image, uint32_t width, uint32_t height);
static void free_resources(Pigment* pigment, PImage* image);
static PImageViewType derive_view_type(PImage* image, uint32_t layer_count);
static VkImageAspectFlags aspect_to_vk(PImageAspect aspect, PImage* image);
static VkImageViewType view_type_to_vk(PImageViewType type);
static const char* resolve_view_name(const PImageViewDesc* view_desc, const PImage* image, char* buffer, size_t buffer_size);
static PBool command_buffer_has_graphics(Pigment* pigment, PCommandBuffer* cmd);

VkImage pigment_vk_image(PImage* image)
{
    return (image != NULL) ? image->image : VK_NULL_HANDLE;
}

VkImageView pigment_vk_image_view(PImageView* view)
{
    return (view != NULL) ? view->view : VK_NULL_HANDLE;
}

PFormatInfo pigment_format_info(PFormat format)
{
    switch(format)
    {
        case P_FORMAT_R8_UNORM:
        case P_FORMAT_R8_UINT:
            return (PFormatInfo) {1, 1, 1};
        case P_FORMAT_R8G8_UNORM:
        case P_FORMAT_R16_UINT:
            return (PFormatInfo) {1, 1, 2};
        case P_FORMAT_R8G8B8A8_UNORM:
        case P_FORMAT_R8G8B8A8_SRGB:
        case P_FORMAT_B8G8R8A8_UNORM:
        case P_FORMAT_B8G8R8A8_SRGB:
            return (PFormatInfo) {1, 1, 4};
        case P_FORMAT_R16G16B16A16_SFLOAT:
            return (PFormatInfo) {1, 1, 8};

        case P_FORMAT_BC1_RGB_UNORM:
        case P_FORMAT_BC1_RGB_SRGB:
        case P_FORMAT_BC1_RGBA_UNORM:
        case P_FORMAT_BC1_RGBA_SRGB:
        case P_FORMAT_BC4_UNORM:
        case P_FORMAT_BC4_SNORM:
            return (PFormatInfo) {4, 4, 8};
        case P_FORMAT_BC2_UNORM:
        case P_FORMAT_BC2_SRGB:
        case P_FORMAT_BC3_UNORM:
        case P_FORMAT_BC3_SRGB:
        case P_FORMAT_BC5_UNORM:
        case P_FORMAT_BC5_SNORM:
        case P_FORMAT_BC6H_UFLOAT:
        case P_FORMAT_BC6H_SFLOAT:
        case P_FORMAT_BC7_UNORM:
        case P_FORMAT_BC7_SRGB:
            return (PFormatInfo) {4, 4, 16};

        case P_FORMAT_ETC2_R8G8B8_UNORM:
        case P_FORMAT_ETC2_R8G8B8_SRGB:
        case P_FORMAT_ETC2_R8G8B8A1_UNORM:
        case P_FORMAT_ETC2_R8G8B8A1_SRGB:
        case P_FORMAT_EAC_R11_UNORM:
        case P_FORMAT_EAC_R11_SNORM:
            return (PFormatInfo) {4, 4, 8};
        case P_FORMAT_ETC2_R8G8B8A8_UNORM:
        case P_FORMAT_ETC2_R8G8B8A8_SRGB:
        case P_FORMAT_EAC_R11G11_UNORM:
        case P_FORMAT_EAC_R11G11_SNORM:
            return (PFormatInfo) {4, 4, 16};

        case P_FORMAT_ASTC_4x4_UNORM:
        case P_FORMAT_ASTC_4x4_SRGB:
            return (PFormatInfo) {4, 4, 16};
        case P_FORMAT_ASTC_5x4_UNORM:
        case P_FORMAT_ASTC_5x4_SRGB:
            return (PFormatInfo) {5, 4, 16};
        case P_FORMAT_ASTC_5x5_UNORM:
        case P_FORMAT_ASTC_5x5_SRGB:
            return (PFormatInfo) {5, 5, 16};
        case P_FORMAT_ASTC_6x5_UNORM:
        case P_FORMAT_ASTC_6x5_SRGB:
            return (PFormatInfo) {6, 5, 16};
        case P_FORMAT_ASTC_6x6_UNORM:
        case P_FORMAT_ASTC_6x6_SRGB:
            return (PFormatInfo) {6, 6, 16};
        case P_FORMAT_ASTC_8x5_UNORM:
        case P_FORMAT_ASTC_8x5_SRGB:
            return (PFormatInfo) {8, 5, 16};
        case P_FORMAT_ASTC_8x6_UNORM:
        case P_FORMAT_ASTC_8x6_SRGB:
            return (PFormatInfo) {8, 6, 16};
        case P_FORMAT_ASTC_8x8_UNORM:
        case P_FORMAT_ASTC_8x8_SRGB:
            return (PFormatInfo) {8, 8, 16};
        case P_FORMAT_ASTC_10x5_UNORM:
        case P_FORMAT_ASTC_10x5_SRGB:
            return (PFormatInfo) {10, 5, 16};
        case P_FORMAT_ASTC_10x6_UNORM:
        case P_FORMAT_ASTC_10x6_SRGB:
            return (PFormatInfo) {10, 6, 16};
        case P_FORMAT_ASTC_10x8_UNORM:
        case P_FORMAT_ASTC_10x8_SRGB:
            return (PFormatInfo) {10, 8, 16};
        case P_FORMAT_ASTC_10x10_UNORM:
        case P_FORMAT_ASTC_10x10_SRGB:
            return (PFormatInfo) {10, 10, 16};
        case P_FORMAT_ASTC_12x10_UNORM:
        case P_FORMAT_ASTC_12x10_SRGB:
            return (PFormatInfo) {12, 10, 16};
        case P_FORMAT_ASTC_12x12_UNORM:
        case P_FORMAT_ASTC_12x12_SRGB:
            return (PFormatInfo) {12, 12, 16};

        default:
            return (PFormatInfo) {0, 0, 0};
    }
}

uint64_t pigment_format_image_size(PFormat format, uint32_t width, uint32_t height)
{
    PFormatInfo info = pigment_format_info(format);
    if(info.block_size == 0 || info.block_width == 0 || info.block_height == 0)
    {
        return 0;
    }

    uint64_t blocks_x = (width + info.block_width - 1) / info.block_width;
    uint64_t blocks_y = (height + info.block_height - 1) / info.block_height;
    return blocks_x * blocks_y * info.block_size;
}

PFormatFeature pigment_format_features(Pigment* pigment, PFormat format)
{
    if(pigment == NULL || pigment->device == NULL)
    {
        return 0;
    }

    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(pigment->device->physical_device, (VkFormat) format, &props);
    VkFormatFeatureFlags vk = props.optimalTilingFeatures;

    PFormatFeature out = 0;
    if(vk & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
    {
        out |= P_FORMAT_FEATURE_SAMPLED;
    }
    if(vk & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
    {
        out |= P_FORMAT_FEATURE_SAMPLED_FILTER_LINEAR;
    }
    if(vk & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)
    {
        out |= P_FORMAT_FEATURE_STORAGE;
    }
    if(vk & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)
    {
        out |= P_FORMAT_FEATURE_COLOR_ATTACHMENT;
    }
    if(vk & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)
    {
        out |= P_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND;
    }
    if(vk & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
    {
        out |= P_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT;
    }
    if(vk & VK_FORMAT_FEATURE_BLIT_SRC_BIT)
    {
        out |= P_FORMAT_FEATURE_BLIT_SRC;
    }
    if(vk & VK_FORMAT_FEATURE_BLIT_DST_BIT)
    {
        out |= P_FORMAT_FEATURE_BLIT_DST;
    }
    if(vk & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)
    {
        out |= P_FORMAT_FEATURE_TRANSFER_SRC;
    }
    if(vk & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)
    {
        out |= P_FORMAT_FEATURE_TRANSFER_DST;
    }
    return out;
}

VkImageLayout image_layout_to_vk(PImageLayout layout)
{
    switch(layout)
    {
        case P_IMAGE_LAYOUT_UNDEFINED:
            return VK_IMAGE_LAYOUT_UNDEFINED;
        case P_IMAGE_LAYOUT_GENERAL:
            return VK_IMAGE_LAYOUT_GENERAL;
        case P_IMAGE_LAYOUT_COLOR_ATTACHMENT:
            return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        case P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        case P_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        case P_IMAGE_LAYOUT_SHADER_READ_ONLY:
            return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case P_IMAGE_LAYOUT_TRANSFER_SRC:
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case P_IMAGE_LAYOUT_TRANSFER_DST:
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case P_IMAGE_LAYOUT_PRESENT:
            return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        case P_IMAGE_LAYOUT_PREINITIALIZED:
            return VK_IMAGE_LAYOUT_PREINITIALIZED;
    }
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

void pigment_cmd_copy_buffer_to_image(Pigment* pigment, PCommandBuffer* cmd, PBuffer* src, PImage* dst, PImageLayout dst_layout, const PBufferImageCopy* regions, uint32_t region_count)
{
    if(pigment == NULL || cmd == NULL || src == NULL || dst == NULL || regions == NULL || region_count == 0)
    {
        return;
    }
    pigment_cmd_use_buffer(pigment, cmd, src);
    pigment_cmd_use_image(pigment, cmd, dst);

    P_STACK_OR_HEAP(VkBufferImageCopy, vk_regions, region_count);
    if(vk_regions == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < region_count; i++)
    {
        const PBufferImageCopy* r = &regions[i];
        vk_regions[i]             = (VkBufferImageCopy) {
            .bufferOffset                    = (VkDeviceSize) r->buffer_offset,
            .bufferRowLength                 = r->buffer_row_length,
            .bufferImageHeight               = r->buffer_image_height,
            .imageSubresource.aspectMask     = dst->aspect,
            .imageSubresource.mipLevel       = r->mip_level,
            .imageSubresource.baseArrayLayer = r->base_array_layer,
            .imageSubresource.layerCount     = r->layer_count,
            .imageOffset                     = {r->offset_x, r->offset_y, r->offset_z},
            .imageExtent                     = {r->extent_w, r->extent_h, r->extent_d},
        };
    }

    vkCmdCopyBufferToImage(cmd->buffer, src->buffer, dst->image, image_layout_to_vk(dst_layout), region_count, vk_regions);

    P_STACK_OR_HEAP_FREE(pigment, vk_regions);
}

void pigment_cmd_copy_image_to_buffer(Pigment* pigment, PCommandBuffer* cmd, PImage* src, PImageLayout src_layout, PBuffer* dst, const PBufferImageCopy* regions, uint32_t region_count)
{
    if(pigment == NULL || cmd == NULL || src == NULL || dst == NULL || regions == NULL || region_count == 0)
    {
        return;
    }
    pigment_cmd_use_image(pigment, cmd, src);
    pigment_cmd_use_buffer(pigment, cmd, dst);

    P_STACK_OR_HEAP(VkBufferImageCopy, vk_regions, region_count);
    if(vk_regions == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < region_count; i++)
    {
        const PBufferImageCopy* r = &regions[i];
        vk_regions[i]             = (VkBufferImageCopy) {
            .bufferOffset                    = (VkDeviceSize) r->buffer_offset,
            .bufferRowLength                 = r->buffer_row_length,
            .bufferImageHeight               = r->buffer_image_height,
            .imageSubresource.aspectMask     = src->aspect,
            .imageSubresource.mipLevel       = r->mip_level,
            .imageSubresource.baseArrayLayer = r->base_array_layer,
            .imageSubresource.layerCount     = r->layer_count,
            .imageOffset                     = {r->offset_x, r->offset_y, r->offset_z},
            .imageExtent                     = {r->extent_w, r->extent_h, r->extent_d},
        };
    }

    vkCmdCopyImageToBuffer(cmd->buffer, src->image, image_layout_to_vk(src_layout), dst->buffer, region_count, vk_regions);

    P_STACK_OR_HEAP_FREE(pigment, vk_regions);
}

void pigment_cmd_copy_image(Pigment* pigment, PCommandBuffer* cmd, PImage* src, PImageLayout src_layout, PImage* dst, PImageLayout dst_layout, const PImageCopy* regions, uint32_t region_count)
{
    if(pigment == NULL || cmd == NULL || src == NULL || dst == NULL || regions == NULL || region_count == 0)
    {
        return;
    }
    pigment_cmd_use_image(pigment, cmd, src);
    pigment_cmd_use_image(pigment, cmd, dst);

    P_STACK_OR_HEAP(VkImageCopy, vk_regions, region_count);
    if(vk_regions == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < region_count; i++)
    {
        const PImageCopy* r = &regions[i];
        vk_regions[i]       = (VkImageCopy) {
            .srcSubresource = {.aspectMask = src->aspect, .mipLevel = r->src_mip_level, .baseArrayLayer = r->src_base_array_layer, .layerCount = r->src_layer_count},
            .srcOffset      = {r->src_offset_x, r->src_offset_y, r->src_offset_z},
            .dstSubresource = {.aspectMask = dst->aspect, .mipLevel = r->dst_mip_level, .baseArrayLayer = r->dst_base_array_layer, .layerCount = r->dst_layer_count},
            .dstOffset      = {r->dst_offset_x, r->dst_offset_y, r->dst_offset_z},
            .extent         = {r->extent_w, r->extent_h, r->extent_d},
        };
    }

    vkCmdCopyImage(cmd->buffer, src->image, image_layout_to_vk(src_layout), dst->image, image_layout_to_vk(dst_layout), region_count, vk_regions);

    P_STACK_OR_HEAP_FREE(pigment, vk_regions);
}

void pigment_cmd_blit_image(Pigment* pigment, PCommandBuffer* cmd, PImage* src, PImageLayout src_layout, PImage* dst, PImageLayout dst_layout, const PImageBlit* regions, uint32_t region_count, PFilteringMode filter)
{
    if(pigment == NULL || cmd == NULL || src == NULL || dst == NULL || regions == NULL || region_count == 0)
    {
        return;
    }

    if(!command_buffer_has_graphics(pigment, cmd))
    {
        PLOG_ERROR(pigment, "Image blits require a graphics queue family.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    pigment_cmd_use_image(pigment, cmd, src);
    pigment_cmd_use_image(pigment, cmd, dst);

    P_STACK_OR_HEAP(VkImageBlit, vk_regions, region_count);
    if(vk_regions == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < region_count; i++)
    {
        const PImageBlit* r = &regions[i];
        vk_regions[i]       = (VkImageBlit) {
            .srcSubresource = {.aspectMask = src->aspect, .mipLevel = r->src_mip_level, .baseArrayLayer = r->src_base_array_layer, .layerCount = r->src_layer_count},
            .srcOffsets     = {{r->src_min_x, r->src_min_y, r->src_min_z}, {r->src_max_x, r->src_max_y, r->src_max_z}},
            .dstSubresource = {.aspectMask = dst->aspect, .mipLevel = r->dst_mip_level, .baseArrayLayer = r->dst_base_array_layer, .layerCount = r->dst_layer_count},
            .dstOffsets     = {{r->dst_min_x, r->dst_min_y, r->dst_min_z}, {r->dst_max_x, r->dst_max_y, r->dst_max_z}},
        };
    }

    VkFilter vk_filter = (filter == P_FILTERING_MODE_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    vkCmdBlitImage(cmd->buffer, src->image, image_layout_to_vk(src_layout), dst->image, image_layout_to_vk(dst_layout), region_count, vk_regions, vk_filter);

    P_STACK_OR_HEAP_FREE(pigment, vk_regions);
}

void pigment_cmd_generate_mipmaps(Pigment* pigment, PCommandBuffer* cmd, PImage* image, uint32_t base_layer, uint32_t layer_count, PImageLayout final_layout)
{
    if(pigment == NULL || cmd == NULL || image == NULL || image->mip_levels == 0 || layer_count == 0)
    {
        return;
    }

    if(!command_buffer_has_graphics(pigment, cmd))
    {
        PLOG_ERROR(pigment, "Mipmap generation requires a graphics queue family.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    int32_t mip_width  = (int32_t) image->width;
    int32_t mip_height = (int32_t) image->height;
    int32_t mip_depth  = (int32_t) image->depth;

    for(uint32_t i = 1; i < image->mip_levels; i++)
    {
        PImageBarrier prepare_src = {
            .image       = image,
            .old_layout  = P_IMAGE_LAYOUT_TRANSFER_DST,
            .new_layout  = P_IMAGE_LAYOUT_TRANSFER_SRC,
            .src         = {P_PIPELINE_STAGE_TRANSFER_BIT, P_MEMORY_ACCESS_TRANSFER_WRITE_BIT},
            .dst         = {P_PIPELINE_STAGE_TRANSFER_BIT,  P_MEMORY_ACCESS_TRANSFER_READ_BIT},
            .base_mip    = i - 1,
            .mip_count   = 1,
            .base_layer  = base_layer,
            .layer_count = layer_count,
        };
        pigment_cmd_image_barriers(pigment, cmd, &prepare_src, 1);

        PImageBlit blit = {
            .src_mip_level        = i - 1,
            .src_base_array_layer = base_layer,
            .src_layer_count      = layer_count,
            .src_max_x            = mip_width,
            .src_max_y            = mip_height,
            .src_max_z            = mip_depth,
            .dst_mip_level        = i,
            .dst_base_array_layer = base_layer,
            .dst_layer_count      = layer_count,
            .dst_max_x            = mip_width > 1 ? mip_width / 2 : 1,
            .dst_max_y            = mip_height > 1 ? mip_height / 2 : 1,
            .dst_max_z            = mip_depth > 1 ? mip_depth / 2 : 1,
        };
        pigment_cmd_blit_image(pigment, cmd, image, P_IMAGE_LAYOUT_TRANSFER_SRC, image, P_IMAGE_LAYOUT_TRANSFER_DST, &blit, 1, P_FILTERING_MODE_LINEAR);

        PImageBarrier finalize_src = {
            .image       = image,
            .old_layout  = P_IMAGE_LAYOUT_TRANSFER_SRC,
            .new_layout  = final_layout,
            .src         = {       P_PIPELINE_STAGE_TRANSFER_BIT,       P_MEMORY_ACCESS_TRANSFER_READ_BIT},
            .dst         = {P_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, P_MEMORY_ACCESS_SHADER_SAMPLED_READ_BIT},
            .base_mip    = i - 1,
            .mip_count   = 1,
            .base_layer  = base_layer,
            .layer_count = layer_count,
        };
        pigment_cmd_image_barriers(pigment, cmd, &finalize_src, 1);

        if(mip_width > 1)
        {
            mip_width /= 2;
        }
        if(mip_height > 1)
        {
            mip_height /= 2;
        }
        if(mip_depth > 1)
        {
            mip_depth /= 2;
        }
    }

    PImageBarrier finalize_last = {
        .image       = image,
        .old_layout  = P_IMAGE_LAYOUT_TRANSFER_DST,
        .new_layout  = final_layout,
        .src         = {       P_PIPELINE_STAGE_TRANSFER_BIT,      P_MEMORY_ACCESS_TRANSFER_WRITE_BIT},
        .dst         = {P_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, P_MEMORY_ACCESS_SHADER_SAMPLED_READ_BIT},
        .base_mip    = image->mip_levels - 1,
        .mip_count   = 1,
        .base_layer  = base_layer,
        .layer_count = layer_count,
    };
    pigment_cmd_image_barriers(pigment, cmd, &finalize_last, 1);
}

PImage* pigment_create_image(Pigment* pigment, const PImageDesc* desc)
{
    if(pigment == NULL || desc == NULL || desc->width == 0 || desc->height == 0)
    {
        return NULL;
    }

    const PImageUsage attachment_usage = P_IMAGE_USAGE_RENDER_COLOR | P_IMAGE_USAGE_RENDER_DEPTH;
    if((desc->usage & P_IMAGE_USAGE_TRANSIENT_ATTACHMENT)
       && (!(desc->usage & attachment_usage) || (desc->usage & ~(attachment_usage | P_IMAGE_USAGE_TRANSIENT_ATTACHMENT))))
    {
        PLOG_ERROR(pigment, "Transient image usage must be combined only with render color or render depth usage.");
        return NULL;
    }

    PImage* image = P_NEW_FOR_OBJECT(pigment, image);
    if(image == NULL)
    {
        return NULL;
    }

    image->tracker = pigment_create_resource_tracker(pigment);
    if(image->tracker == NULL)
    {
        P_FREE(pigment, image);
        return NULL;
    }
    image->owns_tracker = P_TRUE;

    image->vk_format    = (VkFormat) desc->format;
    image->vk_usage     = translate_usage(desc->usage);
    image->vk_samples   = (desc->samples == 0) ? VK_SAMPLE_COUNT_1_BIT : (VkSampleCountFlagBits) desc->samples;
    image->mip_levels   = (desc->mip_levels == 0) ? 1 : desc->mip_levels;
    image->aspect       = compute_aspect(image->vk_format, desc->usage);
    image->depth        = (desc->depth == 0) ? 1 : desc->depth;
    image->array_layers = (desc->array_layers == 0) ? 1 : desc->array_layers;
    image->name         = desc->name;
    image->host_mapped  = (desc->flags & P_IMAGE_FLAG_HOST_MAPPED) != 0;
    translate_image_type(desc->type, &image->vk_image_type, &image->vk_create_flags);

    if(image->vk_samples != VK_SAMPLE_COUNT_1_BIT && image->mip_levels > 1)
    {
        PLOG_WARN(pigment, "MSAA image cannot have mipmaps (samples=%u, mip_levels=%u). Clamping mip_levels to 1.", (unsigned) image->vk_samples, image->mip_levels);
        image->mip_levels = 1;
    }

    if(image->host_mapped && validate_host_mapped(pigment, image, desc->type) != PIGMENT_SUCCESS)
    {
        pigment_destroy_resource_tracker(pigment, image->tracker);
        P_FREE(pigment, image);
        return NULL;
    }

    if(desc->shared_queue_count > 0)
    {
        image->shared_families = P_NEW_ARRAY_FOR_OBJECT(pigment, image->shared_families, desc->shared_queue_count);
        if(image->shared_families == NULL)
        {
            pigment_destroy_resource_tracker(pigment, image->tracker);
            P_FREE(pigment, image);
            return NULL;
        }
        image->shared_family_count = unique_queue_families(desc->shared_queues, desc->shared_queue_count, image->shared_families);
    }

    if(allocate_resources(pigment, image, desc->width, desc->height) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create image (%ux%u, format=%d).", desc->width, desc->height, desc->format);
        P_FREE(pigment, image->shared_families);
        pigment_destroy_resource_tracker(pigment, image->tracker);
        P_FREE(pigment, image);
        return NULL;
    }

    return image;
}

void pigment_destroy_image(Pigment* pigment, PImage* image)
{
    if(pigment == NULL || image == NULL)
    {
        return;
    }

    if(image->owns_tracker)
    {
        pigment_defer_destroy_tracked(pigment, destroy_image_immediate, image, image->tracker);
    }
    else
    {
        resource_tracker_release(pigment, image->tracker);
    }
}

PImage* pigment_vk_wrap_image(Pigment* pigment, VkImage vk_image, VkFormat format, VkImageUsageFlags usage, uint32_t width, uint32_t height, PResourceTracker* tracker)
{
    if(pigment == NULL || vk_image == VK_NULL_HANDLE)
    {
        return NULL;
    }

    PImage* image = P_NEW_FOR_OBJECT(pigment, image);
    if(image == NULL)
    {
        return NULL;
    }

    image->owns_tracker = tracker == NULL;
    image->tracker      = tracker != NULL ? tracker : pigment_create_resource_tracker(pigment);
    if(image->tracker == NULL)
    {
        P_FREE(pigment, image);
        return NULL;
    }

    image->image            = vk_image;
    image->image_allocation = NULL;
    image->wrapped          = P_TRUE;
    image->width            = width;
    image->height           = height;
    image->depth            = 1;
    image->mip_levels       = 1;
    image->array_layers     = 1;
    image->vk_format        = format;
    image->vk_usage         = usage;
    image->vk_image_type    = VK_IMAGE_TYPE_2D;
    image->vk_samples       = VK_SAMPLE_COUNT_1_BIT;
    image->aspect           = VK_IMAGE_ASPECT_COLOR_BIT;
    image->name             = "external_image";

    if(!image->owns_tracker)
    {
        image->deletion.destroy_fn = destroy_image_immediate;
        image->deletion.resource   = image;
        resource_tracker_add(image->tracker, &image->deletion);
    }

    return image;
}

static void destroy_image_immediate(Pigment* pigment, void* resource)
{
    PImage* image = (PImage*) resource;
    free_resources(pigment, image);
    P_FREE(pigment, image->shared_families);
    if(image->owns_tracker)
    {
        pigment_destroy_resource_tracker(pigment, image->tracker);
    }
    P_FREE(pigment, image);
}

void pigment_image_resize(Pigment* pigment, PImage* image, uint32_t width, uint32_t height)
{
    if(pigment == NULL || image == NULL || width == 0 || height == 0)
    {
        return;
    }
    if(image->width == width && image->height == height)
    {
        return;
    }

    if(image->wrapped)
    {
        PLOG_ERROR(pigment, "Cannot resize an external image.");
        return;
    }

    PImageResources* old = P_NEW_FOR_OBJECT(pigment, old);
    if(old == NULL)
    {
        PLOG_ERROR(pigment, "Failed to retain image resources for resize.");
        return;
    }

    // Build the replacement without modifying the current image on failure.
    PImage replacement           = *image;
    replacement.image            = VK_NULL_HANDLE;
    replacement.image_allocation = NULL;
    replacement.view_cache       = (PImageViewCache) {0};
    replacement.mapped           = NULL;
    replacement.row_pitch        = 0;
    replacement.tracker          = pigment_create_resource_tracker(pigment);
    if(replacement.tracker == NULL)
    {
        P_FREE(pigment, old);
        PLOG_ERROR(pigment, "Failed to create image tracker for resize.");
        return;
    }

    if(allocate_resources(pigment, &replacement, width, height) != PIGMENT_SUCCESS)
    {
        free_resources(pigment, &replacement);
        pigment_destroy_resource_tracker(pigment, replacement.tracker);
        P_FREE(pigment, old);
        PLOG_ERROR(pigment, "Failed to resize image to %ux%u.", width, height);
        return;
    }

    old->image      = image->image;
    old->allocation = image->image_allocation;
    old->view_cache = image->view_cache;
    old->tracker    = image->tracker;
    *image          = replacement;

    // Recorded commands retain the tracker of the allocation they reference.
    pigment_defer_destroy_tracked(pigment, destroy_image_resources, old, old->tracker);
}

static void destroy_image_resources(Pigment* pigment, void* resource)
{
    PImageResources* res = (PImageResources*) resource;
    PVkAllocator* alloc  = pigment->gpu_allocator;

    for(uint32_t i = 0; i < res->view_cache.count; i++)
    {
        vkDestroyImageView(pigment->device->logical_device, res->view_cache.views[i]->view, &pigment->vk_alloc);
        P_FREE(pigment, res->view_cache.views[i]);
    }
    P_FREE(pigment, res->view_cache.views);

    if(res->image != VK_NULL_HANDLE)
    {
        alloc->destroy_image(alloc->user_data, res->image, res->allocation);
    }
    pigment_destroy_resource_tracker(pigment, res->tracker);
    P_FREE(pigment, res);
}

uint32_t pigment_image_width(PImage* image)
{
    return (image != NULL) ? image->width : 0;
}

uint32_t pigment_image_height(PImage* image)
{
    return (image != NULL) ? image->height : 0;
}

PImageUsage pigment_image_usage(PImage* image)
{
    if(image == NULL)
    {
        return 0;
    }

    VkImageUsageFlags vk = image->vk_usage;
    PImageUsage out      = 0;
    if(vk & VK_IMAGE_USAGE_SAMPLED_BIT)
    {
        out |= P_IMAGE_USAGE_SAMPLED;
    }
    if(vk & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
    {
        out |= P_IMAGE_USAGE_RENDER_COLOR;
    }
    if(vk & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
    {
        out |= P_IMAGE_USAGE_RENDER_DEPTH;
    }
    if(vk & VK_IMAGE_USAGE_STORAGE_BIT)
    {
        out |= P_IMAGE_USAGE_STORAGE;
    }
    if(vk & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
    {
        out |= P_IMAGE_USAGE_TRANSFER_SRC;
    }
    if(vk & VK_IMAGE_USAGE_TRANSFER_DST_BIT)
    {
        out |= P_IMAGE_USAGE_TRANSFER_DST;
    }
    if(vk & VK_IMAGE_USAGE_HOST_TRANSFER_BIT)
    {
        out |= P_IMAGE_USAGE_HOST_TRANSFER;
    }
    if(vk & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
    {
        out |= P_IMAGE_USAGE_TRANSIENT_ATTACHMENT;
    }

    return out;
}

void* pigment_image_mapped(PImage* image)
{
    return (image != NULL) ? image->mapped : NULL;
}

uint64_t pigment_image_row_pitch(PImage* image)
{
    return (image != NULL) ? image->row_pitch : 0;
}

void pigment_image_flush(Pigment* pigment, PImage* image)
{
    if(pigment == NULL || image == NULL || image->mapped == NULL)
    {
        return;
    }

    if(image->memory_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
    {
        return;
    }

    PVkAllocator* alloc = pigment->gpu_allocator;
    alloc->flush(alloc->user_data, image->image_allocation, 0, VK_WHOLE_SIZE);
}

void pigment_image_invalidate(Pigment* pigment, PImage* image)
{
    if(pigment == NULL || image == NULL || image->mapped == NULL)
    {
        return;
    }

    if(image->memory_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
    {
        return;
    }

    PVkAllocator* alloc = pigment->gpu_allocator;
    alloc->invalidate(alloc->user_data, image->image_allocation, 0, VK_WHOLE_SIZE);
}

PResult pigment_image_wait(Pigment* pigment, PImage* image)
{
    if(image == NULL)
    {
        return PIGMENT_SUCCESS;
    }

    return pigment_resource_tracker_wait(pigment, image->tracker);
}

void pigment_image_write(Pigment* pigment, PImage* image, PImageLayout layout, const PHostImageCopy* regions, uint32_t region_count)
{
    if(pigment == NULL || image == NULL || regions == NULL || region_count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkMemoryToImageCopy, vk_regions, region_count);
    if(vk_regions == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < region_count; i++)
    {
        const PHostImageCopy* r = &regions[i];
        vk_regions[i]           = (VkMemoryToImageCopy) {
            .sType                           = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
            .pHostPointer                    = r->host_pointer,
            .memoryRowLength                 = r->memory_row_length,
            .memoryImageHeight               = r->memory_image_height,
            .imageSubresource.aspectMask     = image->aspect,
            .imageSubresource.mipLevel       = r->mip_level,
            .imageSubresource.baseArrayLayer = r->base_array_layer,
            .imageSubresource.layerCount     = r->layer_count,
            .imageOffset                     = {r->offset_x, r->offset_y, r->offset_z},
            .imageExtent                     = {r->extent_w, r->extent_h, r->extent_d},
        };
    }

    VkCopyMemoryToImageInfo info = {
        .sType          = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
        .dstImage       = image->image,
        .dstImageLayout = image_layout_to_vk(layout),
        .regionCount    = region_count,
        .pRegions       = vk_regions,
    };

    VkResult result = vkCopyMemoryToImageEXT(pigment->device->logical_device, &info);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "vkCopyMemoryToImage failed (result: %d).", result);
    }

    P_STACK_OR_HEAP_FREE(pigment, vk_regions);
}

void pigment_image_read(Pigment* pigment, PImage* image, PImageLayout layout, const PHostImageCopy* regions, uint32_t region_count)
{
    if(pigment == NULL || image == NULL || regions == NULL || region_count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkImageToMemoryCopy, vk_regions, region_count);
    if(vk_regions == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < region_count; i++)
    {
        const PHostImageCopy* r = &regions[i];
        vk_regions[i]           = (VkImageToMemoryCopy) {
            .sType                           = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
            .pHostPointer                    = r->host_pointer,
            .memoryRowLength                 = r->memory_row_length,
            .memoryImageHeight               = r->memory_image_height,
            .imageSubresource.aspectMask     = image->aspect,
            .imageSubresource.mipLevel       = r->mip_level,
            .imageSubresource.baseArrayLayer = r->base_array_layer,
            .imageSubresource.layerCount     = r->layer_count,
            .imageOffset                     = {r->offset_x, r->offset_y, r->offset_z},
            .imageExtent                     = {r->extent_w, r->extent_h, r->extent_d},
        };
    }

    VkCopyImageToMemoryInfo info = {
        .sType          = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
        .srcImage       = image->image,
        .srcImageLayout = image_layout_to_vk(layout),
        .regionCount    = region_count,
        .pRegions       = vk_regions,
    };

    VkResult result = vkCopyImageToMemoryEXT(pigment->device->logical_device, &info);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "vkCopyImageToMemory failed (result: %d).", result);
    }

    P_STACK_OR_HEAP_FREE(pigment, vk_regions);
}

void pigment_image_host_transition(Pigment* pigment, const PHostImageTransition* transitions, uint32_t count)
{
    if(pigment == NULL || transitions == NULL || count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkHostImageLayoutTransitionInfo, vk_transitions, count);
    if(vk_transitions == NULL)
    {
        return;
    }

    uint32_t valid = 0;
    for(uint32_t i = 0; i < count; i++)
    {
        const PHostImageTransition* transition = &transitions[i];
        if(transition->image == NULL)
        {
            continue;
        }

        vk_transitions[valid++] = (VkHostImageLayoutTransitionInfo) {
            .sType                           = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
            .image                           = transition->image->image,
            .oldLayout                       = image_layout_to_vk(transition->old_layout),
            .newLayout                       = image_layout_to_vk(transition->new_layout),
            .subresourceRange.aspectMask     = transition->image->aspect,
            .subresourceRange.baseMipLevel   = transition->base_mip,
            .subresourceRange.levelCount     = (transition->mip_count == 0) ? (transition->image->mip_levels - transition->base_mip) : transition->mip_count,
            .subresourceRange.baseArrayLayer = transition->base_layer,
            .subresourceRange.layerCount     = (transition->layer_count == 0) ? (transition->image->array_layers - transition->base_layer) : transition->layer_count,
        };
    }

    if(valid > 0)
    {
        VkResult result = vkTransitionImageLayoutEXT(pigment->device->logical_device, valid, vk_transitions);
        if(device_result(pigment, result) != PIGMENT_SUCCESS)
        {
            PLOG_ERROR(pigment, "vkTransitionImageLayout failed (result: %d).", result);
        }
    }

    P_STACK_OR_HEAP_FREE(pigment, vk_transitions);
}

PResult create_vk_image(Pigment* pigment, PImage* image, uint32_t width, uint32_t height, VkImageTiling tiling, const PVkAllocationCreateInfo* alloc_info)
{
    PBool concurrent = image->shared_family_count > 1;

    VkImageCreateInfo image_create_info = {
        .sType                 = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType             = image->vk_image_type,
        .extent.width          = width,
        .extent.height         = height,
        .extent.depth          = image->depth,
        .mipLevels             = image->mip_levels,
        .arrayLayers           = image->array_layers,
        .format                = image->vk_format,
        .tiling                = tiling,
        .initialLayout         = image->host_mapped ? VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_UNDEFINED,
        .usage                 = image->vk_usage,
        .samples               = image->vk_samples ? image->vk_samples : VK_SAMPLE_COUNT_1_BIT,
        .sharingMode           = concurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrent ? image->shared_family_count : 0,
        .pQueueFamilyIndices   = concurrent ? image->shared_families : NULL,
        .flags                 = image->vk_create_flags,
    };

    PVkAllocator* alloc = pigment->gpu_allocator;

    VkResult result = alloc->create_image(alloc->user_data, &image_create_info, alloc_info, &image->image, &image->image_allocation);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_TRACE(pigment, "Failed to create image (result: %d).", result);
        return pigment_device_lost(pigment) ? PIGMENT_ERROR_DEVICE_LOST : PIGMENT_ERROR_VULKAN;
    }

    set_object_name(pigment, VK_OBJECT_TYPE_IMAGE, (uint64_t) image->image, image->name);

    return PIGMENT_SUCCESS;
}

VkImageView create_image_view(Pigment* pigment, VkImage image, VkImageViewType view_type, VkFormat format, VkImageAspectFlags aspect_flags, uint32_t base_mip, uint32_t mip_count, uint32_t base_layer, uint32_t layer_count)
{
    VkDevice device = pigment->device->logical_device;
    VkImageView image_view;

    VkImageViewCreateInfo view_create_info = {
        .sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image                           = image,
        .viewType                        = view_type,
        .format                          = format,
        .subresourceRange.aspectMask     = aspect_flags,
        .subresourceRange.baseMipLevel   = base_mip,
        .subresourceRange.levelCount     = mip_count,
        .subresourceRange.baseArrayLayer = base_layer,
        .subresourceRange.layerCount     = layer_count,
    };

    VkResult result = vkCreateImageView(device, &view_create_info, &pigment->vk_alloc, &image_view);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create image view! (result: %d).", result);
        return NULL;
    }

    return image_view;
}

PImageView* image_get_or_create_view(Pigment* pigment, PImage* image, const PImageViewDesc* desc)
{
    if(image == NULL || desc == NULL)
    {
        return NULL;
    }

    PImageViewDesc view_desc = *desc;
    if(view_desc.format == P_FORMAT_UNDEFINED)
    {
        view_desc.format = (PFormat) image->vk_format;
    }
    if(view_desc.layer_count == 0)
    {
        view_desc.layer_count = image->array_layers - view_desc.base_layer;
    }
    if(view_desc.mip_count == 0)
    {
        view_desc.mip_count = image->mip_levels - view_desc.base_mip;
    }
    if(view_desc.view_type == P_IMAGE_VIEW_TYPE_AUTO)
    {
        view_desc.view_type = derive_view_type(image, view_desc.layer_count);
    }

    VkImageAspectFlags vk_aspect = aspect_to_vk(view_desc.aspect, image);
    PImageViewCache* cache       = &image->view_cache;
    for(uint32_t i = 0; i < cache->count; i++)
    {
        const PImageViewDesc* key = &cache->views[i]->desc;
        if(key->format == view_desc.format
           && aspect_to_vk(key->aspect, image) == vk_aspect
           && key->view_type == view_desc.view_type
           && key->base_layer == view_desc.base_layer
           && key->layer_count == view_desc.layer_count
           && key->base_mip == view_desc.base_mip
           && key->mip_count == view_desc.mip_count)
        {
            return cache->views[i];
        }
    }

    VkImageViewType vk_view_type = view_type_to_vk(view_desc.view_type);
    VkFormat vk_format           = (VkFormat) view_desc.format;

    VkImageView new_handle = create_image_view(pigment, image->image, vk_view_type, vk_format, vk_aspect, view_desc.base_mip, view_desc.mip_count, view_desc.base_layer, view_desc.layer_count);
    if(new_handle == VK_NULL_HANDLE)
    {
        return NULL;
    }

    if(P_ARRAY_RESERVE_CACHE(pigment, cache->views, cache->count, cache->capacity, 1, PIGMENT_VIEW_CACHE_INITIAL_CAPACITY) != PIGMENT_SUCCESS)
    {
        vkDestroyImageView(pigment->device->logical_device, new_handle, &pigment->vk_alloc);
        return NULL;
    }

    PImageView* view = P_NEW_FOR_OBJECT(pigment, view);
    if(view == NULL)
    {
        vkDestroyImageView(pigment->device->logical_device, new_handle, &pigment->vk_alloc);
        return NULL;
    }

    view->desc = view_desc;
    view->view = new_handle;

    if(debug_names_active(pigment))
    {
        char auto_name[160];
        set_object_name(pigment, VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t) new_handle, resolve_view_name(&view_desc, image, auto_name, sizeof(auto_name)));
    }

    cache->views[cache->count++] = view;
    return view;
}

void image_destroy_view_cache(Pigment* pigment, PImage* image)
{
    if(image == NULL || image->view_cache.views == NULL)
    {
        return;
    }
    PImageViewCache* cache = &image->view_cache;

    for(uint32_t i = 0; i < cache->count; i++)
    {
        vkDestroyImageView(pigment->device->logical_device, cache->views[i]->view, &pigment->vk_alloc);
        P_FREE(pigment, cache->views[i]);
    }

    P_FREE(pigment, cache->views);
    *cache = (PImageViewCache) {0};
}

static void translate_image_type(PImageType type, VkImageType* out_image_type, VkImageCreateFlags* out_flags)
{
    *out_flags = 0;
    switch(type)
    {
        case P_IMAGE_TYPE_2D:
        case P_IMAGE_TYPE_2D_ARRAY:
            *out_image_type = VK_IMAGE_TYPE_2D;
            break;
        case P_IMAGE_TYPE_CUBE:
        case P_IMAGE_TYPE_CUBE_ARRAY:
            *out_image_type = VK_IMAGE_TYPE_2D;
            *out_flags      = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
            break;
        case P_IMAGE_TYPE_3D:
            *out_image_type = VK_IMAGE_TYPE_3D;
            break;
    }
}

static VkImageUsageFlags translate_usage(PImageUsage usage)
{
    VkImageUsageFlags out = 0;
    if(usage & P_IMAGE_USAGE_SAMPLED)
    {
        out |= VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    if(usage & P_IMAGE_USAGE_RENDER_COLOR)
    {
        out |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if(usage & P_IMAGE_USAGE_RENDER_DEPTH)
    {
        out |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    if(usage & P_IMAGE_USAGE_STORAGE)
    {
        out |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    if(usage & P_IMAGE_USAGE_TRANSFER_SRC)
    {
        out |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    if(usage & P_IMAGE_USAGE_TRANSFER_DST)
    {
        out |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    if(usage & P_IMAGE_USAGE_HOST_TRANSFER)
    {
        out |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
    }
    if(usage & P_IMAGE_USAGE_TRANSIENT_ATTACHMENT)
    {
        out |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    }

    return out;
}

static VkImageAspectFlags compute_aspect(VkFormat format, PImageUsage usage)
{
    if(usage & P_IMAGE_USAGE_RENDER_DEPTH)
    {
        if(format == VK_FORMAT_S8_UINT)
        {
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        }

        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        if(format == VK_FORMAT_D32_SFLOAT_S8_UINT
           || format == VK_FORMAT_D24_UNORM_S8_UINT
           || format == VK_FORMAT_D16_UNORM_S8_UINT)
        {
            aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }

        return aspect;
    }

    return VK_IMAGE_ASPECT_COLOR_BIT;
}

static PResult validate_host_mapped(Pigment* pigment, PImage* image, PImageType type)
{
    if(type != P_IMAGE_TYPE_2D)
    {
        PLOG_ERROR(pigment, "Host-mapped images must be P_IMAGE_TYPE_2D.");
        return PIGMENT_ERROR;
    }

    if(image->mip_levels > 1 || image->array_layers > 1 || image->depth > 1 || image->vk_samples != VK_SAMPLE_COUNT_1_BIT)
    {
        PLOG_ERROR(pigment, "Host-mapped images must have mip_levels=1, array_layers=1, depth=1, samples=1.");
        return PIGMENT_ERROR;
    }

    VkImageFormatProperties fmt_props;
    VkResult fr = vkGetPhysicalDeviceImageFormatProperties(pigment->device->physical_device, image->vk_format, image->vk_image_type, VK_IMAGE_TILING_LINEAR, image->vk_usage, image->vk_create_flags, &fmt_props);
    if(fr != VK_SUCCESS)
    {
        PLOG_ERROR(pigment, "Format/usage combination not supported for host-mapped images.");
        return PIGMENT_ERROR;
    }

    return PIGMENT_SUCCESS;
}

static PResult allocate_resources(Pigment* pigment, PImage* image, uint32_t width, uint32_t height)
{
    VkImageTiling tiling = image->host_mapped ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;

    PVkAllocationCreateInfo alloc_info = {
        .debug_name = image->name,
    };
    if(image->host_mapped)
    {
        alloc_info.required_flags  = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        alloc_info.preferred_flags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    }
    else
    {
        alloc_info.required_flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        if(image->vk_usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
        {
            alloc_info.preferred_flags = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
        }
    }

    if(create_vk_image(pigment, image, width, height, tiling, &alloc_info) != PIGMENT_SUCCESS)
    {
        return pigment_device_lost(pigment) ? PIGMENT_ERROR_DEVICE_LOST : PIGMENT_ERROR_VULKAN;
    }

    image->width        = width;
    image->height       = height;
    image->memory_flags = pigment->gpu_allocator->get_memory_flags(pigment->gpu_allocator->user_data, image->image_allocation);

    if(image->host_mapped)
    {
        VkImageSubresource subresource = {.aspectMask = image->aspect};
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(pigment->device->logical_device, image->image, &subresource, &layout);
        image->row_pitch = (uint64_t) layout.rowPitch;

        void* base      = NULL;
        VkResult result = pigment->gpu_allocator->map(pigment->gpu_allocator->user_data, image->image_allocation, &base);
        if(device_result(pigment, result) == PIGMENT_SUCCESS && base != NULL)
        {
            image->mapped = (char*) base + layout.offset;
        }
    }

    // INHERIT format/aspect from image, AUTO view_type, 0 layers/mips -> all
    PImageViewDesc full_view_desc = {0};

    if(image_get_or_create_view(pigment, image, &full_view_desc) == NULL)
    {
        pigment->gpu_allocator->destroy_image(pigment->gpu_allocator->user_data, image->image, image->image_allocation);
        image->image            = VK_NULL_HANDLE;
        image->image_allocation = NULL;
        return pigment_device_lost(pigment) ? PIGMENT_ERROR_DEVICE_LOST : PIGMENT_ERROR_VULKAN;
    }

    return PIGMENT_SUCCESS;
}

static void free_resources(Pigment* pigment, PImage* image)
{
    PVkAllocator* alloc = pigment->gpu_allocator;

    image_destroy_view_cache(pigment, image);

    if(image->wrapped)
    {
        image->image = VK_NULL_HANDLE;
        return;
    }

    if(image->image != VK_NULL_HANDLE)
    {
        alloc->destroy_image(alloc->user_data, image->image, image->image_allocation);
        image->image            = VK_NULL_HANDLE;
        image->image_allocation = NULL;
    }
}

static PImageViewType derive_view_type(PImage* image, uint32_t layer_count)
{
    if(image->vk_image_type == VK_IMAGE_TYPE_3D)
    {
        return P_IMAGE_VIEW_TYPE_3D;
    }

    PBool cube = (image->vk_create_flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0;
    if(layer_count == 1)
    {
        return P_IMAGE_VIEW_TYPE_2D;
    }

    if(cube && layer_count == 6)
    {
        return P_IMAGE_VIEW_TYPE_CUBE;
    }

    if(cube && layer_count > 6 && (layer_count % 6) == 0)
    {
        return P_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    }

    return P_IMAGE_VIEW_TYPE_2D_ARRAY;
}

static VkImageAspectFlags aspect_to_vk(PImageAspect aspect, PImage* image)
{
    switch(aspect)
    {
        case P_IMAGE_ASPECT_INHERIT:
            return image->aspect;
        case P_IMAGE_ASPECT_COLOR:
            return VK_IMAGE_ASPECT_COLOR_BIT;
        case P_IMAGE_ASPECT_DEPTH:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case P_IMAGE_ASPECT_STENCIL:
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        case P_IMAGE_ASPECT_DEPTH_STENCIL:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }

    return image->aspect;
}

static VkImageViewType view_type_to_vk(PImageViewType type)
{
    switch(type)
    {
        case P_IMAGE_VIEW_TYPE_2D:
            return VK_IMAGE_VIEW_TYPE_2D;
        case P_IMAGE_VIEW_TYPE_2D_ARRAY:
            return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case P_IMAGE_VIEW_TYPE_CUBE:
            return VK_IMAGE_VIEW_TYPE_CUBE;
        case P_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
        case P_IMAGE_VIEW_TYPE_3D:
            return VK_IMAGE_VIEW_TYPE_3D;
        default:
            return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static const char* resolve_view_name(const PImageViewDesc* view_desc, const PImage* image, char* buffer, size_t buffer_size)
{
    if(view_desc->name != NULL)
    {
        return view_desc->name;
    }
    if(image->name == NULL)
    {
        return NULL;
    }

    char mip_part[32]   = {0};
    char layer_part[32] = {0};

    if(view_desc->base_mip != 0 || view_desc->mip_count != image->mip_levels)
    {
        if(view_desc->mip_count == 1)
        {
            snprintf(mip_part, sizeof(mip_part), "_mip%u", view_desc->base_mip);
        }
        else
        {
            snprintf(mip_part, sizeof(mip_part), "_mip%u-%u", view_desc->base_mip, view_desc->base_mip + view_desc->mip_count - 1);
        }
    }

    if(view_desc->base_layer != 0 || view_desc->layer_count != image->array_layers)
    {
        if(view_desc->layer_count == 1)
        {
            snprintf(layer_part, sizeof(layer_part), "_layer%u", view_desc->base_layer);
        }
        else
        {
            snprintf(layer_part, sizeof(layer_part), "_layer%u-%u", view_desc->base_layer, view_desc->base_layer + view_desc->layer_count - 1);
        }
    }

    snprintf(buffer, buffer_size, "%s:view%s%s", image->name, mip_part, layer_part);
    return buffer;
}

static PBool command_buffer_has_graphics(Pigment* pigment, PCommandBuffer* cmd)
{
    if(cmd->source_pool == NULL)
    {
        return P_FALSE;
    }

    PDevice* device = pigment->device;
    for(uint32_t i = 0; i < device->queue_count; i++)
    {
        PDeviceQueue* queue = &device->queues[i];
        if(queue->family_index == cmd->source_pool->queue_family_index && (queue->flags & P_QUEUE_GRAPHICS_BIT) != 0)
        {
            return P_TRUE;
        }
    }

    return P_FALSE;
}
