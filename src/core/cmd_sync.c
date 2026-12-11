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

#include "cmd_sync.h"

#include "commands.h"

#include "internal.h"

static VkAccessFlags2 memory_access_to_vk(PMemoryAccess access);
static VkDependencyFlags dep_flags_to_vk(PDependencyFlags flags);

VkPipelineStageFlags legacy_pipeline_stages(VkPipelineStageFlags2 stages)
{
    VkPipelineStageFlags legacy = (VkPipelineStageFlags) stages;
    if(stages & (VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT))
    {
        legacy |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    }

    return legacy;
}

static VkAccessFlags legacy_access(VkAccessFlags2 access)
{
    VkAccessFlags legacy = (VkAccessFlags) access;
    if(access & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT))
    {
        legacy |= VK_ACCESS_SHADER_READ_BIT;
    }

    if(access & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
    {
        legacy |= VK_ACCESS_SHADER_WRITE_BIT;
    }

    return legacy;
}

static void record_barrier(Pigment* pigment, PCommandBuffer* cmd, const VkDependencyInfo* dep)
{
    if(pigment->device->features[P_FEATURE_SYNCHRONIZATION2])
    {
        vkCmdPipelineBarrier2(cmd->buffer, dep);
        return;
    }

    P_STACK_OR_HEAP(VkMemoryBarrier, memory, dep->memoryBarrierCount);
    P_STACK_OR_HEAP(VkBufferMemoryBarrier, buffers, dep->bufferMemoryBarrierCount);
    P_STACK_OR_HEAP(VkImageMemoryBarrier, images, dep->imageMemoryBarrierCount);
    if((dep->memoryBarrierCount && memory == NULL)
       || (dep->bufferMemoryBarrierCount && buffers == NULL)
       || (dep->imageMemoryBarrierCount && images == NULL))
    {
        cmd->recording_failed = P_TRUE;
        goto FREE;
    }

    VkPipelineStageFlags src_stages = 0;
    VkPipelineStageFlags dst_stages = 0;
    for(uint32_t i = 0; i < dep->memoryBarrierCount; i++)
    {
        const VkMemoryBarrier2* barrier = &dep->pMemoryBarriers[i];
        src_stages |= legacy_pipeline_stages(barrier->srcStageMask);
        dst_stages |= legacy_pipeline_stages(barrier->dstStageMask);
        memory[i] = (VkMemoryBarrier) {
            .sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = legacy_access(barrier->srcAccessMask),
            .dstAccessMask = legacy_access(barrier->dstAccessMask),
        };
    }

    for(uint32_t i = 0; i < dep->bufferMemoryBarrierCount; i++)
    {
        const VkBufferMemoryBarrier2* barrier = &dep->pBufferMemoryBarriers[i];
        src_stages |= legacy_pipeline_stages(barrier->srcStageMask);
        dst_stages |= legacy_pipeline_stages(barrier->dstStageMask);
        buffers[i] = (VkBufferMemoryBarrier) {
            .sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask       = legacy_access(barrier->srcAccessMask),
            .dstAccessMask       = legacy_access(barrier->dstAccessMask),
            .srcQueueFamilyIndex = barrier->srcQueueFamilyIndex,
            .dstQueueFamilyIndex = barrier->dstQueueFamilyIndex,
            .buffer              = barrier->buffer,
            .offset              = barrier->offset,
            .size                = barrier->size,
        };
    }

    for(uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++)
    {
        const VkImageMemoryBarrier2* barrier = &dep->pImageMemoryBarriers[i];
        src_stages |= legacy_pipeline_stages(barrier->srcStageMask);
        dst_stages |= legacy_pipeline_stages(barrier->dstStageMask);
        images[i] = (VkImageMemoryBarrier) {
            .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask       = legacy_access(barrier->srcAccessMask),
            .dstAccessMask       = legacy_access(barrier->dstAccessMask),
            .oldLayout           = barrier->oldLayout,
            .newLayout           = barrier->newLayout,
            .srcQueueFamilyIndex = barrier->srcQueueFamilyIndex,
            .dstQueueFamilyIndex = barrier->dstQueueFamilyIndex,
            .image               = barrier->image,
            .subresourceRange    = barrier->subresourceRange,
        };
    }

    vkCmdPipelineBarrier(cmd->buffer, src_stages ? src_stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dst_stages ? dst_stages : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, dep->dependencyFlags, dep->memoryBarrierCount, memory, dep->bufferMemoryBarrierCount, buffers, dep->imageMemoryBarrierCount, images);
FREE:
    P_STACK_OR_HEAP_FREE(pigment, memory);
    P_STACK_OR_HEAP_FREE(pigment, buffers);
    P_STACK_OR_HEAP_FREE(pigment, images);
}

