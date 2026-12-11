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

#include "internal.h"

#include "commands.h"
#include "device.h"

typedef struct LegacyPass {
    VkRenderPass render_pass;
    VkFramebuffer framebuffer;
    PResourceTracker tracker;
    PResourceTracker** images;
    uint32_t image_count;
} LegacyPass;

static void destroy_legacy_pass(Pigment* pigment, void* resource)
{
    LegacyPass* pass = resource;
    VkDevice device  = pigment->device->logical_device;
    if(pass->framebuffer != VK_NULL_HANDLE)
    {
        vkDestroyFramebuffer(device, pass->framebuffer, &pigment->vk_alloc);
    }

    vkDestroyRenderPass(device, pass->render_pass, &pigment->vk_alloc);
    for(uint32_t i = 0; i < pass->image_count; i++)
    {
        resource_tracker_release(pigment, pass->images[i]);
    }

    pigment_resource_tracker_destroy(pigment, &pass->tracker);
    P_FREE(pigment, pass->images);
    P_FREE(pigment, pass);
}

static VkAttachmentDescription attachment_description(VkFormat format, VkSampleCountFlagBits samples, VkImageLayout layout, const VkRenderingAttachmentInfo* info)
{
    return (VkAttachmentDescription) {
        .format         = format,
        .samples        = samples,
        .loadOp         = info != NULL ? info->loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp        = info != NULL ? info->storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout  = layout,
        .finalLayout    = layout,
    };
}

