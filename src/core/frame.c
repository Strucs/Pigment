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

#include "frame.h"

#include "cmd_sync.h"
#include "commands.h"
#include "image.h"
#include "surface.h"
#include "synchronization.h"

#include "internal.h"

#include <math.h>

static PBool validate_classic_draw(Pigment* pigment, PCommandBuffer* cmd)
{
    if(cmd->recording_failed)
    {
        return P_FALSE;
    }
    if(cmd->graphics_pipeline_type != P_PIPELINE_TYPE_VERTEX)
    {
        PLOG_ERROR(pigment, "Classic draw requires a bound VERTEX graphics pipeline.");
        return P_FALSE;
    }
    return P_TRUE;
}

static PBool validate_mesh_draw(Pigment* pigment, PCommandBuffer* cmd)
{
    if(cmd->recording_failed)
    {
        return P_FALSE;
    }

    if(!pigment->device->features[P_FEATURE_MESH_SHADER])
    {
        PLOG_ERROR(pigment, "Mesh draw requires P_FEATURE_MESH_SHADER.");
        return P_FALSE;
    }

    if(cmd->graphics_pipeline_type != P_PIPELINE_TYPE_MESH)
    {
        PLOG_ERROR(pigment, "Mesh draw requires a bound MESH graphics pipeline.");
        return P_FALSE;
    }

    return P_TRUE;
}

static PBool validate_indirect_buffer(Pigment* pigment, const PBuffer* buffer, uint64_t offset, uint32_t draw_count, uint32_t stride, uint64_t command_size)
{
    if(offset % 4 != 0)
    {
        PLOG_ERROR(pigment, "Indirect offset must be a multiple of 4.");
        return P_FALSE;
    }

    if(draw_count == 0)
    {
        return P_TRUE;
    }

    uint64_t last_offset = (uint64_t) (draw_count - 1) * stride;
    if(offset > buffer->size || command_size > buffer->size - offset || last_offset > buffer->size - offset - command_size)
    {
        PLOG_ERROR(pigment, "Indirect commands exceed the indirect buffer size.");
        return P_FALSE;
    }

    return P_TRUE;
}

static PBool validate_indirect_draw(Pigment* pigment, const PBuffer* buffer, uint64_t offset, uint32_t draw_count, uint32_t stride, uint64_t command_size)
{
    if(draw_count > 1 && !pigment->device->features[P_FEATURE_MULTI_DRAW_INDIRECT])
    {
        PLOG_ERROR(pigment, "Multiple indirect draws require P_FEATURE_MULTI_DRAW_INDIRECT.");
        return P_FALSE;
    }

    if(draw_count > pigment->device->max_draw_indirect_count)
    {
        PLOG_ERROR(pigment, "Indirect draw count exceeds max_draw_indirect_count.");
        return P_FALSE;
    }

    if(draw_count > 1 && (stride % 4 != 0 || stride < command_size))
    {
        PLOG_ERROR(pigment, "Indirect stride must be a multiple of 4 and at least the indirect command size.");
        return P_FALSE;
    }

    return validate_indirect_buffer(pigment, buffer, offset, draw_count, stride, command_size);
}

static PBool validate_indirect_count_draw(Pigment* pigment, const PBuffer* buffer, uint64_t offset, const PBuffer* count_buffer, uint64_t count_offset, uint32_t max_draw_count, uint32_t stride, uint64_t command_size)
{
    if(!pigment->device->features[P_FEATURE_DRAW_INDIRECT_COUNT])
    {
        PLOG_ERROR(pigment, "Indirect count draw requires P_FEATURE_DRAW_INDIRECT_COUNT.");
        return P_FALSE;
    }

    if(stride % 4 != 0 || stride < command_size)
    {
        PLOG_ERROR(pigment, "Indirect stride must be a multiple of 4 and at least the indirect command size.");
        return P_FALSE;
    }

    if(!validate_indirect_buffer(pigment, buffer, offset, max_draw_count, stride, command_size))
    {
        return P_FALSE;
    }

    if(count_offset % 4 != 0 || count_offset > count_buffer->size || sizeof(uint32_t) > count_buffer->size - count_offset)
    {
        PLOG_ERROR(pigment, "Indirect count offset must be a multiple of 4 with room for a uint32_t in the count buffer.");
        return P_FALSE;
    }

    return P_TRUE;
}

PResult pigment_wait_frame_ready(Pigment* pigment, PWindowRenderer* renderer, uint32_t slot)
{
    if(pigment == NULL || renderer == NULL)
    {
        return PIGMENT_SUCCESS;
    }

    if(slot >= pigment->config.max_frames_in_flight)
    {
        return PIGMENT_ERROR;
    }

    return pigment_resource_tracker_wait(pigment, &renderer->per_slot_trackers[slot]);
}

PResult pigment_begin_frame_context(Pigment* pigment, PWindowRenderer* renderer, uint32_t slot, uint64_t timeout_ns, PFrame** out_frame)
{
    if(out_frame != NULL)
    {
        *out_frame = NULL;
    }

    if(pigment == NULL || renderer == NULL || out_frame == NULL || slot >= pigment->config.max_frames_in_flight)
    {
        return PIGMENT_ERROR;
    }

    if(pigment_device_lost(pigment))
    {
        return PIGMENT_ERROR_DEVICE_LOST;
    }

    if(renderer->frames[slot].active)
    {
        return PIGMENT_NOT_READY;
    }

    if(renderer->surface_lost)
    {
        return PIGMENT_ERROR_SURFACE_LOST;
    }

    if(renderer->needs_recreate)
    {
        return PIGMENT_RECREATE_REQUIRED;
    }

    if(timeout_ns == UINT64_MAX)
    {
        uint32_t acquired = 0;
        for(uint32_t i = 0; i < pigment->config.max_frames_in_flight; i++)
        {
            acquired += renderer->frames[i].active && renderer->frames[i].swapchain == renderer->swapchain;
        }

        if(acquired > renderer->swapchain->image_count - renderer->swapchain->min_image_count)
        {
            return PIGMENT_NOT_READY;
        }
    }

    PDevice* device      = pigment->device;
    uint32_t image_index = 0;

    PSync* sync         = renderer->swapchain->sync;
    PResult acquisition = wait_acquisition(pigment, sync, slot, timeout_ns);
    if(acquisition != PIGMENT_SUCCESS)
    {
        return acquisition;
    }

    VkFence acquire_fence = sync->acquisitions[slot].fence;
    VkResult result       = vkResetFences(device->logical_device, 1, &acquire_fence);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to reset acquisition fence (result: %d).", result);
        return device_result(pigment, result);
    }

    result = vkAcquireNextImageKHR(device->logical_device, renderer->swapchain->swapchain, timeout_ns, sync->acquisitions[slot].semaphore, acquire_fence, &image_index);

    if(result == VK_NOT_READY)
    {
        return PIGMENT_NOT_READY;
    }

    if(result == VK_TIMEOUT)
    {
        return PIGMENT_TIMEOUT;
    }

    if(result == VK_ERROR_SURFACE_LOST_KHR)
    {
        renderer->swapchain->out_of_date = P_TRUE;
        renderer->needs_recreate         = P_TRUE;
        renderer->surface_lost           = P_TRUE;

        return PIGMENT_ERROR_SURFACE_LOST;
    }

    if(result == VK_ERROR_OUT_OF_DATE_KHR)
    {
        renderer->swapchain->out_of_date = P_TRUE;
        renderer->needs_recreate         = P_TRUE;
        return PIGMENT_RECREATE_REQUIRED;
    }

    if(result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
    {
        PLOG_ERROR(pigment, "Failed to acquire swapchain image (result: %d).", result);
        return device_result(pigment, result);
    }

    sync->acquisitions[slot].pending = P_TRUE;

    renderer->frames[slot] = (PFrame) {
        .renderer    = renderer,
        .swapchain   = renderer->swapchain,
        .sync        = renderer->swapchain->sync,
        .slot        = slot,
        .image_index = image_index,
        .transparent = renderer->desc.transparent,
        .active      = P_TRUE,
    };

    resource_tracker_retain(&renderer->swapchain->tracker);
    *out_frame = &renderer->frames[slot];
    return result == VK_SUBOPTIMAL_KHR ? PIGMENT_SUBOPTIMAL : PIGMENT_SUCCESS;
}