void pigment_cmd_image_barriers(Pigment* pigment, PCommandBuffer* cmd, const PImageBarrier* barriers, uint32_t count)
{
    if(pigment == NULL || cmd == NULL || barriers == NULL || count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkImageMemoryBarrier2, vk_barriers, count);
    if(vk_barriers == NULL)
    {
        return;
    }

    VkDependencyFlags vk_dep_flags = 0;
    for(uint32_t i = 0; i < count; i++)
    {
        const PImageBarrier* b = &barriers[i];
        pigment_cmd_use_image(pigment, cmd, b->image);

        uint32_t mip_count   = (b->mip_count == 0) ? VK_REMAINING_MIP_LEVELS : b->mip_count;
        uint32_t layer_count = (b->layer_count == 0) ? VK_REMAINING_ARRAY_LAYERS : b->layer_count;

        PBool transfer = (b->src_queue_family != b->dst_queue_family);
        vk_barriers[i] = (VkImageMemoryBarrier2) {
            .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .oldLayout           = image_layout_to_vk(b->old_layout),
            .newLayout           = image_layout_to_vk(b->new_layout),
            .srcStageMask        = pipeline_stage_to_vk(b->src.stages),
            .srcAccessMask       = memory_access_to_vk(b->src.access),
            .dstStageMask        = pipeline_stage_to_vk(b->dst.stages),
            .dstAccessMask       = memory_access_to_vk(b->dst.access),
            .srcQueueFamilyIndex = transfer ? b->src_queue_family : VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = transfer ? b->dst_queue_family : VK_QUEUE_FAMILY_IGNORED,
            .image               = b->image->image,
            .subresourceRange    = {b->image->aspect, b->base_mip, mip_count, b->base_layer, layer_count},
        };
        vk_dep_flags |= dep_flags_to_vk(b->flags);
    }

    VkDependencyInfo dep = {
        .sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .dependencyFlags         = vk_dep_flags,
        .imageMemoryBarrierCount = count,
        .pImageMemoryBarriers    = vk_barriers,
    };

    record_barrier(pigment, cmd, &dep);

    P_STACK_OR_HEAP_FREE(pigment, vk_barriers);
}

void pigment_cmd_buffer_barriers(Pigment* pigment, PCommandBuffer* cmd, const PBufferBarrier* barriers, uint32_t count)
{
    if(pigment == NULL || cmd == NULL || barriers == NULL || count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkBufferMemoryBarrier2, vk_barriers, count);
    if(vk_barriers == NULL)
    {
        return;
    }

    VkDependencyFlags vk_dep_flags = 0;
    for(uint32_t i = 0; i < count; i++)
    {
        const PBufferBarrier* b = &barriers[i];
        pigment_cmd_use_buffer(pigment, cmd, b->buffer);

        PBool transfer = (b->src_queue_family != b->dst_queue_family);
        vk_barriers[i] = (VkBufferMemoryBarrier2) {
            .sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask        = pipeline_stage_to_vk(b->src.stages),
            .srcAccessMask       = memory_access_to_vk(b->src.access),
            .dstStageMask        = pipeline_stage_to_vk(b->dst.stages),
            .dstAccessMask       = memory_access_to_vk(b->dst.access),
            .srcQueueFamilyIndex = transfer ? b->src_queue_family : VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = transfer ? b->dst_queue_family : VK_QUEUE_FAMILY_IGNORED,
            .buffer              = b->buffer->buffer,
            .offset              = b->offset,
            .size                = (b->size == 0) ? VK_WHOLE_SIZE : b->size,
        };
        vk_dep_flags |= dep_flags_to_vk(b->flags);
    }

    VkDependencyInfo dep = {
        .sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .dependencyFlags          = vk_dep_flags,
        .bufferMemoryBarrierCount = count,
        .pBufferMemoryBarriers    = vk_barriers,
    };

    record_barrier(pigment, cmd, &dep);

    P_STACK_OR_HEAP_FREE(pigment, vk_barriers);
}