static PResult create_legacy_pass(Pigment* pigment, uint32_t color_count, const VkFormat* formats, VkFormat depth_stencil_format, VkSampleCountFlagBits samples, uint32_t view_mask, const VkRenderingInfo* rendering, VkRenderPass* out)
{
    uint32_t max_attachments = color_count * 2 + 1;

    P_STACK_OR_HEAP(VkAttachmentDescription, attachments, max_attachments);
    P_STACK_OR_HEAP(VkAttachmentReference, colors, color_count);
    P_STACK_OR_HEAP(VkAttachmentReference, resolves, color_count);

    PResult status = PIGMENT_ERROR_OUT_OF_MEMORY;

    if(attachments == NULL || colors == NULL || resolves == NULL)
    {
        goto FREE;
    }

    VkImageLayout color_layout         = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkImageLayout depth_stencil_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    uint32_t count = 0;
    for(uint32_t i = 0; i < color_count; i++)
    {
        const VkRenderingAttachmentInfo* info = rendering != NULL ? &rendering->pColorAttachments[i] : NULL;

        colors[i]   = (VkAttachmentReference) {VK_ATTACHMENT_UNUSED, color_layout};
        resolves[i] = (VkAttachmentReference) {VK_ATTACHMENT_UNUSED, color_layout};

        if(formats[i] == VK_FORMAT_UNDEFINED)
        {
            continue;
        }

        colors[i].attachment = count;
        attachments[count++] = attachment_description(formats[i], samples, color_layout, info);

        if(info != NULL && info->resolveMode != VK_RESOLVE_MODE_NONE)
        {
            resolves[i].attachment       = count;
            attachments[count]           = attachment_description(formats[i], VK_SAMPLE_COUNT_1_BIT, color_layout, NULL);
            attachments[count++].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
    }

    VkAttachmentReference depth_stencil = {VK_ATTACHMENT_UNUSED, depth_stencil_layout};
    if(depth_stencil_format != VK_FORMAT_UNDEFINED)
    {
        const VkRenderingAttachmentInfo* depth   = rendering != NULL ? rendering->pDepthAttachment : NULL;
        const VkRenderingAttachmentInfo* stencil = rendering != NULL ? rendering->pStencilAttachment : NULL;
        depth_stencil.attachment                 = count;

        attachments[count] = attachment_description(depth_stencil_format, samples, depth_stencil_layout, depth);
        if(stencil != NULL)
        {
            attachments[count].stencilLoadOp  = stencil->loadOp;
            attachments[count].stencilStoreOp = stencil->storeOp;
        }
        count++;
    }

    // One subpass keeps compatibility independent of its color resolve references.
    VkSubpassDescription subpass = {
        .pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount    = color_count,
        .pColorAttachments       = colors,
        .pResolveAttachments     = rendering != NULL ? resolves : NULL,
        .pDepthStencilAttachment = depth_stencil_format != VK_FORMAT_UNDEFINED ? &depth_stencil : NULL,
    };

    VkRenderPassMultiviewCreateInfo multiview = {
        .sType        = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO,
        .subpassCount = 1,
        .pViewMasks   = &view_mask,
    };

    VkRenderPassCreateInfo info = {
        .sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .pNext           = view_mask != 0 ? &multiview : NULL,
        .attachmentCount = count,
        .pAttachments    = attachments,
        .subpassCount    = 1,
        .pSubpasses      = &subpass,
    };

    VkResult result = vkCreateRenderPass(pigment->device->logical_device, &info, &pigment->vk_alloc, out);
    status          = device_result(pigment, result);

    if(status != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create a Vulkan render pass (result: %d).", result);
    }

FREE:
    P_STACK_OR_HEAP_FREE(pigment, attachments);
    P_STACK_OR_HEAP_FREE(pigment, colors);
    P_STACK_OR_HEAP_FREE(pigment, resolves);
    return status;
}

PResult create_compatible_render_pass(Pigment* pigment, uint32_t color_count, const VkFormat* formats, VkFormat depth_stencil_format, VkSampleCountFlagBits samples, uint32_t view_mask, VkRenderPass* out)
{
    return create_legacy_pass(pigment, color_count, formats, depth_stencil_format, samples, view_mask, NULL, out);
}

static void add_framebuffer_attachment(LegacyPass* pass, PImage* image, VkImageView view, VkClearValue clear, VkImageView* views, VkClearValue* clears)
{
    uint32_t index      = pass->image_count++;
    pass->images[index] = image->tracker;

    resource_tracker_retain(image->tracker);

    views[index]  = view;
    clears[index] = clear;
}

PBool begin_legacy_render_pass(Pigment* pigment, PCommandBuffer* cmd, const VkRenderingInfo* rendering, const PAttachmentRef* colors, const PAttachmentRef* depth_stencil)
{
    uint32_t color_count          = rendering->colorAttachmentCount;
    uint32_t max_attachments      = color_count * 2 + 1;
    VkSampleCountFlagBits samples = color_count > 0 ? colors[0].image->vk_samples : depth_stencil->image->vk_samples;

    P_STACK_OR_HEAP(VkFormat, formats, color_count);
    P_STACK_OR_HEAP(VkImageView, views, max_attachments);
    P_STACK_OR_HEAP(VkClearValue, clears, max_attachments);

    PBool success    = P_FALSE;
    LegacyPass* pass = P_NEW_FOR_OBJECT(pigment, pass);

    if(pass == NULL || formats == NULL || views == NULL || clears == NULL)
    {
        goto FREE;
    }

    for(uint32_t i = 0; i < color_count; i++)
    {
        if(colors[i].image->vk_samples != samples)
        {
            PLOG_ERROR(pigment, "Render pass attachments must have the same sample count.");
            goto FREE;
        }

        const VkRenderingAttachmentInfo* attachment = &rendering->pColorAttachments[i];
        if(attachment->resolveMode != VK_RESOLVE_MODE_NONE && attachment->resolveMode != VK_RESOLVE_MODE_AVERAGE_BIT)
        {
            PLOG_ERROR(pigment, "Classic render passes require the default color resolve mode.");
            goto FREE;
        }

        formats[i] = colors[i].image->vk_format;
    }

    if(depth_stencil != NULL && depth_stencil->image->vk_samples != samples)
    {
        PLOG_ERROR(pigment, "Render pass attachments must have the same sample count.");
        goto FREE;
    }

    if(depth_stencil != NULL && depth_stencil->resolve_image != NULL)
    {
        PLOG_ERROR(pigment, "Depth and stencil resolves require dynamic rendering.");
        goto FREE;
    }

    VkFormat depth_stencil_format = depth_stencil != NULL ? depth_stencil->image->vk_format : VK_FORMAT_UNDEFINED;
    if(create_legacy_pass(pigment, color_count, formats, depth_stencil_format, samples, rendering->viewMask, rendering, &pass->render_pass) != PIGMENT_SUCCESS)
    {
        goto FREE;
    }

    pass->images = P_NEW_ARRAY_FOR_OBJECT(pigment, pass->images, max_attachments);
    if(pass->images == NULL || pigment_resource_tracker_init(pigment, &pass->tracker) != PIGMENT_SUCCESS)
    {
        goto FREE;
    }

    for(uint32_t i = 0; i < color_count; i++)
    {
        const VkRenderingAttachmentInfo* info = &rendering->pColorAttachments[i];
        add_framebuffer_attachment(pass, colors[i].image, info->imageView, info->clearValue, views, clears);
        if(info->resolveMode != VK_RESOLVE_MODE_NONE)
        {
            add_framebuffer_attachment(pass, colors[i].resolve_image, info->resolveImageView, (VkClearValue) {0}, views, clears);
        }
    }
    if(depth_stencil != NULL)
    {
        const VkRenderingAttachmentInfo* info = rendering->pDepthAttachment != NULL ? rendering->pDepthAttachment : rendering->pStencilAttachment;
        add_framebuffer_attachment(pass, depth_stencil->image, info->imageView, info->clearValue, views, clears);
    }

    VkFramebufferCreateInfo framebuffer = {
        .sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass      = pass->render_pass,
        .attachmentCount = pass->image_count,
        .pAttachments    = views,
        .width           = rendering->renderArea.extent.width,
        .height          = rendering->renderArea.extent.height,
        .layers          = rendering->viewMask != 0 ? 1 : rendering->layerCount,
    };

    VkResult result = vkCreateFramebuffer(pigment->device->logical_device, &framebuffer, &pigment->vk_alloc, &pass->framebuffer);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create a Vulkan framebuffer (result: %d).", result);
        goto FREE;
    }

    pigment_cmd_use(pigment, cmd, &pass->tracker);
    if(cmd->recording_failed)
    {
        goto FREE;
    }

    VkRenderPassBeginInfo begin = {
        .sType           = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass      = pass->render_pass,
        .framebuffer     = pass->framebuffer,
        .renderArea      = rendering->renderArea,
        .clearValueCount = pass->image_count,
        .pClearValues    = clears,
    };

    vkCmdBeginRenderPass(cmd->buffer, &begin, VK_SUBPASS_CONTENTS_INLINE);
    cmd->render_pass_state = P_RENDER_PASS_CLASSIC;

    pigment_defer_destroy_tracked(pigment, destroy_legacy_pass, pass, &pass->tracker);
    pass    = NULL;
    success = P_TRUE;

FREE:
    if(pass != NULL)
    {
        destroy_legacy_pass(pigment, pass);
    }

    P_STACK_OR_HEAP_FREE(pigment, formats);
    P_STACK_OR_HEAP_FREE(pigment, views);
    P_STACK_OR_HEAP_FREE(pigment, clears);

    return success;
}