uint32_t pigment_frame_slot(const PFrame* frame)
{
    return frame != NULL && frame->active ? frame->slot : UINT32_MAX;
}

PDeviceQueue* pigment_frame_present_queue(const PFrame* frame)
{
    return frame != NULL && frame->active ? frame->swapchain->present_queue : NULL;
}

PImage* pigment_frame_image(const PFrame* frame)
{
    if(frame == NULL || !frame->active || frame->swapchain->image_wrappers == NULL)
    {
        return NULL;
    }
    return frame->swapchain->image_wrappers[frame->image_index];
}

uint32_t pigment_max_frames_in_flight(Pigment* pigment)
{
    return (pigment != NULL) ? pigment->config.max_frames_in_flight : 0;
}

void pigment_cmd_begin_swapchain_pass(Pigment* pigment, PCommandBuffer* cmd, const PFrame* frame, const PSwapchainPassDesc* desc)
{
    if(pigment == NULL || cmd == NULL || frame == NULL || !frame->active || frame->present_ready)
    {
        return;
    }

    if(cmd->source_pool == NULL || !frame_supports_queue_family(frame, cmd->source_pool->queue_family_index, P_QUEUE_GRAPHICS_BIT))
    {
        PLOG_ERROR(pigment, "Swapchain pass requires a graphics family shared by the renderer.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    uint32_t image_index  = frame->image_index;
    PSwapchain* swapchain = frame->swapchain;
    PBool transparent     = frame->transparent;
    PBool multisample     = (swapchain->color_multisample != NULL);
    PBool use_depth       = !(desc != NULL && desc->no_depth);

    pigment_cmd_use_image(pigment, cmd, swapchain->image_wrappers[image_index]);

    VkImageMemoryBarrier color_barrier = {
        .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask       = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout           = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image               = swapchain->images[image_index],
        .subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };

    // Match the acquisition semaphore's default wait stage.
    vkCmdPipelineBarrier(cmd->buffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &color_barrier);

    if(multisample)
    {
        PImageBarrier color_multisample_barrier = {
            .image       = swapchain->color_multisample[frame->slot],
            .old_layout  = P_IMAGE_LAYOUT_UNDEFINED,
            .new_layout  = P_IMAGE_LAYOUT_COLOR_ATTACHMENT,
            .src         = {                       P_PIPELINE_STAGE_NONE,                       P_MEMORY_ACCESS_NONE},
            .dst         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
            .mip_count   = 1,
            .layer_count = 1,
        };
        pigment_cmd_image_barriers(pigment, cmd, &color_multisample_barrier, 1);
    }

    if(use_depth)
    {
        PImageBarrier depth_barrier = {
            .image       = swapchain->depth[frame->slot],
            .old_layout  = P_IMAGE_LAYOUT_UNDEFINED,
            .new_layout  = P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT,
            .src         = { P_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,                                                     P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT},
            .dst         = {P_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT},
            .mip_count   = 1,
            .layer_count = 1,
        };

        pigment_cmd_image_barriers(pigment, cmd, &depth_barrier, 1);
    }

    float default_alpha = transparent ? 0.0f : 1.0f;

    VkClearColorValue clear_color_value = {
        {
         desc ? desc->clear_color[0] : 0.0f,
         desc ? desc->clear_color[1] : 0.0f,
         desc ? desc->clear_color[2] : 0.0f,
         desc ? desc->clear_color[3] : default_alpha,
         },
    };

    PImageView* swapchain_view = image_get_or_create_view(pigment, swapchain->image_wrappers[image_index], &(PImageViewDesc) {0});
    if(swapchain_view == NULL)
    {
        PLOG_ERROR(pigment, "Failed to get swapchain image view.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    VkImageView color_view = swapchain_view->view;

    if(multisample)
    {
        PImageView* msaa_view = image_get_or_create_view(pigment, swapchain->color_multisample[frame->slot], &(PImageViewDesc) {0});
        if(msaa_view == NULL)
        {
            PLOG_ERROR(pigment, "Failed to get multisample color view.");
            cmd->recording_failed = P_TRUE;
            return;
        }
        color_view = msaa_view->view;
    }

    VkRenderingAttachmentInfo color_attachment = {
        .sType              = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
        .imageView          = color_view,
        .imageLayout        = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp             = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp            = multisample ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
        .clearValue         = {.color = clear_color_value},
        .resolveMode        = multisample ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE,
        .resolveImageView   = multisample ? swapchain_view->view : VK_NULL_HANDLE,
        .resolveImageLayout = multisample ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
    };

    VkRenderingAttachmentInfo depth_attachment   = {0};
    VkRenderingAttachmentInfo stencil_attachment = {0};
    PBool has_stencil                            = VK_FALSE;

    if(use_depth)
    {
        PImageView* depth_view = image_get_or_create_view(pigment, swapchain->depth[frame->slot], &(PImageViewDesc) {0});
        if(depth_view == NULL)
        {
            PLOG_ERROR(pigment, "Failed to get depth view.");
            cmd->recording_failed = P_TRUE;
            return;
        }

        VkClearDepthStencilValue clear_depth_stencil_value = {pigment->config.depth_clear_value, 0};

        depth_attachment = (VkRenderingAttachmentInfo) {
            .sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
            .imageView   = depth_view->view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .loadOp      = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp     = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .clearValue  = {.depthStencil = clear_depth_stencil_value},
        };

        has_stencil        = (swapchain->depth[frame->slot]->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        stencil_attachment = depth_attachment;
    }

    VkRenderingInfoKHR rendering_info = {
        .sType                = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR,
        .renderArea           = {{0, 0}, swapchain->extent},
        .layerCount           = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments    = &color_attachment,
        .pDepthAttachment     = use_depth ? &depth_attachment : NULL,
        .pStencilAttachment   = (use_depth && has_stencil) ? &stencil_attachment : NULL,
    };

    if(pigment->device->features[P_FEATURE_DYNAMIC_RENDERING])
    {
        vkCmdBeginRendering(cmd->buffer, &rendering_info);
        cmd->render_pass_state = P_RENDER_PASS_DYNAMIC;
    }
    else
    {
        PAttachmentRef color_ref = {
            .image         = multisample ? swapchain->color_multisample[frame->slot] : swapchain->image_wrappers[image_index],
            .resolve_image = multisample ? swapchain->image_wrappers[image_index] : NULL,
        };
        PAttachmentRef depth_stencil_ref = {.image = use_depth ? swapchain->depth[frame->slot] : NULL};
        if(!begin_legacy_render_pass(pigment, cmd, &rendering_info, &color_ref, use_depth ? &depth_stencil_ref : NULL))
        {
            cmd->recording_failed = P_TRUE;
            return;
        }
    }

    VkViewport viewport = {
        .x        = 0.0f,
        .y        = 0.0f,
        .width    = (float) swapchain->extent.width,
        .height   = (float) swapchain->extent.height,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    VkRect2D scissor = {
        {0, 0},
        swapchain->extent,
    };

    if(pigment->device->capabilities.extended_dynamic_state)
    {
        vkCmdSetViewportWithCount(cmd->buffer, 1, &viewport);
        vkCmdSetScissorWithCount(cmd->buffer, 1, &scissor);
    }
    else
    {
        vkCmdSetViewport(cmd->buffer, 0, 1, &viewport);
        vkCmdSetScissor(cmd->buffer, 0, 1, &scissor);
    }
}

static void end_active_render_pass(PCommandBuffer* cmd)
{
    if(cmd->render_pass_state == P_RENDER_PASS_CLASSIC)
    {
        vkCmdEndRenderPass(cmd->buffer);
    }
    else
    {
        vkCmdEndRendering(cmd->buffer);
    }
    cmd->render_pass_state = P_RENDER_PASS_NONE;
}

void pigment_cmd_end_swapchain_pass(PCommandBuffer* command_buffer, const PFrame* frame)
{
    if(command_buffer == NULL || command_buffer->render_pass_state == P_RENDER_PASS_NONE || frame == NULL || !frame->active || frame->present_ready)
    {
        return;
    }

    if(command_buffer->source_pool == NULL || !frame_supports_queue_family(frame, command_buffer->source_pool->queue_family_index, P_QUEUE_GRAPHICS_BIT))
    {
        command_buffer->recording_failed = P_TRUE;
        return;
    }

    uint32_t image_index = frame->image_index;
    VkCommandBuffer cmd  = command_buffer->buffer;

    end_active_render_pass(command_buffer);
    if(command_buffer->recording_failed)
    {
        return;
    }

    VkImageMemoryBarrier barrier_to_present = {
        .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask       = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .oldLayout           = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout           = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image               = frame->swapchain->images[image_index],
        .subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &barrier_to_present);
}

void pigment_begin_render_pass(Pigment* pigment, PCommandBuffer* cmd, const PRenderPassDesc* desc)
{
    if(pigment == NULL || cmd == NULL || desc == NULL)
    {
        return;
    }
    if(!validate_multiview(pigment, desc->view_mask))
    {
        cmd->recording_failed = P_TRUE;
        return;
    }
    PBool has_depth_stencil_attachment = (desc->depth_attachment.image != NULL);
    PBool has_depth                    = has_depth_stencil_attachment && (desc->depth_attachment.image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
    PBool has_stencil                  = has_depth_stencil_attachment && (desc->depth_attachment.image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    if(desc->color_count == 0 && !has_depth_stencil_attachment)
    {
        return;
    }

    uint32_t width  = UINT32_MAX;
    uint32_t height = UINT32_MAX;
    for(uint32_t i = 0; i < desc->color_count; i++)
    {
        const PAttachmentRef* ref = &desc->color_attachments[i];

        uint32_t w = ref->image->width >> ref->mip_level;
        uint32_t h = ref->image->height >> ref->mip_level;
        if(w < width)
        {
            width = w;
        }
        if(h < height)
        {
            height = h;
        }
    }

    if(has_depth_stencil_attachment)
    {
        const PAttachmentRef* ref = &desc->depth_attachment;

        uint32_t w = ref->image->width >> ref->mip_level;
        uint32_t h = ref->image->height >> ref->mip_level;
        if(w < width)
        {
            width = w;
        }
        if(h < height)
        {
            height = h;
        }
    }

    if(width == 0 || width == UINT32_MAX)
    {
        width = 1;
    }

    if(height == 0 || height == UINT32_MAX)
    {
        height = 1;
    }

    uint32_t resolve_count = 0;
    for(uint32_t i = 0; i < desc->color_count; i++)
    {
        if(desc->color_attachments[i].resolve_image != NULL)
        {
            resolve_count++;
        }
    }
    PBool has_depth_resolve = has_depth_stencil_attachment && (desc->depth_attachment.resolve_image != NULL);

    uint32_t max_barrier_count = desc->color_count + resolve_count + (has_depth_stencil_attachment ? 1 : 0) + (has_depth_resolve ? 1 : 0);
    P_STACK_OR_HEAP(PImageBarrier, barriers, max_barrier_count);
    P_STACK_OR_HEAP(VkRenderingAttachmentInfo, color, desc->color_count);

    if(barriers == NULL || (desc->color_count > 0 && color == NULL))
    {
        goto FREE;
    }

    uint32_t barrier_count = 0;

    VkClearColorValue clear_color = {
        {desc->clear_color[0], desc->clear_color[1], desc->clear_color[2], desc->clear_color[3]}
    };

    for(uint32_t i = 0; i < desc->color_count; i++)
    {
        const PAttachmentRef* ref = &desc->color_attachments[i];
        PBool has_resolve         = (ref->resolve_image != NULL);

        PImage* img               = ref->image;
        PBool preserve_contents   = (ref->load_op == P_LOAD_OP_LOAD);
        barriers[barrier_count++] = (PImageBarrier) {
            .image       = img,
            .old_layout  = preserve_contents ? P_IMAGE_LAYOUT_COLOR_ATTACHMENT : P_IMAGE_LAYOUT_UNDEFINED,
            .new_layout  = P_IMAGE_LAYOUT_COLOR_ATTACHMENT,
            .src         = {preserve_contents ? P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : P_PIPELINE_STAGE_NONE,                                                                     preserve_contents ? P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : P_MEMORY_ACCESS_NONE},
            .dst         = {                                            P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, preserve_contents ? (P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | P_MEMORY_ACCESS_COLOR_ATTACHMENT_READ_BIT) : P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
            .base_mip    = ref->mip_level,
            .mip_count   = 1,
            .base_layer  = ref->base_layer,
            .layer_count = ref->layer_count,
        };

        PImageViewDesc view_desc = {
            .base_layer  = ref->base_layer,
            .layer_count = ref->layer_count,
            .base_mip    = ref->mip_level,
            .mip_count   = 1,
        };

        PImageView* view = image_get_or_create_view(pigment, img, &view_desc);
        if(view == NULL)
        {
            PLOG_ERROR(pigment, "Failed to get color view for attachment %u.", i);
            goto FREE;
        }

        VkImageView resolve_view_handle = VK_NULL_HANDLE;
        if(has_resolve)
        {
            barriers[barrier_count++] = (PImageBarrier) {
                .image       = ref->resolve_image,
                .old_layout  = P_IMAGE_LAYOUT_UNDEFINED,
                .new_layout  = P_IMAGE_LAYOUT_COLOR_ATTACHMENT,
                .src         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
                .dst         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
                .base_mip    = ref->resolve_mip_level,
                .mip_count   = 1,
                .base_layer  = ref->resolve_base_layer,
                .layer_count = ref->layer_count,
            };

            PImageViewDesc resolve_view_desc = {
                .base_layer  = ref->resolve_base_layer,
                .layer_count = ref->layer_count,
                .base_mip    = ref->resolve_mip_level,
                .mip_count   = 1,
            };
            PImageView* resolve_view = image_get_or_create_view(pigment, ref->resolve_image, &resolve_view_desc);
            if(resolve_view == NULL)
            {
                PLOG_ERROR(pigment, "Failed to get color resolve view for attachment %u.", i);
                goto FREE;
            }
            resolve_view_handle = resolve_view->view;
        }

        color[i] = (VkRenderingAttachmentInfo) {
            .sType              = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
            .imageView          = view->view,
            .imageLayout        = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp             = load_op_to_vk(ref->load_op),
            .storeOp            = store_op_to_vk(ref->store_op, has_resolve),
            .clearValue         = {.color = clear_color},
            .resolveMode        = has_resolve ? resolve_mode_to_vk(ref->resolve_mode, P_FALSE) : VK_RESOLVE_MODE_NONE,
            .resolveImageView   = resolve_view_handle,
            .resolveImageLayout = has_resolve ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
        };
    }

    VkRenderingAttachmentInfo depth   = {0};
    VkRenderingAttachmentInfo stencil = {0};
    if(has_depth_stencil_attachment)
    {
        const PAttachmentRef* ref       = &desc->depth_attachment;
        PImage* img                     = ref->image;
        PBool preserve_depth            = (ref->load_op == P_LOAD_OP_LOAD);
        PSyncFlags depth_stencil_access = {
            P_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
            P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        };

        if(has_depth_resolve)
        {
            depth_stencil_access.stages |= P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            depth_stencil_access.access |= P_MEMORY_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        }

        barriers[barrier_count++] = (PImageBarrier) {
            .image       = img,
            .old_layout  = preserve_depth ? P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT : P_IMAGE_LAYOUT_UNDEFINED,
            .new_layout  = P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT,
            .src         = {P_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT},
            .dst         = depth_stencil_access,
            .base_mip    = ref->mip_level,
            .mip_count   = 1,
            .base_layer  = ref->base_layer,
            .layer_count = ref->layer_count,
        };

        PImageViewDesc view_desc = {
            .base_layer  = ref->base_layer,
            .layer_count = ref->layer_count,
            .base_mip    = ref->mip_level,
            .mip_count   = 1,
        };
        PImageView* view = image_get_or_create_view(pigment, img, &view_desc);
        if(view == NULL)
        {
            PLOG_ERROR(pigment, "Failed to get depth view.");
            goto FREE;
        }

        VkImageView depth_resolve_view_handle = VK_NULL_HANDLE;
        if(has_depth_resolve)
        {
            // Fixed-function depth/stencil resolves use color attachment output.
            barriers[barrier_count++] = (PImageBarrier) {
                .image       = ref->resolve_image,
                .old_layout  = P_IMAGE_LAYOUT_UNDEFINED,
                .new_layout  = P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT,
                .src         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
                .dst         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
                .base_mip    = ref->resolve_mip_level,
                .mip_count   = 1,
                .base_layer  = ref->resolve_base_layer,
                .layer_count = ref->layer_count,
            };

            PImageViewDesc resolve_view_desc = {
                .base_layer  = ref->resolve_base_layer,
                .layer_count = ref->layer_count,
                .base_mip    = ref->resolve_mip_level,
                .mip_count   = 1,
            };
            PImageView* resolve_view = image_get_or_create_view(pigment, ref->resolve_image, &resolve_view_desc);
            if(resolve_view == NULL)
            {
                PLOG_ERROR(pigment, "Failed to get depth resolve view.");
                goto FREE;
            }
            depth_resolve_view_handle = resolve_view->view;
        }

        VkClearDepthStencilValue clear_depth_stencil_value = {desc->depth_clear_value, desc->stencil_clear_value};

        VkRenderingAttachmentInfo base_attachment = {
            .sType              = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
            .imageView          = view->view,
            .imageLayout        = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .clearValue         = {.depthStencil = clear_depth_stencil_value},
            .resolveMode        = has_depth_resolve ? resolve_mode_to_vk(ref->resolve_mode, P_TRUE) : VK_RESOLVE_MODE_NONE,
            .resolveImageView   = depth_resolve_view_handle,
            .resolveImageLayout = has_depth_resolve ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
        };

        if(has_depth)
        {
            depth         = base_attachment;
            depth.loadOp  = load_op_to_vk(ref->load_op);
            depth.storeOp = store_op_to_vk(ref->store_op, has_depth_resolve);
        }

        if(has_stencil)
        {
            stencil         = base_attachment;
            stencil.loadOp  = load_op_to_vk(ref->stencil_load_op);
            stencil.storeOp = store_op_to_vk(ref->stencil_store_op, has_depth_resolve);
        }
    }

    pigment_cmd_image_barriers(pigment, cmd, barriers, barrier_count);

    uint32_t layer_count = (desc->layer_count == 0) ? 1 : desc->layer_count;

    VkRenderingInfo rendering_info = {
        .sType                = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR,
        .renderArea           = {{0, 0}, {width, height}},
        .layerCount           = layer_count,
        .viewMask             = desc->view_mask,
        .colorAttachmentCount = desc->color_count,
        .pColorAttachments    = color,
        .pDepthAttachment     = has_depth ? &depth : NULL,
        .pStencilAttachment   = has_stencil ? &stencil : NULL,
    };

    if(pigment->device->features[P_FEATURE_DYNAMIC_RENDERING])
    {
        vkCmdBeginRendering(cmd->buffer, &rendering_info);
        cmd->render_pass_state = P_RENDER_PASS_DYNAMIC;
    }
    else if(!begin_legacy_render_pass(pigment, cmd, &rendering_info, desc->color_attachments, has_depth_stencil_attachment ? &desc->depth_attachment : NULL))
    {
        goto FREE;
    }

    VkViewport viewport = {
        .x        = 0.0f,
        .y        = 0.0f,
        .width    = (float) width,
        .height   = (float) height,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };

    VkRect2D scissor = {
        {    0,      0},
        {width, height}
    };

    if(pigment->device->capabilities.extended_dynamic_state)
    {
        vkCmdSetViewportWithCount(cmd->buffer, 1, &viewport);
        vkCmdSetScissorWithCount(cmd->buffer, 1, &scissor);
    }
    else
    {
        vkCmdSetViewport(cmd->buffer, 0, 1, &viewport);
        vkCmdSetScissor(cmd->buffer, 0, 1, &scissor);
    }

FREE:
    if(cmd->render_pass_state == P_RENDER_PASS_NONE)
    {
        cmd->recording_failed = P_TRUE;
    }
    P_STACK_OR_HEAP_FREE(pigment, barriers);
    P_STACK_OR_HEAP_FREE(pigment, color);
}

void pigment_end_render_pass(Pigment* pigment, PCommandBuffer* cmd, const PRenderPassDesc* desc)
{
    if(pigment == NULL || cmd == NULL || desc == NULL || cmd->render_pass_state == P_RENDER_PASS_NONE)
    {
        return;
    }

    end_active_render_pass(cmd);
    if(cmd->recording_failed)
    {
        return;
    }

    PBool has_depth_stencil_attachment = (desc->depth_attachment.image != NULL);
    uint32_t max_barriers              = desc->color_count * 2 + (has_depth_stencil_attachment ? 2 : 0);
    if(max_barriers == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(PImageBarrier, barriers, max_barriers);
    if(barriers == NULL)
    {
        return;
    }

    uint32_t barrier_count = 0;

    for(uint32_t i = 0; i < desc->color_count; i++)
    {
        const PAttachmentRef* ref = &desc->color_attachments[i];

        PImageLayout image_target = pick_end_pass_layout(ref->final_layout, ref->image, P_IMAGE_LAYOUT_COLOR_ATTACHMENT);
        if(image_target != P_IMAGE_LAYOUT_COLOR_ATTACHMENT)
        {
            PPipelineStage dst_stage = 0;
            PMemoryAccess dst_access = 0;
            layout_to_dst_sync(image_target, &dst_stage, &dst_access);

            barriers[barrier_count++] = (PImageBarrier) {
                .image       = ref->image,
                .old_layout  = P_IMAGE_LAYOUT_COLOR_ATTACHMENT,
                .new_layout  = image_target,
                .src         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
                .dst         = {                                   dst_stage,                                 dst_access},
                .base_mip    = ref->mip_level,
                .mip_count   = 1,
                .base_layer  = ref->base_layer,
                .layer_count = ref->layer_count,
            };
        }

        if(ref->resolve_image != NULL)
        {
            PImageLayout resolve_target = pick_end_pass_layout(ref->final_layout, ref->resolve_image, P_IMAGE_LAYOUT_COLOR_ATTACHMENT);
            if(resolve_target != P_IMAGE_LAYOUT_COLOR_ATTACHMENT)
            {
                PPipelineStage dst_stage = 0;
                PMemoryAccess dst_access = 0;
                layout_to_dst_sync(resolve_target, &dst_stage, &dst_access);

                barriers[barrier_count++] = (PImageBarrier) {
                    .image       = ref->resolve_image,
                    .old_layout  = P_IMAGE_LAYOUT_COLOR_ATTACHMENT,
                    .new_layout  = resolve_target,
                    .src         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
                    .dst         = {                                   dst_stage,                                 dst_access},
                    .base_mip    = ref->resolve_mip_level,
                    .mip_count   = 1,
                    .base_layer  = ref->resolve_base_layer,
                    .layer_count = ref->layer_count,
                };
            }
        }
    }

    if(has_depth_stencil_attachment)
    {
        const PAttachmentRef* ref = &desc->depth_attachment;

        PImageLayout image_target = pick_end_pass_layout(ref->final_layout, ref->image, P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT);
        if(image_target != P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT)
        {
            PSyncFlags depth_stencil_access = {
                P_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            };

            if(ref->resolve_image != NULL)
            {
                depth_stencil_access.stages |= P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                depth_stencil_access.access |= P_MEMORY_ACCESS_COLOR_ATTACHMENT_READ_BIT;
            }

            PPipelineStage dst_stage = 0;
            PMemoryAccess dst_access = 0;
            layout_to_dst_sync(image_target, &dst_stage, &dst_access);

            barriers[barrier_count++] = (PImageBarrier) {
                .image       = ref->image,
                .old_layout  = P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT,
                .new_layout  = image_target,
                .src         = depth_stencil_access,
                .dst         = {dst_stage, dst_access},
                .base_mip    = ref->mip_level,
                .mip_count   = 1,
                .base_layer  = ref->base_layer,
                .layer_count = ref->layer_count,
            };
        }

        if(ref->resolve_image != NULL)
        {
            PImageLayout resolve_target = pick_end_pass_layout(ref->final_layout, ref->resolve_image, P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT);
            if(resolve_target != P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT)
            {
                PPipelineStage dst_stage = 0;
                PMemoryAccess dst_access = 0;
                layout_to_dst_sync(resolve_target, &dst_stage, &dst_access);

                barriers[barrier_count++] = (PImageBarrier) {
                    .image       = ref->resolve_image,
                    .old_layout  = P_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT,
                    .new_layout  = resolve_target,
                    .src         = {P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
                    .dst         = {                                   dst_stage,                                 dst_access},
                    .base_mip    = ref->resolve_mip_level,
                    .mip_count   = 1,
                    .base_layer  = ref->resolve_base_layer,
                    .layer_count = ref->layer_count,
                };
            }
        }
    }

    pigment_cmd_image_barriers(pigment, cmd, barriers, barrier_count);

    P_STACK_OR_HEAP_FREE(pigment, barriers);
}

PResult pigment_present_frame(Pigment* pigment, PFrame* frame)
{
    if(pigment == NULL || frame == NULL || !frame->active || !frame->present_ready)
    {
        return PIGMENT_ERROR;
    }

    if(frame->swapchain->out_of_date || frame->swapchain->retired || pigment_device_lost(pigment))
    {
        // Recreation retires this image and its unconsumed present semaphore after GPU use.
        frame->active = P_FALSE;
        resource_tracker_release(pigment, &frame->swapchain->tracker);
        return pigment_device_lost(pigment) ? PIGMENT_ERROR_DEVICE_LOST : PIGMENT_RECREATE_REQUIRED;
    }

    uint32_t current_frame = frame->slot;
    uint32_t image_index   = frame->image_index;

    VkSemaphore present_wait[]  = {frame->sync->render_finished_semaphores[image_index]};
    VkSwapchainKHR swapchains[] = {frame->swapchain->swapchain};

    VkSwapchainPresentFenceInfoEXT present_fence_info = {0};
    void* present_pnext                               = NULL;
    if(frame->sync->presentations != NULL)
    {
        PPresentSync* presentation = &frame->sync->presentations[current_frame];
        VkResult result            = VK_SUCCESS;
        if(presentation->pending)
        {
            result = vkWaitForFences(pigment->device->logical_device, 1, &presentation->fence, VK_TRUE, UINT64_MAX);
            if(device_result(pigment, result) != PIGMENT_SUCCESS)
            {
                PLOG_ERROR(pigment, "Failed to wait for presentation (result: %d).", result);
                return device_result(pigment, result);
            }
            presentation->pending = P_FALSE;
        }

        result = vkResetFences(pigment->device->logical_device, 1, &presentation->fence);
        if(device_result(pigment, result) != PIGMENT_SUCCESS)
        {
            PLOG_ERROR(pigment, "Failed to reset presentation fence (result: %d).", result);
            return device_result(pigment, result);
        }
        present_fence_info.sType          = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT;
        present_fence_info.swapchainCount = 1;
        present_fence_info.pFences        = &presentation->fence;
        present_pnext                     = &present_fence_info;
    }

    VkPresentInfoKHR present_info = {
        .sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext              = present_pnext,
        .waitSemaphoreCount = sizeof(present_wait) / sizeof(present_wait[0]),
        .pWaitSemaphores    = present_wait,
        .swapchainCount     = sizeof(swapchains) / sizeof(swapchains[0]),
        .pSwapchains        = swapchains,
        .pImageIndices      = &image_index
    };

    VkResult result = vkQueuePresentKHR(frame->swapchain->present_queue->queue, &present_info);
    if(result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY)
    {
        // Nothing was queued. Keep the frame and its present semaphore for a retry.
        PLOG_ERROR(pigment, "Failed to queue presentation (result: %d).", result);
        return device_result(pigment, result);
    }

    if(frame->sync->presentations != NULL)
    {
        frame->sync->presentations[current_frame].pending = P_TRUE;
    }
    if(result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR)
    {
        frame->swapchain->out_of_date = P_TRUE;
    }

    if((result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR)
       && frame->swapchain == frame->renderer->swapchain)
    {
        frame->renderer->needs_recreate = P_TRUE;

        if(result == VK_ERROR_SURFACE_LOST_KHR)
        {
            frame->renderer->surface_lost = P_TRUE;
        }
    }

    if(result != VK_SUCCESS
       && result != VK_ERROR_OUT_OF_DATE_KHR
       && result != VK_SUBOPTIMAL_KHR
       && result != VK_ERROR_SURFACE_LOST_KHR)
    {
        PLOG_ERROR(pigment, "Failed to present swapchain image (result: %d).", result);
    }

    frame->active = P_FALSE;
    resource_tracker_release(pigment, &frame->swapchain->tracker);

    if(result == VK_ERROR_SURFACE_LOST_KHR)
    {
        return PIGMENT_ERROR_SURFACE_LOST;
    }

    if(result == VK_ERROR_OUT_OF_DATE_KHR)
    {
        return PIGMENT_RECREATE_REQUIRED;
    }

    if(result == VK_SUBOPTIMAL_KHR)
    {
        return PIGMENT_SUBOPTIMAL;
    }

    return device_result(pigment, result);
}

PResult pigment_cancel_frame(Pigment* pigment, PFrame* frame)
{
    if(pigment == NULL || frame == NULL)
    {
        return PIGMENT_ERROR;
    }
    if(!frame->active)
    {
        return PIGMENT_SUCCESS;
    }

    PResult result = wait_acquisition(pigment, frame->sync, frame->slot, UINT64_MAX);
    if(result != PIGMENT_SUCCESS && result != PIGMENT_ERROR_DEVICE_LOST)
    {
        return result;
    }

    // Its binary semaphores will be destroyed with this generation, without reuse.
    frame->swapchain->out_of_date = P_TRUE;
    if(frame->swapchain == frame->renderer->swapchain)
    {
        frame->renderer->needs_recreate = P_TRUE;
    }
    frame->active = P_FALSE;

    resource_tracker_release(pigment, &frame->swapchain->tracker);

    return pigment_device_lost(pigment) ? PIGMENT_ERROR_DEVICE_LOST : PIGMENT_SUCCESS;
}

static PBool uses_static_rasterizer_discard(const Pigment* pigment, const PCommandBuffer* cmd)
{
    return !pigment->device->capabilities.extended_dynamic_state2
           && cmd->graphics_pipeline != NULL && cmd->graphics_pipeline->state.rasterization.discard;
}

void pigment_cmd_set_depth(Pigment* pigment, PCommandBuffer* cmd, PBool test, PBool write, PCompareOp op)
{
    if(pigment == NULL || cmd == NULL || uses_static_rasterizer_discard(pigment, cmd))
    {
        return;
    }
    if(!pigment->device->capabilities.extended_dynamic_state)
    {
        const PDepthState* depth = cmd->graphics_pipeline != NULL ? &cmd->graphics_pipeline->state.depth : NULL;
        if(depth != NULL
               ? (test != P_FALSE) == (depth->test != P_FALSE)
                     && (write != P_FALSE) == (depth->write != P_FALSE) && op == depth->compare_op
               : test && write && op == P_COMPARE_OP_GREATER)
        {
            return;
        }

        PLOG_ERROR(pigment, "This command requires extended dynamic state.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    vkCmdSetDepthTestEnable(cmd->buffer, test ? VK_TRUE : VK_FALSE);
    vkCmdSetDepthWriteEnable(cmd->buffer, write ? VK_TRUE : VK_FALSE);
    vkCmdSetDepthCompareOp(cmd->buffer, (VkCompareOp) op);
}

void pigment_cmd_set_cull(Pigment* pigment, PCommandBuffer* cmd, PCullMode mode, PFrontFace face)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }
    if(!pigment->device->capabilities.extended_dynamic_state)
    {
        const PRasterizationState* raster = cmd->graphics_pipeline != NULL ? &cmd->graphics_pipeline->state.rasterization : NULL;
        if(raster != NULL
               ? mode == raster->cull_mode && face == raster->front_face
               : mode == P_CULL_MODE_BACK && face == P_FRONT_FACE_COUNTER_CLOCKWISE)
        {
            return;
        }
        PLOG_ERROR(pigment, "This command requires extended dynamic state.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    vkCmdSetCullMode(cmd->buffer, (VkCullModeFlags) mode);
    vkCmdSetFrontFace(cmd->buffer, (VkFrontFace) face);
}

void pigment_cmd_set_line_width(Pigment* pigment, PCommandBuffer* cmd, float width)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }
    if(!isfinite(width) || width <= 0.0f)
    {
        PLOG_ERROR(pigment, "Line width must be finite and positive (got %g).", (double) width);
        return;
    }
    if(width != 1.0f && !pigment->device->features[P_FEATURE_WIDE_LINES])
    {
        PLOG_ERROR(pigment, "Line widths other than 1.0 require P_FEATURE_WIDE_LINES.");
        return;
    }
    const float* range = pigment->device->line_width_range;
    if(width < range[0] || width > range[1])
    {
        PLOG_ERROR(pigment, "Line width %g is outside the supported range [%g, %g].", (double) width, (double) range[0], (double) range[1]);
        return;
    }
    vkCmdSetLineWidth(cmd->buffer, width);
}

void pigment_cmd_set_rasterizer_discard(Pigment* pigment, PCommandBuffer* cmd, PBool enable)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }
    if(!pigment->device->capabilities.extended_dynamic_state2)
    {
        const PBool enabled = cmd->graphics_pipeline != NULL && cmd->graphics_pipeline->state.rasterization.discard != P_FALSE;
        if((enable != P_FALSE) == enabled)
        {
            return;
        }
        PLOG_ERROR(pigment, "This command requires extended dynamic state 2.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    vkCmdSetRasterizerDiscardEnable(cmd->buffer, enable ? VK_TRUE : VK_FALSE);
}

void pigment_cmd_set_stencil_test(Pigment* pigment, PCommandBuffer* cmd, PBool enable)
{
    if(pigment == NULL || cmd == NULL || uses_static_rasterizer_discard(pigment, cmd))
    {
        return;
    }
    if(!pigment->device->capabilities.extended_dynamic_state)
    {
        const PBool enabled = cmd->graphics_pipeline != NULL && cmd->graphics_pipeline->state.stencil.test != P_FALSE;
        if((enable != P_FALSE) == enabled)
        {
            return;
        }
        PLOG_ERROR(pigment, "This command requires extended dynamic state.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    vkCmdSetStencilTestEnable(cmd->buffer, enable ? VK_TRUE : VK_FALSE);
}

static PBool stencil_ops_match(const PStencilFaceState* state, PStencilOp fail_op, PStencilOp pass_op, PStencilOp depth_fail_op, PCompareOp compare_op)
{
    return state->fail_op == fail_op && state->pass_op == pass_op
           && state->depth_fail_op == depth_fail_op && state->compare_op == compare_op;
}

void pigment_cmd_set_stencil_op(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, PStencilOp fail_op, PStencilOp pass_op, PStencilOp depth_fail_op, PCompareOp compare_op)
{
    if(pigment == NULL || cmd == NULL || uses_static_rasterizer_discard(pigment, cmd))
    {
        return;
    }
    if(!pigment->device->capabilities.extended_dynamic_state)
    {
        const PStencilFaceState defaults = {.compare_op = P_COMPARE_OP_ALWAYS};
        const PPipeline* pipeline        = cmd->graphics_pipeline;
        const PStencilFaceState* front   = pipeline != NULL ? &pipeline->state.stencil.front : &defaults;
        const PStencilFaceState* back    = pipeline != NULL ? &pipeline->state.stencil.back : &defaults;
        if((!(faces & P_STENCIL_FACE_FRONT_BIT) || stencil_ops_match(front, fail_op, pass_op, depth_fail_op, compare_op))
           && (!(faces & P_STENCIL_FACE_BACK_BIT) || stencil_ops_match(back, fail_op, pass_op, depth_fail_op, compare_op)))
        {
            return;
        }
        PLOG_ERROR(pigment, "This command requires extended dynamic state.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    vkCmdSetStencilOp(cmd->buffer, (VkStencilFaceFlags) faces, (VkStencilOp) fail_op, (VkStencilOp) pass_op, (VkStencilOp) depth_fail_op, (VkCompareOp) compare_op);
}

void pigment_cmd_set_stencil_compare_mask(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, uint32_t mask)
{
    if(pigment == NULL || cmd == NULL || uses_static_rasterizer_discard(pigment, cmd))
    {
        return;
    }
    vkCmdSetStencilCompareMask(cmd->buffer, (VkStencilFaceFlags) faces, mask);
}

void pigment_cmd_set_stencil_write_mask(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, uint32_t mask)
{
    if(pigment == NULL || cmd == NULL || uses_static_rasterizer_discard(pigment, cmd))
    {
        return;
    }
    vkCmdSetStencilWriteMask(cmd->buffer, (VkStencilFaceFlags) faces, mask);
}

void pigment_cmd_set_stencil_reference(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, uint32_t reference)
{
    if(pigment == NULL || cmd == NULL || uses_static_rasterizer_discard(pigment, cmd))
    {
        return;
    }
    vkCmdSetStencilReference(cmd->buffer, (VkStencilFaceFlags) faces, reference);
}

void pigment_cmd_set_viewport(Pigment* pigment, PCommandBuffer* cmd, const PViewport* viewports, uint32_t count)
{
    if(pigment == NULL || cmd == NULL || viewports == NULL || count == 0)
    {
        return;
    }
    if(count > pigment->device->max_viewports || (count > 1 && !pigment->device->features[P_FEATURE_MULTI_VIEWPORT]))
    {
        PLOG_ERROR(pigment, "Unsupported viewport or scissor count %u.", count);
        cmd->recording_failed = P_TRUE;
        return;
    }

    P_STACK_OR_HEAP(VkViewport, vk_viewports, count);
    if(vk_viewports == NULL)
    {
        return;
    }
    for(uint32_t i = 0; i < count; i++)
    {
        vk_viewports[i] = (VkViewport) {
            .x        = viewports[i].x,
            .y        = viewports[i].y,
            .width    = viewports[i].width,
            .height   = viewports[i].height,
            .minDepth = viewports[i].min_depth,
            .maxDepth = viewports[i].max_depth,
        };
    }
    if(pigment->device->capabilities.extended_dynamic_state)
    {
        vkCmdSetViewportWithCount(cmd->buffer, count, vk_viewports);
    }
    else
    {
        vkCmdSetViewport(cmd->buffer, 0, count, vk_viewports);
    }
    P_STACK_OR_HEAP_FREE(pigment, vk_viewports);
}

void pigment_cmd_set_scissor(Pigment* pigment, PCommandBuffer* cmd, const PScissor* scissors, uint32_t count)
{
    if(pigment == NULL || cmd == NULL || scissors == NULL || count == 0)
    {
        return;
    }

    if(count > pigment->device->max_viewports || (count > 1 && !pigment->device->features[P_FEATURE_MULTI_VIEWPORT]))
    {
        PLOG_ERROR(pigment, "Unsupported viewport or scissor count %u.", count);
        cmd->recording_failed = P_TRUE;
        return;
    }

    P_STACK_OR_HEAP(VkRect2D, vk_scissors, count);
    if(vk_scissors == NULL)
    {
        return;
    }
    for(uint32_t i = 0; i < count; i++)
    {
        vk_scissors[i] = (VkRect2D) {
            .offset = {    scissors[i].x,      scissors[i].y},
            .extent = {scissors[i].width, scissors[i].height},
        };
    }
    if(pigment->device->capabilities.extended_dynamic_state)
    {
        vkCmdSetScissorWithCount(cmd->buffer, count, vk_scissors);
    }
    else
    {
        vkCmdSetScissor(cmd->buffer, 0, count, vk_scissors);
    }
    P_STACK_OR_HEAP_FREE(pigment, vk_scissors);
}

void pigment_cmd_set_depth_bias(Pigment* pigment, PCommandBuffer* cmd, PBool enable, float constant, float clamp, float slope)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }
    if(enable && clamp != 0.0f && !pigment->device->features[P_FEATURE_DEPTH_BIAS_CLAMP])
    {
        PLOG_ERROR(pigment, "Nonzero depth bias clamp requires P_FEATURE_DEPTH_BIAS_CLAMP.");
        return;
    }
    if(!pigment->device->capabilities.extended_dynamic_state2)
    {
        const PDepthBiasState* bias = cmd->graphics_pipeline != NULL ? &cmd->graphics_pipeline->state.rasterization.depth_bias : NULL;
        const PBool enabled         = bias != NULL && bias->enable != P_FALSE;
        if((enable != P_FALSE) == enabled
           && (!enable || (constant == bias->constant && clamp == bias->clamp && slope == bias->slope)))
        {
            return;
        }
        PLOG_ERROR(pigment, "This command requires extended dynamic state 2.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    vkCmdSetDepthBiasEnable(cmd->buffer, enable ? VK_TRUE : VK_FALSE);
    if(enable)
    {
        vkCmdSetDepthBias(cmd->buffer, constant, clamp, slope);
    }
}

void pigment_cmd_set_depth_bounds(Pigment* pigment, PCommandBuffer* cmd, PBool enable, float min, float max)
{
    if(cmd == NULL || pigment == NULL || uses_static_rasterizer_discard(pigment, cmd))
    {
        return;
    }
    if(!pigment->device->features[P_FEATURE_DEPTH_BOUNDS_TEST])
    {
        if(enable)
        {
            PLOG_ERROR(pigment, "Depth bounds test requires P_FEATURE_DEPTH_BOUNDS_TEST.");
        }
        return;
    }
    if(!pigment->device->capabilities.extended_dynamic_state)
    {
        const PDepthBoundsState* bounds = cmd->graphics_pipeline != NULL ? &cmd->graphics_pipeline->state.depth_bounds : NULL;
        const PBool enabled             = bounds != NULL && bounds->enable != P_FALSE;
        if((enable != P_FALSE) == enabled && (!enable || (min == bounds->min && max == bounds->max)))
        {
            return;
        }
        PLOG_ERROR(pigment, "This command requires extended dynamic state.");
        cmd->recording_failed = P_TRUE;
        return;
    }

    vkCmdSetDepthBoundsTestEnable(cmd->buffer, enable ? VK_TRUE : VK_FALSE);
    if(enable)
    {
        vkCmdSetDepthBounds(cmd->buffer, min, max);
    }
}

void pigment_cmd_push_constants(Pigment* pigment, PCommandBuffer* cmd, PPipeline* pipeline, uint32_t offset, uint32_t size, const void* data)
{
    if(pigment == NULL || cmd == NULL || pipeline == NULL || pipeline->layout == NULL)
    {
        return;
    }
    PLayout* layout = pipeline->layout;
    vkCmdPushConstants(cmd->buffer, layout->layout, layout->push_stages, offset, size, data);
}

void pigment_cmd_draw(Pigment* pigment, PCommandBuffer* cmd, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }
    if(!validate_classic_draw(pigment, cmd))
    {
        return;
    }
    vkCmdDraw(cmd->buffer, vertex_count, instance_count, first_vertex, first_instance);
}

void pigment_cmd_bind_vertex_buffers(Pigment* pigment, PCommandBuffer* cmd, uint32_t first_binding, uint32_t buffer_count, PBuffer** buffers, const uint64_t* offsets)
{
    if(pigment == NULL || cmd == NULL || buffers == NULL || buffer_count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkBuffer, vk_buffers, buffer_count);
    P_STACK_OR_HEAP(VkDeviceSize, vk_offsets, buffer_count);
    if(vk_buffers == NULL || vk_offsets == NULL)
    {
        goto FREE;
    }

    for(uint32_t i = 0; i < buffer_count; i++)
    {
        if(buffers[i] == NULL)
        {
            goto FREE;
        }

        pigment_cmd_use_buffer(pigment, cmd, buffers[i]);
        vk_buffers[i] = buffers[i]->buffer;
        vk_offsets[i] = (offsets != NULL) ? (VkDeviceSize) offsets[i] : 0;
    }

    vkCmdBindVertexBuffers(cmd->buffer, first_binding, buffer_count, vk_buffers, vk_offsets);

FREE:
    P_STACK_OR_HEAP_FREE(pigment, vk_buffers);
    P_STACK_OR_HEAP_FREE(pigment, vk_offsets);
}

void pigment_cmd_draw_indexed(Pigment* pigment, PCommandBuffer* cmd, PBuffer* index_buffer, PIndexType index_type, uint64_t index_buffer_offset, uint32_t first_index, uint32_t index_count, int32_t vertex_offset, uint32_t instance_count, uint32_t first_instance)
{
    if(pigment == NULL || cmd == NULL || index_buffer == NULL)
    {
        return;
    }
    if(!validate_classic_draw(pigment, cmd))
    {
        return;
    }
    pigment_cmd_use_buffer(pigment, cmd, index_buffer);
    VkIndexType vk_index_type = (index_type == P_INDEX_TYPE_UINT16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    vkCmdBindIndexBuffer(cmd->buffer, index_buffer->buffer, (VkDeviceSize) index_buffer_offset, vk_index_type);
    vkCmdDrawIndexed(cmd->buffer, index_count, instance_count, first_index, vertex_offset, first_instance);
}

void pigment_cmd_draw_indirect(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, uint32_t draw_count, uint32_t stride)
{
    if(pigment == NULL || cmd == NULL || indirect_buffer == NULL)
    {
        return;
    }
    if(!validate_classic_draw(pigment, cmd)
       || !validate_indirect_draw(pigment, indirect_buffer, indirect_offset, draw_count, stride, sizeof(PDrawIndirectCommand)))
    {
        return;
    }
    pigment_cmd_use_buffer(pigment, cmd, indirect_buffer);
    if(cmd->recording_failed)
    {
        return;
    }

    vkCmdDrawIndirect(cmd->buffer, indirect_buffer->buffer, (VkDeviceSize) indirect_offset, draw_count, stride);
}

void pigment_cmd_draw_indexed_indirect(Pigment* pigment, PCommandBuffer* cmd, PBuffer* index_buffer, PIndexType index_type, uint64_t index_offset, PBuffer* indirect_buffer, uint64_t indirect_offset, uint32_t draw_count, uint32_t stride)
{
    if(pigment == NULL || cmd == NULL || index_buffer == NULL || indirect_buffer == NULL)
    {
        return;
    }
    if(!validate_classic_draw(pigment, cmd)
       || !validate_indirect_draw(pigment, indirect_buffer, indirect_offset, draw_count, stride, sizeof(PDrawIndexedIndirectCommand)))
    {
        return;
    }
    pigment_cmd_use_buffer(pigment, cmd, index_buffer);
    pigment_cmd_use_buffer(pigment, cmd, indirect_buffer);
    if(cmd->recording_failed)
    {
        return;
    }

    VkIndexType vk_index_type = (index_type == P_INDEX_TYPE_UINT16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    vkCmdBindIndexBuffer(cmd->buffer, index_buffer->buffer, (VkDeviceSize) index_offset, vk_index_type);
    vkCmdDrawIndexedIndirect(cmd->buffer, indirect_buffer->buffer, (VkDeviceSize) indirect_offset, draw_count, stride);
}

void pigment_cmd_draw_indirect_count(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, PBuffer* count_buffer, uint64_t count_offset, uint32_t max_draw_count, uint32_t stride)
{
    if(pigment == NULL || cmd == NULL || indirect_buffer == NULL || count_buffer == NULL)
    {
        return;
    }
    if(!validate_classic_draw(pigment, cmd)
       || !validate_indirect_count_draw(pigment, indirect_buffer, indirect_offset, count_buffer, count_offset, max_draw_count, stride, sizeof(PDrawIndirectCommand)))
    {
        return;
    }
    pigment_cmd_use_buffer(pigment, cmd, indirect_buffer);
    pigment_cmd_use_buffer(pigment, cmd, count_buffer);
    if(cmd->recording_failed)
    {
        return;
    }

    vkCmdDrawIndirectCount(cmd->buffer, indirect_buffer->buffer, (VkDeviceSize) indirect_offset, count_buffer->buffer, (VkDeviceSize) count_offset, max_draw_count, stride);
}

void pigment_cmd_draw_indexed_indirect_count(Pigment* pigment, PCommandBuffer* cmd, PBuffer* index_buffer, PIndexType index_type, uint64_t index_offset, PBuffer* indirect_buffer, uint64_t indirect_offset, PBuffer* count_buffer, uint64_t count_offset, uint32_t max_draw_count, uint32_t stride)
{
    if(pigment == NULL || cmd == NULL || index_buffer == NULL || indirect_buffer == NULL || count_buffer == NULL)
    {
        return;
    }
    if(!validate_classic_draw(pigment, cmd)
       || !validate_indirect_count_draw(pigment, indirect_buffer, indirect_offset, count_buffer, count_offset, max_draw_count, stride, sizeof(PDrawIndexedIndirectCommand)))
    {
        return;
    }
    pigment_cmd_use_buffer(pigment, cmd, index_buffer);
    pigment_cmd_use_buffer(pigment, cmd, indirect_buffer);
    pigment_cmd_use_buffer(pigment, cmd, count_buffer);
    if(cmd->recording_failed)
    {
        return;
    }

    VkIndexType vk_index_type = (index_type == P_INDEX_TYPE_UINT16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    vkCmdBindIndexBuffer(cmd->buffer, index_buffer->buffer, (VkDeviceSize) index_offset, vk_index_type);
    vkCmdDrawIndexedIndirectCount(cmd->buffer, indirect_buffer->buffer, (VkDeviceSize) indirect_offset, count_buffer->buffer, (VkDeviceSize) count_offset, max_draw_count, stride);
}

void pigment_cmd_draw_mesh_tasks(Pigment* pigment, PCommandBuffer* cmd, uint32_t group_x, uint32_t group_y, uint32_t group_z)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }

    if(!validate_mesh_draw(pigment, cmd))
    {
        return;
    }

    PBool task                     = (cmd->graphics_shader_stages & P_SHADER_STAGE_TASK_BIT) != 0;
    const PWorkGroupLimits* limits = task ? &pigment->device->mesh_limits.task : &pigment->device->mesh_limits.mesh;
    uint64_t groups_xy             = (uint64_t) group_x * group_y;
    if(group_x > limits->max_work_group_count[0]
       || group_y > limits->max_work_group_count[1]
       || group_z > limits->max_work_group_count[2]
       || (group_z != 0 && groups_xy > limits->max_work_group_total_count / group_z))
    {
        PLOG_ERROR(pigment, "Mesh draw group counts exceed the device %s workgroup limits.", task ? "task" : "mesh");
        return;
    }

    vkCmdDrawMeshTasksEXT(cmd->buffer, group_x, group_y, group_z);
}

void pigment_cmd_draw_mesh_tasks_indirect(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, uint32_t draw_count, uint32_t stride)
{
    if(pigment == NULL || cmd == NULL || indirect_buffer == NULL)
    {
        return;
    }

    if(!validate_mesh_draw(pigment, cmd)
       || !validate_indirect_draw(pigment, indirect_buffer, indirect_offset, draw_count, stride, sizeof(PDrawMeshTasksIndirectCommand)))
    {
        return;
    }

    pigment_cmd_use_buffer(pigment, cmd, indirect_buffer);
    if(cmd->recording_failed)
    {
        return;
    }

    vkCmdDrawMeshTasksIndirectEXT(cmd->buffer, indirect_buffer->buffer, (VkDeviceSize) indirect_offset, draw_count, stride);
}

void pigment_cmd_draw_mesh_tasks_indirect_count(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, PBuffer* count_buffer, uint64_t count_offset, uint32_t max_draw_count, uint32_t stride)
{
    if(pigment == NULL || cmd == NULL || indirect_buffer == NULL || count_buffer == NULL)
    {
        return;
    }

    if(!validate_mesh_draw(pigment, cmd)
       || !validate_indirect_count_draw(pigment, indirect_buffer, indirect_offset, count_buffer, count_offset, max_draw_count, stride, sizeof(PDrawMeshTasksIndirectCommand)))
    {
        return;
    }

    pigment_cmd_use_buffer(pigment, cmd, indirect_buffer);
    pigment_cmd_use_buffer(pigment, cmd, count_buffer);
    if(cmd->recording_failed)
    {
        return;
    }

    vkCmdDrawMeshTasksIndirectCountEXT(cmd->buffer, indirect_buffer->buffer, (VkDeviceSize) indirect_offset, count_buffer->buffer, (VkDeviceSize) count_offset, max_draw_count, stride);
}