void pigment_cmd_memory_barriers(Pigment* pigment, PCommandBuffer* cmd, const PMemoryBarrier* barriers, uint32_t count)
{
    if(pigment == NULL || cmd == NULL || barriers == NULL || count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkMemoryBarrier2, vk_barriers, count);
    if(vk_barriers == NULL)
    {
        return;
    }

    VkDependencyFlags vk_dep_flags = 0;
    for(uint32_t i = 0; i < count; i++)
    {
        const PMemoryBarrier* b = &barriers[i];

        vk_barriers[i] = (VkMemoryBarrier2) {
            .sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask  = pipeline_stage_to_vk(b->src.stages),
            .srcAccessMask = memory_access_to_vk(b->src.access),
            .dstStageMask  = pipeline_stage_to_vk(b->dst.stages),
            .dstAccessMask = memory_access_to_vk(b->dst.access),
        };
        vk_dep_flags |= dep_flags_to_vk(b->flags);
    }

    VkDependencyInfo dep = {
        .sType              = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .dependencyFlags    = vk_dep_flags,
        .memoryBarrierCount = count,
        .pMemoryBarriers    = vk_barriers,
    };

    record_barrier(pigment, cmd, &dep);

    P_STACK_OR_HEAP_FREE(pigment, vk_barriers);
}

VkPipelineStageFlags2 pipeline_stage_to_vk(PPipelineStage stages)
{
    VkPipelineStageFlags2 out = 0;
    if(stages & P_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    }
    if(stages & P_PIPELINE_STAGE_VERTEX_INPUT_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT;
    }
    if(stages & P_PIPELINE_STAGE_INDEX_INPUT_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
    }
    if(stages & P_PIPELINE_STAGE_VERTEX_SHADER_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    }
    if(stages & P_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    }
    if(stages & P_PIPELINE_STAGE_COMPUTE_SHADER_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    }
    if(stages & P_PIPELINE_STAGE_MESH_SHADER_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
    }
    if(stages & P_PIPELINE_STAGE_TASK_SHADER_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
    }
    if(stages & P_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT;
    }
    if(stages & P_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    }
    if(stages & P_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    if(stages & P_PIPELINE_STAGE_TRANSFER_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    }
    if(stages & P_PIPELINE_STAGE_HOST_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_HOST_BIT;
    }
    if(stages & P_PIPELINE_STAGE_ALL_GRAPHICS_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
    }
    if(stages & P_PIPELINE_STAGE_ALL_COMMANDS_BIT)
    {
        out |= VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    }
    return out;
}

static VkAccessFlags2 memory_access_to_vk(PMemoryAccess access)
{
    VkAccessFlags2 out = 0;
    if(access & P_MEMORY_ACCESS_INDIRECT_COMMAND_READ_BIT)
    {
        out |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_INDEX_READ_BIT)
    {
        out |= VK_ACCESS_2_INDEX_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_VERTEX_ATTRIBUTE_READ_BIT)
    {
        out |= VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_UNIFORM_READ_BIT)
    {
        out |= VK_ACCESS_2_UNIFORM_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_SHADER_SAMPLED_READ_BIT)
    {
        out |= VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_SHADER_STORAGE_READ_BIT)
    {
        out |= VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_SHADER_STORAGE_WRITE_BIT)
    {
        out |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    }
    if(access & P_MEMORY_ACCESS_COLOR_ATTACHMENT_READ_BIT)
    {
        out |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_COLOR_ATTACHMENT_WRITE_BIT)
    {
        out |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if(access & P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT)
    {
        out |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
    {
        out |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if(access & P_MEMORY_ACCESS_TRANSFER_READ_BIT)
    {
        out |= VK_ACCESS_2_TRANSFER_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_TRANSFER_WRITE_BIT)
    {
        out |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }
    if(access & P_MEMORY_ACCESS_HOST_READ_BIT)
    {
        out |= VK_ACCESS_2_HOST_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_HOST_WRITE_BIT)
    {
        out |= VK_ACCESS_2_HOST_WRITE_BIT;
    }
    if(access & P_MEMORY_ACCESS_MEMORY_READ_BIT)
    {
        out |= VK_ACCESS_2_MEMORY_READ_BIT;
    }
    if(access & P_MEMORY_ACCESS_MEMORY_WRITE_BIT)
    {
        out |= VK_ACCESS_2_MEMORY_WRITE_BIT;
    }
    return out;
}

static VkDependencyFlags dep_flags_to_vk(PDependencyFlags flags)
{
    VkDependencyFlags out = 0;
    if(flags & P_DEPENDENCY_BY_REGION)
    {
        out |= VK_DEPENDENCY_BY_REGION_BIT;
    }
    return out;
}