PResult prepare_legacy_inheritance(Pigment* pigment, const VkCommandBufferInheritanceRenderingInfo* rendering, VkCommandBufferInheritanceInfo* inheritance, PResourceTracker** tracker)
{
    LegacyPass* pass = P_NEW_FOR_OBJECT(pigment, pass);
    if(pass == NULL)
    {
        return PIGMENT_ERROR_OUT_OF_MEMORY;
    }

    VkFormat depth_stencil_format = rendering->depthAttachmentFormat != VK_FORMAT_UNDEFINED ? rendering->depthAttachmentFormat : rendering->stencilAttachmentFormat;

    PResult status = create_compatible_render_pass(pigment, rendering->colorAttachmentCount, rendering->pColorAttachmentFormats, depth_stencil_format, rendering->rasterizationSamples, rendering->viewMask, &pass->render_pass);
    if(status != PIGMENT_SUCCESS)
    {
        destroy_legacy_pass(pigment, pass);
        return status;
    }

    status = pigment_resource_tracker_init(pigment, &pass->tracker);
    if(status != PIGMENT_SUCCESS)
    {
        destroy_legacy_pass(pigment, pass);
        return status;
    }

    resource_tracker_retain(&pass->tracker);
    *tracker                = &pass->tracker;
    inheritance->pNext      = NULL;
    inheritance->renderPass = pass->render_pass;
    pigment_defer_destroy_tracked(pigment, destroy_legacy_pass, pass, &pass->tracker);

    return PIGMENT_SUCCESS;
}
