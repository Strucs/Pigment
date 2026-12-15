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

#include "commands.h"

#include "deletion.h"

#include "internal.h"

static void destroy_command_pool_immediate(Pigment* pigment, void* resource);
static void release_command_pool(Pigment* pigment, void* resource);
static void retire_command_buffers(Pigment* pigment, void* resource);
static VkCommandPool create_vk_command_pool(Pigment* pigment, uint32_t queue_family_index, VkCommandPoolCreateFlags flags);
static VkCommandPoolCreateFlags pigment_flags_to_vk(PCommandPoolFlags flags);
static PResult cmd_track_use(Pigment* pigment, PCommandBuffer* cmd, PResourceTracker* tracker);
static void cmd_release_uses(Pigment* pigment, PCommandBuffer* cmd);
static void destroy_resource_tracker_immediate(Pigment* pigment, void* resource);
static PResult pool_append_buffer(Pigment* pigment, PCommandPool* pool, PCommandBuffer* cmd);
static void pool_remove_buffer(PCommandPool* pool, PCommandBuffer* cmd);

#define PIGMENT_POOL_BUFFERS_INITIAL_CAPACITY 4
#define PIGMENT_CMD_USES_INITIAL_CAPACITY 16
#define PIGMENT_FREE_COMMAND_BUFFER_BATCH_SIZE 64

PCommandPool* pigment_create_command_pool(Pigment* pigment, PCommandPoolDesc* desc)
{
    if(pigment == NULL || desc == NULL)
    {
        return NULL;
    }

    PDevice* device             = pigment->device;
    PCommandPool* command_pool  = NULL;
    VkCommandPool pool          = NULL;
    uint32_t queue_family_index = UINT32_MAX;

    queue_family_index = desc->queue_family;

    pool = create_vk_command_pool(pigment, queue_family_index, pigment_flags_to_vk(desc->flags));
    if(pool == NULL)
    {
        goto ERROR;
    }

    command_pool = P_NEW_FOR_OBJECT(pigment, command_pool);
    if(command_pool == NULL)
    {
        goto ERROR;
    }

    command_pool->pool               = pool;
    command_pool->queue_family_index = queue_family_index;
    command_pool->flags              = desc->flags;

    command_pool->deletion = create_resource_deletion(pigment);
    if(command_pool->deletion == NULL)
    {
        goto ERROR;
    }

    atomic_init(&command_pool->references, 1);
    atomic_init(&command_pool->retired_buffers, NULL);

    set_object_name(pigment, VK_OBJECT_TYPE_COMMAND_POOL, (uint64_t) pool, desc->name);

    return command_pool;

ERROR:
    if(pool != NULL)
    {
        vkDestroyCommandPool(device->logical_device, pool, &pigment->vk_alloc);
    }
    P_FREE(pigment, command_pool);
    return NULL;
}

void pigment_destroy_command_pool(Pigment* pigment, PCommandPool* pool)
{
    if(pigment == NULL || pool == NULL)
    {
        return;
    }

    defer_destroy_node(pigment, pool->deletion, release_command_pool, pool);
}

static void release_command_pool(Pigment* pigment, void* resource)
{
    PCommandPool* pool = resource;
    if(atomic_fetch_sub_explicit(&pool->references, 1, memory_order_acq_rel) == 1)
    {
        destroy_command_pool_immediate(pigment, pool);
    }
}

static void destroy_command_pool_immediate(Pigment* pigment, void* resource)
{
    PCommandPool* pool = (PCommandPool*) resource;
    vkDestroyCommandPool(pigment->device->logical_device, pool->pool, &pigment->vk_alloc);
    for(uint32_t i = 0; i < pool->buffer_count; i++)
    {
        cmd_release_uses(pigment, pool->buffers[i]);
        P_FREE(pigment, pool->buffers[i]->uses);
        P_FREE(pigment, pool->buffers[i]);
    }

    PCommandBuffer* cmd = atomic_load_explicit(&pool->retired_buffers, memory_order_acquire);
    while(cmd != NULL)
    {
        PCommandBuffer* next = cmd->next_retired;
        P_FREE(pigment, cmd->uses);
        P_FREE(pigment, cmd);
        cmd = next;
    }

    P_FREE(pigment, pool->buffers);
    P_FREE(pigment, pool->deletion);
    P_FREE(pigment, pool);
}

void pigment_collect_command_pool(Pigment* pigment, PCommandPool* pool)
{
    if(pigment == NULL || pool == NULL)
    {
        return;
    }

    PCommandBuffer* cmd = atomic_exchange_explicit(&pool->retired_buffers, NULL, memory_order_acquire);
    while(cmd != NULL)
    {
        VkCommandBuffer buffers[PIGMENT_FREE_COMMAND_BUFFER_BATCH_SIZE];
        PCommandBuffer* wrappers[PIGMENT_FREE_COMMAND_BUFFER_BATCH_SIZE];
        uint32_t count = 0;
        while(cmd != NULL && count < sizeof(buffers) / sizeof(buffers[0]))
        {
            buffers[count]  = cmd->buffer;
            wrappers[count] = cmd;
            count++;
            cmd = cmd->next_retired;
        }

        vkFreeCommandBuffers(pigment->device->logical_device, pool->pool, count, buffers);

        for(uint32_t i = 0; i < count; i++)
        {
            P_FREE(pigment, wrappers[i]->uses);
            P_FREE(pigment, wrappers[i]);
        }
    }
}

void pigment_reset_command_pool(Pigment* pigment, PCommandPool* pool)
{
    if(pigment == NULL || pool == NULL)
    {
        return;
    }

    pigment_collect_command_pool(pigment, pool);

    VkResult result = vkResetCommandPool(pigment->device->logical_device, pool->pool, 0);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to reset command pool (result: %d).", result);
        return;
    }

    for(uint32_t i = 0; i < pool->buffer_count; i++)
    {
        cmd_release_uses(pigment, pool->buffers[i]);
    }
}

PResult pigment_create_command_buffers(Pigment* pigment, PCommandPool* pool, PCommandBufferLevel level, uint32_t count, PCommandBuffer** out_cmds)
{
    if(pigment == NULL || pool == NULL || count == 0 || out_cmds == NULL)
    {
        return PIGMENT_ERROR;
    }

    pigment_collect_command_pool(pigment, pool);

    PResult status         = PIGMENT_ERROR;
    uint32_t wrappers_done = 0;
    uint32_t appended      = 0;
    PBool vk_allocated     = P_FALSE;

    P_STACK_OR_HEAP(VkCommandBuffer, vk_cmds, count);
    P_STACK_OR_HEAP(PCommandBuffer*, wrappers, count);
    if(vk_cmds == NULL || wrappers == NULL)
    {
        status = PIGMENT_ERROR_OUT_OF_MEMORY;
        goto FREE;
    }

    VkCommandBufferAllocateInfo alloc_info = {
        .sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .level              = (VkCommandBufferLevel) level,
        .commandPool        = pool->pool,
        .commandBufferCount = count,
    };

    VkResult result = vkAllocateCommandBuffers(pigment->device->logical_device, &alloc_info, vk_cmds);
    if((status = device_result(pigment, result)) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to allocate command buffers (count=%u, result: %d).", count, result);
        goto FREE;
    }
    vk_allocated = P_TRUE;

    for(uint32_t i = 0; i < count; i++)
    {
        wrappers[i] = P_NEW_FOR_OBJECT(pigment, wrappers[i]);
        if(wrappers[i] == NULL)
        {
            status = PIGMENT_ERROR_OUT_OF_MEMORY;
            goto FREE;
        }
        wrappers[i]->uses = P_NEW_ARRAY_FOR_OBJECT(pigment, wrappers[i]->uses, PIGMENT_CMD_USES_INITIAL_CAPACITY);
        if(wrappers[i]->uses == NULL)
        {
            status = PIGMENT_ERROR_OUT_OF_MEMORY;
            goto FREE;
        }
        wrappers[i]->buffer       = vk_cmds[i];
        wrappers[i]->source_pool  = pool;
        wrappers[i]->use_capacity = PIGMENT_CMD_USES_INITIAL_CAPACITY;
        wrappers_done++;

        if(pool_append_buffer(pigment, pool, wrappers[i]) != PIGMENT_SUCCESS)
        {
            status = PIGMENT_ERROR_OUT_OF_MEMORY;
            goto FREE;
        }
        appended++;

        out_cmds[i] = wrappers[i];
    }

    P_STACK_OR_HEAP_FREE(pigment, vk_cmds);
    P_STACK_OR_HEAP_FREE(pigment, wrappers);
    return PIGMENT_SUCCESS;

FREE:
    for(uint32_t i = 0; i < appended; i++)
    {
        pool_remove_buffer(pool, wrappers[i]);
    }
    for(uint32_t i = 0; i < wrappers_done; i++)
    {
        P_FREE(pigment, wrappers[i]->uses);
        P_FREE(pigment, wrappers[i]);
    }
    if(vk_allocated)
    {
        vkFreeCommandBuffers(pigment->device->logical_device, pool->pool, count, vk_cmds);
    }
    P_STACK_OR_HEAP_FREE(pigment, vk_cmds);
    P_STACK_OR_HEAP_FREE(pigment, wrappers);
    return status;
}

uint32_t pigment_command_buffer_queue_family(const PCommandBuffer* cmd)
{
    return (cmd != NULL && cmd->source_pool != NULL) ? cmd->source_pool->queue_family_index : UINT32_MAX;
}

void pigment_begin_recording(Pigment* pigment, PCommandBuffer* cmd, PCommandBufferUsage flags, const PCommandBufferInheritance* inheritance)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }

    if(inheritance != NULL && !validate_multiview(pigment, inheritance->view_mask))
    {
        cmd->recording_failed = P_TRUE;
        return;
    }

    pigment_collect_command_pool(pigment, cmd->source_pool);

    VkCommandBufferUsageFlags vk_flags = 0;
    if(flags & P_CMD_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)
    {
        vk_flags |= VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    }
    if(flags & P_CMD_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)
    {
        vk_flags |= VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
    }
    if(flags & P_CMD_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)
    {
        vk_flags |= VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
    }

    PResourceTracker* inheritance_tracker                         = NULL;
    VkCommandBufferInheritanceRenderingInfo rendering_inheritance = {0};
    VkCommandBufferInheritanceInfo inheritance_info               = {0};
    uint32_t color_format_count                                   = (inheritance != NULL) ? inheritance->color_format_count : 0;
    P_STACK_OR_HEAP(VkFormat, color_formats, color_format_count);

    VkCommandBufferBeginInfo begin_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = vk_flags,
    };

    if(inheritance != NULL)
    {
        if(color_format_count > 0)
        {
            if(color_formats == NULL)
            {
                PLOG_ERROR(pigment, "Failed to allocate color formats for inheritance.");
                return;
            }
            for(uint32_t i = 0; i < color_format_count; i++)
            {
                color_formats[i] = (VkFormat) inheritance->color_formats[i];
            }
        }

        rendering_inheritance = (VkCommandBufferInheritanceRenderingInfo) {
            .sType                   = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
            .viewMask                = inheritance->view_mask,
            .colorAttachmentCount    = inheritance->color_format_count,
            .pColorAttachmentFormats = color_formats,
            .depthAttachmentFormat   = (VkFormat) inheritance->depth_format,
            .stencilAttachmentFormat = (VkFormat) inheritance->stencil_format,
            .rasterizationSamples    = (inheritance->samples == 0) ? VK_SAMPLE_COUNT_1_BIT : (VkSampleCountFlagBits) inheritance->samples,
        };

        inheritance_info = (VkCommandBufferInheritanceInfo) {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
            .pNext = &rendering_inheritance,
        };

        if(!pigment->device->features[P_FEATURE_DYNAMIC_RENDERING])
        {
            inheritance_info.pNext = NULL;
            if((vk_flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)
               && prepare_legacy_inheritance(pigment, &rendering_inheritance, &inheritance_info, &inheritance_tracker) != PIGMENT_SUCCESS)
            {
                cmd->recording_failed = P_TRUE;
                P_STACK_OR_HEAP_FREE(pigment, color_formats);
                return;
            }
        }

        begin_info.pInheritanceInfo = &inheritance_info;
    }

    VkResult result = vkBeginCommandBuffer(cmd->buffer, &begin_info);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        cmd->recording_failed = P_TRUE;
        PLOG_ERROR(pigment, "Failed to begin command buffer recording (result: %d).", result);
    }
    else
    {
        cmd_release_uses(pigment, cmd);
        pigment_cmd_use(pigment, cmd, inheritance_tracker);
    }
    if(inheritance_tracker != NULL)
    {
        resource_tracker_release(pigment, inheritance_tracker);
    }

    P_STACK_OR_HEAP_FREE(pigment, color_formats);
}

void pigment_cmd_execute_commands(Pigment* pigment, PCommandBuffer* primary, PCommandBuffer** secondaries, uint32_t count)
{
    if(pigment == NULL || primary == NULL || secondaries == NULL || count == 0)
    {
        return;
    }

    P_STACK_OR_HEAP(VkCommandBuffer, vk_secondaries, count);
    if(vk_secondaries == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        if(secondaries[i] == NULL)
        {
            P_STACK_OR_HEAP_FREE(pigment, vk_secondaries);
            return;
        }
        vk_secondaries[i] = secondaries[i]->buffer;
        if(secondaries[i]->recording_failed)
        {
            primary->recording_failed = P_TRUE;
        }
        for(uint32_t j = 0; j < secondaries[i]->use_count; j++)
        {
            pigment_cmd_use(pigment, primary, secondaries[i]->uses[j]);
        }
    }

    vkCmdExecuteCommands(primary->buffer, count, vk_secondaries);
    primary->graphics_pipeline_type = P_PIPELINE_TYPE_NONE;
    primary->graphics_pipeline      = NULL;
    primary->graphics_shader_stages = 0;
    P_STACK_OR_HEAP_FREE(pigment, vk_secondaries);
}

void pigment_end_recording(Pigment* pigment, PCommandBuffer* cmd)
{
    if(pigment == NULL || cmd == NULL)
    {
        return;
    }
    VkResult result = vkEndCommandBuffer(cmd->buffer);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        cmd->recording_failed = P_TRUE;
        PLOG_ERROR(pigment, "Failed to end command buffer recording (result: %d).", result);
    }
}

PResult pigment_queue_submit(Pigment* pigment, const PSubmit* submits, uint32_t submit_count, PSubmitHandle* handles_out)
{
    if(handles_out != NULL)
    {
        memset(handles_out, 0, sizeof(*handles_out) * submit_count);
    }

    if(pigment == NULL || submits == NULL || submit_count == 0)
    {
        return PIGMENT_ERROR;
    }

    if(pigment_device_lost(pigment))
    {
        return PIGMENT_ERROR_DEVICE_LOST;
    }

    PDeviceQueue* graphics_default = device_find_queue(pigment->device, P_QUEUE_GRAPHICS_BIT);

    uint32_t total_cmd_count  = 0;
    uint32_t total_wait_count = 0;
    for(uint32_t i = 0; i < submit_count; i++)
    {
        const PSubmit* submit = &submits[i];
        if((submit->cmd_count > 0 && submit->cmds == NULL) || (submit->wait_count > 0 && submit->waits == NULL))
        {
            PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u] has a missing array.", i);
            return PIGMENT_ERROR;
        }

        PDeviceQueue* queue = submits[i].queue != NULL ? submits[i].queue : graphics_default;
        if(queue == NULL || queue->timeline == VK_NULL_HANDLE)
        {
            PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u] target queue unavailable.", i);
            return PIGMENT_ERROR;
        }

        for(uint32_t j = 0; j < submits[i].cmd_count; j++)
        {
            PCommandBuffer* cmd = submits[i].cmds[j];
            if(cmd == NULL || cmd->source_pool == NULL)
            {
                PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u].cmds[%u] is invalid.", i, j);
                return PIGMENT_ERROR;
            }
            if(cmd->recording_failed)
            {
                PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u].cmds[%u] has a failed recording.", i, j);
                return PIGMENT_ERROR;
            }
            if(cmd->source_pool->queue_family_index != queue->family_index)
            {
                PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u].cmds[%u] was allocated from a pool tied to queue family %u but is being submitted to a queue of family %u. Submit aborted.", i, j, cmd->source_pool->queue_family_index, queue->family_index);
                return PIGMENT_ERROR;
            }
        }

        for(uint32_t j = 0; j < submit->wait_count; j++)
        {
            const PSubmitWait* wait = &submit->waits[j];
            if(wait->type == P_SUBMIT_WAIT_HANDLE)
            {
                PSubmitHandle handle = wait->handle;
                if(handle.queue == NULL || handle.queue->timeline == VK_NULL_HANDLE || handle.value == 0)
                {
                    PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u].waits[%u] is invalid.", i, j);
                    return PIGMENT_ERROR;
                }
            }
            else if(wait->type == P_SUBMIT_WAIT_LOCAL)
            {
                if(wait->source_index >= i)
                {
                    PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u].waits[%u] must reference an earlier submit.", i, j);
                    return PIGMENT_ERROR;
                }
            }
            else
            {
                PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u].waits[%u] has an invalid type.", i, j);
                return PIGMENT_ERROR;
            }
        }

        PFrame* frame = submit->frame;
        if(frame != NULL)
        {
            if(!frame->active)
            {
                PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u] requires an active frame.", i);
                return PIGMENT_ERROR;
            }

            if((submit->wait_acquire || submit->signal_present)
               && !frame_supports_queue_family(frame, queue->family_index, 0))
            {
                PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u] requires a shared swapchain family for acquire or present synchronization.", i);
                return PIGMENT_ERROR;
            }

            PBool acquire_waited = frame->acquire_waited;
            PBool present_ready  = frame->present_ready;
            for(uint32_t j = i; j > 0; j--)
            {
                if(submits[j - 1].frame == frame)
                {
                    acquire_waited |= submits[j - 1].wait_acquire;
                    present_ready |= submits[j - 1].signal_present;
                }
            }

            if(present_ready
               || (submit->wait_acquire && acquire_waited)
               || (submit->signal_present && !submit->wait_acquire && !acquire_waited))
            {
                PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u] must wait acquire once and signal present last.", i);
                return PIGMENT_ERROR;
            }

            total_wait_count += submit->wait_acquire ? 1 : 0;
        }
        else if(submit->wait_acquire || submit->signal_present || submit->acquire_stage != P_PIPELINE_STAGE_NONE)
        {
            PLOG_ERROR(pigment, "pigment_queue_submit: submits[%u] has frame settings without a frame.", i);
            return PIGMENT_ERROR;
        }

        total_cmd_count += submits[i].cmd_count;
        total_wait_count += submits[i].wait_count;
    }

    P_STACK_OR_HEAP(VkSubmitInfo, submit_infos, submit_count);
    P_STACK_OR_HEAP(VkTimelineSemaphoreSubmitInfo, timeline_infos, submit_count);
    P_STACK_OR_HEAP(VkCommandBuffer, buffers, total_cmd_count);
    P_STACK_OR_HEAP(VkSemaphore, signals, submit_count * 2);
    P_STACK_OR_HEAP(uint64_t, signal_values, submit_count * 2);
    P_STACK_OR_HEAP(VkSemaphore, waits, total_wait_count);
    P_STACK_OR_HEAP(uint64_t, wait_values, total_wait_count);
    P_STACK_OR_HEAP(VkPipelineStageFlags, wait_stages, total_wait_count);
    P_STACK_OR_HEAP(PSubmitHandle, handles, submit_count);

    PResult status = PIGMENT_ERROR_OUT_OF_MEMORY;
    if(submit_infos == NULL || timeline_infos == NULL || buffers == NULL || signals == NULL
       || signal_values == NULL || handles == NULL
       || (total_wait_count > 0 && (waits == NULL || wait_values == NULL || wait_stages == NULL)))
    {
        goto FREE;
    }

    uint32_t cmd_offset  = 0;
    uint32_t wait_offset = 0;
    for(uint32_t i = 0; i < submit_count; i++)
    {
        PDeviceQueue* queue = submits[i].queue != NULL ? submits[i].queue : graphics_default;
        uint64_t this_value = device_queue_acquire_value(queue);
        handles[i]          = (PSubmitHandle) {.queue = queue, .value = this_value};

        for(uint32_t j = 0; j < submits[i].cmd_count; j++)
        {
            buffers[cmd_offset + j] = submits[i].cmds[j]->buffer;
        }

        for(uint32_t j = 0; j < submits[i].wait_count; j++)
        {
            const PSubmitWait* wait = &submits[i].waits[j];
            PSubmitHandle handle    = wait->type == P_SUBMIT_WAIT_LOCAL ? handles[wait->source_index] : wait->handle;
            PPipelineStage stage    = wait->stage != P_PIPELINE_STAGE_NONE ? wait->stage : P_PIPELINE_STAGE_ALL_COMMANDS_BIT;

            waits[wait_offset + j]       = handle.queue->timeline;
            wait_values[wait_offset + j] = handle.value;
            wait_stages[wait_offset + j] = legacy_pipeline_stages(pipeline_stage_to_vk(stage));
        }

        uint32_t wait_count = submits[i].wait_count;
        PFrame* frame       = submits[i].frame;
        if(submits[i].wait_acquire)
        {
            uint32_t wait_index     = wait_offset + wait_count++;
            PPipelineStage stage    = submits[i].acquire_stage;
            waits[wait_index]       = frame->sync->acquisitions[frame->slot].semaphore;
            wait_values[wait_index] = 0;
            wait_stages[wait_index] = stage != P_PIPELINE_STAGE_NONE
                                          ? legacy_pipeline_stages(pipeline_stage_to_vk(stage))
                                          : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }

        uint32_t signal_count = 1;
        signals[i * 2]        = queue->timeline;
        signal_values[i * 2]  = this_value;
        if(submits[i].signal_present)
        {
            signals[i * 2 + signal_count]       = frame->sync->render_finished_semaphores[frame->image_index];
            signal_values[i * 2 + signal_count] = 0;
            signal_count++;
        }

        timeline_infos[i] = (VkTimelineSemaphoreSubmitInfo) {
            .sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount   = wait_count,
            .pWaitSemaphoreValues      = wait_count > 0 ? &wait_values[wait_offset] : NULL,
            .signalSemaphoreValueCount = signal_count,
            .pSignalSemaphoreValues    = &signal_values[i * 2],
        };

        submit_infos[i] = (VkSubmitInfo) {
            .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext                = &timeline_infos[i],
            .waitSemaphoreCount   = wait_count,
            .pWaitSemaphores      = wait_count > 0 ? &waits[wait_offset] : NULL,
            .pWaitDstStageMask    = wait_count > 0 ? &wait_stages[wait_offset] : NULL,
            .commandBufferCount   = submits[i].cmd_count,
            .pCommandBuffers      = &buffers[cmd_offset],
            .signalSemaphoreCount = signal_count,
            .pSignalSemaphores    = &signals[i * 2],
        };

        cmd_offset += submits[i].cmd_count;
        wait_offset += wait_count;
    }

    // Batch consecutive submissions to the same queue and preserve submit order.
    VkResult result = VK_SUCCESS;
    uint32_t i      = 0;
    while(i < submit_count)
    {
        PDeviceQueue* queue = handles[i].queue;
        uint32_t end        = i + 1;
        while(end < submit_count && handles[end].queue == queue)
        {
            end++;
        }

        result = vkQueueSubmit(queue->queue, end - i, &submit_infos[i], VK_NULL_HANDLE);
        if(device_result(pigment, result) != PIGMENT_SUCCESS)
        {
            break;
        }

        atomic_store_explicit(&queue->submitted_value, handles[end - 1].value, memory_order_relaxed);
        for(uint32_t j = i; j < end; j++)
        {
            PSubmitHandle handle = handles[j];
            stamp_uses_submit(submits[j].cmds, submits[j].cmd_count, queue->slot, handle.value);
            if(handles_out != NULL)
            {
                handles_out[j] = handle;
            }

            PFrame* frame = submits[j].frame;
            if(frame != NULL)
            {
                frame->acquire_waited |= submits[j].wait_acquire;
                frame->present_ready |= submits[j].signal_present;
                atomic_store_explicit(&frame->renderer->per_slot_trackers[frame->slot].last_used[queue->slot], handle.value, memory_order_relaxed);
                atomic_store_explicit(&frame->swapchain->tracker.last_used[queue->slot], handle.value, memory_order_relaxed);
                atomic_store_explicit(&frame->renderer->tracker.last_used[queue->slot], handle.value, memory_order_relaxed);
            }
        }

        i = end;
    }

    status = device_result(pigment, result);
    if(status != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to batch submit command buffers (result: %d).", result);
    }

FREE:
    P_STACK_OR_HEAP_FREE(pigment, submit_infos);
    P_STACK_OR_HEAP_FREE(pigment, timeline_infos);
    P_STACK_OR_HEAP_FREE(pigment, buffers);
    P_STACK_OR_HEAP_FREE(pigment, signals);
    P_STACK_OR_HEAP_FREE(pigment, signal_values);
    P_STACK_OR_HEAP_FREE(pigment, waits);
    P_STACK_OR_HEAP_FREE(pigment, wait_values);
    P_STACK_OR_HEAP_FREE(pigment, wait_stages);
    P_STACK_OR_HEAP_FREE(pigment, handles);
    return status;
}

PBool pigment_submit_complete(Pigment* pigment, PSubmitHandle handle)
{
    if(pigment == NULL || handle.queue == NULL || handle.value == 0)
    {
        return P_TRUE;
    }

    if(handle.queue->timeline == VK_NULL_HANDLE)
    {
        return P_TRUE;
    }

    if(pigment_device_lost(pigment))
    {
        return P_FALSE;
    }

    uint64_t current = 0;
    VkResult result  = vkGetSemaphoreCounterValue(pigment->device->logical_device, handle.queue->timeline, &current);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        return P_FALSE;
    }

    return current >= handle.value;
}

PResult pigment_submit_wait(Pigment* pigment, PSubmitHandle handle)
{
    if(pigment == NULL || handle.queue == NULL || handle.value == 0)
    {
        return PIGMENT_SUCCESS;
    }

    if(handle.queue->timeline == VK_NULL_HANDLE)
    {
        return PIGMENT_SUCCESS;
    }

    VkSemaphoreWaitInfo wait_info = {
        .sType          = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores    = &handle.queue->timeline,
        .pValues        = &handle.value,
    };

    VkResult result = vkWaitSemaphores(pigment->device->logical_device, &wait_info, UINT64_MAX);
    PResult status  = device_result(pigment, result);
    if(status != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to wait for submit (result: %d).", result);
    }

    return status == PIGMENT_SUCCESS && pigment_device_lost(pigment) ? PIGMENT_ERROR_DEVICE_LOST : status;
}

static void retire_command_buffers(Pigment* pigment, void* resource)
{
    PCommandBuffer* first = resource;
    PCommandPool* pool    = first->source_pool;
    PCommandBuffer* tail  = first;
    for(PCommandBuffer* cmd = first; cmd != NULL; cmd = cmd->next_retired)
    {
        cmd_release_uses(pigment, cmd);
        tail = cmd;
    }

    // Only the pool's caller frees Vulkan buffers, under its host synchronization.
    PCommandBuffer* head = atomic_load_explicit(&pool->retired_buffers, memory_order_relaxed);
    do
    {
        tail->next_retired = head;
    }
    while(!atomic_compare_exchange_weak_explicit(&pool->retired_buffers, &head, first, memory_order_release, memory_order_relaxed));

    // Collection may already have freed the wrappers.
    release_command_pool(pigment, pool);
}

void pigment_destroy_command_buffers(Pigment* pigment, PCommandBuffer** cmds, uint32_t count)
{
    if(pigment == NULL || cmds == NULL || count == 0)
    {
        return;
    }

    uint32_t i = 0;
    while(i < count)
    {
        if(cmds[i] == NULL)
        {
            i++;
            continue;
        }

        PCommandBuffer* first = cmds[i++];
        PCommandBuffer* tail  = first;
        PCommandPool* pool    = first->source_pool;
        pigment_collect_command_pool(pigment, pool);
        pool_remove_buffer(pool, first);

        while(i < count)
        {
            PCommandBuffer* cmd = cmds[i];
            if(cmd == NULL || cmd == tail)
            {
                i++;
                continue;
            }

            if(cmd->source_pool != pool)
            {
                break;
            }

            pool_remove_buffer(pool, cmd);
            tail->next_retired = cmd;
            tail               = cmd;
            i++;
        }
        tail->next_retired = NULL;

        atomic_fetch_add_explicit(&pool->references, 1, memory_order_relaxed);
        pigment_defer_destroy(pigment, retire_command_buffers, first);
    }
}

void pigment_cmd_begin_label(Pigment* pigment, PCommandBuffer* cmd, const char* name)
{
    if(!debug_names_active(pigment) || cmd == NULL || name == NULL || vkCmdBeginDebugUtilsLabelEXT == NULL)
    {
        return;
    }
    VkDebugUtilsLabelEXT label = {
        .sType      = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
        .pLabelName = name,
    };
    vkCmdBeginDebugUtilsLabelEXT(cmd->buffer, &label);
}

void pigment_cmd_end_label(Pigment* pigment, PCommandBuffer* cmd)
{
    if(!debug_names_active(pigment) || cmd == NULL || vkCmdEndDebugUtilsLabelEXT == NULL)
    {
        return;
    }
    vkCmdEndDebugUtilsLabelEXT(cmd->buffer);
}

void pigment_cmd_insert_label(Pigment* pigment, PCommandBuffer* cmd, const char* name)
{
    if(!debug_names_active(pigment) || cmd == NULL || name == NULL || vkCmdInsertDebugUtilsLabelEXT == NULL)
    {
        return;
    }
    VkDebugUtilsLabelEXT label = {
        .sType      = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
        .pLabelName = name,
    };
    vkCmdInsertDebugUtilsLabelEXT(cmd->buffer, &label);
}

static VkCommandPool create_vk_command_pool(Pigment* pigment, uint32_t queue_family_index, VkCommandPoolCreateFlags flags)
{
    VkCommandPool command_pool = NULL;

    VkCommandPoolCreateInfo create_info = {
        .sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags            = flags,
        .queueFamilyIndex = queue_family_index,
    };

    VkResult result = vkCreateCommandPool(pigment->device->logical_device, &create_info, &pigment->vk_alloc, &command_pool);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create command pool! (result: %d).", result);
        return NULL;
    }

    return command_pool;
}

static VkCommandPoolCreateFlags pigment_flags_to_vk(PCommandPoolFlags flags)
{
    VkCommandPoolCreateFlags result = 0;
    if(flags & P_COMMAND_POOL_FLAG_TRANSIENT)
    {
        result |= VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    }
    if(flags & P_COMMAND_POOL_FLAG_RESET_BUFFER)
    {
        result |= VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    }
    return result;
}

static PResult pool_append_buffer(Pigment* pigment, PCommandPool* pool, PCommandBuffer* cmd)
{
    PResult res = P_ARRAY_RESERVE_OBJECT(pigment, pool->buffers, pool->buffer_count, pool->buffer_capacity, 1, PIGMENT_POOL_BUFFERS_INITIAL_CAPACITY);
    if(res != PIGMENT_SUCCESS)
    {
        return res;
    }
    pool->buffers[pool->buffer_count++] = cmd;
    return PIGMENT_SUCCESS;
}

static void pool_remove_buffer(PCommandPool* pool, PCommandBuffer* cmd)
{
    for(uint32_t i = 0; i < pool->buffer_count; i++)
    {
        if(pool->buffers[i] == cmd)
        {
            pool->buffers[i] = pool->buffers[--pool->buffer_count];
            return;
        }
    }
}

void pigment_cmd_use(Pigment* pigment, PCommandBuffer* cmd, PResourceTracker* tracker)
{
    if(pigment == NULL || cmd == NULL || tracker == NULL)
    {
        return;
    }
    if(cmd_track_use(pigment, cmd, tracker) != PIGMENT_SUCCESS)
    {
        cmd->recording_failed = P_TRUE;
        PLOG_ERROR(pigment, "pigment_cmd_use: failed to retain resource, recording cannot be submitted.");
    }
}

PResourceTracker* pigment_retain_resource(PResource resource)
{
    PResourceTracker* tracker = NULL;
    switch(resource.type)
    {
        case P_RESOURCE_TYPE_BUFFER:
            tracker = resource.buffer != NULL ? &resource.buffer->tracker : NULL;
            break;
        case P_RESOURCE_TYPE_IMAGE:
            tracker = resource.image != NULL ? resource.image->tracker : NULL;
            break;
        case P_RESOURCE_TYPE_SAMPLER:
            tracker = resource.sampler != NULL ? &resource.sampler->tracker : NULL;
            break;
        case P_RESOURCE_TYPE_PIPELINE:
            tracker = resource.pipeline != NULL ? &resource.pipeline->tracker : NULL;
            break;
        default:
            return NULL;
    }

    if(tracker != NULL)
    {
        resource_tracker_retain(tracker);
    }

    return tracker;
}

void pigment_release_resource(Pigment* pigment, PResourceTracker* tracker)
{
    if(pigment != NULL && tracker != NULL)
    {
        resource_tracker_release(pigment, tracker);
    }
}

void pigment_cmd_use_buffer(Pigment* pigment, PCommandBuffer* cmd, PBuffer* buffer)
{
    if(buffer == NULL)
    {
        return;
    }
    pigment_cmd_use(pigment, cmd, &buffer->tracker);
}

void pigment_cmd_use_image(Pigment* pigment, PCommandBuffer* cmd, PImage* image)
{
    if(image == NULL)
    {
        return;
    }
    pigment_cmd_use(pigment, cmd, image->tracker);
}

void pigment_cmd_use_sampler(Pigment* pigment, PCommandBuffer* cmd, PSampler* sampler)
{
    if(sampler == NULL)
    {
        return;
    }
    pigment_cmd_use(pigment, cmd, &sampler->tracker);
}

static PResult cmd_track_use(Pigment* pigment, PCommandBuffer* cmd, PResourceTracker* tracker)
{
    for(uint32_t i = 0; i < cmd->use_count; i++)
    {
        if(cmd->uses[i] == tracker)
        {
            return PIGMENT_SUCCESS;
        }
    }

    PResult res = P_ARRAY_RESERVE_OBJECT(pigment, cmd->uses, cmd->use_count, cmd->use_capacity, 1, PIGMENT_CMD_USES_INITIAL_CAPACITY);
    if(res != PIGMENT_SUCCESS)
    {
        return res;
    }

    resource_tracker_retain(tracker);
    cmd->uses[cmd->use_count++] = tracker;
    return PIGMENT_SUCCESS;
}

static void cmd_release_uses(Pigment* pigment, PCommandBuffer* cmd)
{
    for(uint32_t i = 0; i < cmd->use_count; i++)
    {
        resource_tracker_release(pigment, cmd->uses[i]);
    }

    cmd->use_count              = 0;
    cmd->recording_failed       = P_FALSE;
    cmd->render_pass_state      = P_RENDER_PASS_NONE;
    cmd->graphics_pipeline_type = P_PIPELINE_TYPE_NONE;
    cmd->graphics_pipeline      = NULL;
    cmd->graphics_shader_stages = 0;
}

void stamp_uses_submit(PCommandBuffer** cmds, uint32_t count, uint32_t queue_slot, uint64_t value)
{
    for(uint32_t i = 0; i < count; i++)
    {
        PCommandBuffer* cmd = cmds[i];
        for(uint32_t j = 0; j < cmd->use_count; j++)
        {
            _Atomic uint64_t* table = cmd->uses[j]->last_used;
            if(table == NULL)
            {
                continue;
            }
            _Atomic uint64_t* slot = &table[queue_slot];
            uint64_t old           = atomic_load_explicit(slot, memory_order_relaxed);
            while(old < value && !atomic_compare_exchange_weak_explicit(slot, &old, value, memory_order_release, memory_order_relaxed))
            {
                // retry
            }
        }
    }
}

PResult pigment_resource_tracker_init(Pigment* pigment, PResourceTracker* tracker)
{
    if(pigment == NULL || tracker == NULL || pigment->device == NULL || pigment->device->queue_count == 0)
    {
        return PIGMENT_ERROR;
    }

    if(tracker->last_used != NULL)
    {
        return PIGMENT_SUCCESS;
    }

    tracker->last_used = P_NEW_ARRAY_FOR_OBJECT(pigment, tracker->last_used, pigment->device->queue_count);
    if(tracker->last_used == NULL)
    {
        return PIGMENT_ERROR_OUT_OF_MEMORY;
    }

    tracker->deletion = create_tracker_deletion(pigment);
    if(tracker->deletion == NULL)
    {
        P_FREE(pigment, (void*) tracker->last_used);
        tracker->last_used = NULL;
        return PIGMENT_ERROR_OUT_OF_MEMORY;
    }

    atomic_init(&tracker->references, 1);
    atomic_init(&tracker->dependents, NULL);
    return PIGMENT_SUCCESS;
}

void pigment_resource_tracker_destroy(Pigment* pigment, PResourceTracker* tracker)
{
    if(pigment == NULL || tracker == NULL || tracker->last_used == NULL)
    {
        return;
    }

    P_FREE(pigment, tracker->deletion);
    tracker->deletion = NULL;
    P_FREE(pigment, (void*) tracker->last_used);
    tracker->last_used = NULL;
}

PBool resource_tracker_idle(Pigment* pigment, const PResourceTracker* tracker)
{
    if(pigment == NULL || tracker == NULL || pigment_device_lost(pigment) || atomic_load_explicit(&tracker->references, memory_order_acquire) != 1)
    {
        return P_FALSE;
    }

    for(uint32_t i = 0; i < pigment->device->queue_count; i++)
    {
        PSubmitHandle handle = {
            .queue = &pigment->device->queues[i],
            .value = atomic_load_explicit(&tracker->last_used[i], memory_order_relaxed),
        };

        if(!pigment_submit_complete(pigment, handle))
        {
            return P_FALSE;
        }
    }

    return P_TRUE;
}

PResult pigment_resource_tracker_wait(Pigment* pigment, const PResourceTracker* tracker)
{
    if(pigment == NULL || tracker == NULL || pigment->device == NULL || tracker->last_used == NULL)
    {
        return PIGMENT_SUCCESS;
    }

    PDevice* device = pigment->device;

    P_STACK_OR_HEAP(VkSemaphore, semaphores, device->queue_count);
    P_STACK_OR_HEAP(uint64_t, values, device->queue_count);
    if(semaphores == NULL || values == NULL)
    {
        P_STACK_OR_HEAP_FREE(pigment, semaphores);
        P_STACK_OR_HEAP_FREE(pigment, values);
        return PIGMENT_ERROR_OUT_OF_MEMORY;
    }

    uint32_t count = 0;
    for(uint32_t q = 0; q < device->queue_count; q++)
    {
        PDeviceQueue* queue = &device->queues[q];
        uint64_t value      = atomic_load_explicit(&tracker->last_used[queue->slot], memory_order_relaxed);
        if(value == 0 || queue->timeline == VK_NULL_HANDLE)
        {
            continue;
        }

        semaphores[count] = queue->timeline;
        values[count]     = value;
        count++;
    }

    VkResult result = VK_SUCCESS;
    if(count > 0)
    {
        VkSemaphoreWaitInfo wait_info = {
            .sType          = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = count,
            .pSemaphores    = semaphores,
            .pValues        = values,
        };

        result = vkWaitSemaphores(device->logical_device, &wait_info, UINT64_MAX);
    }

    P_STACK_OR_HEAP_FREE(pigment, semaphores);
    P_STACK_OR_HEAP_FREE(pigment, values);

    PResult status = device_result(pigment, result);
    if(status != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to wait for tracked submissions (result: %d).", result);
    }

    return status == PIGMENT_SUCCESS && pigment_device_lost(pigment) ? PIGMENT_ERROR_DEVICE_LOST : status;
}

PResourceTracker* pigment_create_resource_tracker(Pigment* pigment)
{
    if(pigment == NULL)
    {
        return NULL;
    }

    PResourceTracker* tracker = P_NEW_FOR_OBJECT(pigment, tracker);
    if(tracker == NULL)
    {
        return NULL;
    }
    tracker->last_used = NULL;

    if(pigment_resource_tracker_init(pigment, tracker) != PIGMENT_SUCCESS)
    {
        P_FREE(pigment, tracker);
        return NULL;
    }

    return tracker;
}

void pigment_destroy_resource_tracker(Pigment* pigment, PResourceTracker* tracker)
{
    if(pigment == NULL || tracker == NULL)
    {
        return;
    }

    if(atomic_load_explicit(&tracker->references, memory_order_acquire) == 0)
    {
        destroy_resource_tracker_immediate(pigment, tracker);
        return;
    }

    pigment_defer_destroy_tracked(pigment, destroy_resource_tracker_immediate, tracker, tracker);
}

static void destroy_resource_tracker_immediate(Pigment* pigment, void* resource)
{
    PResourceTracker* tracker = resource;
    pigment_resource_tracker_destroy(pigment, tracker);
    P_FREE(pigment, tracker);
}

VkCommandBuffer pigment_vk_command_buffer(PCommandBuffer* cmd)
{
    return (cmd != NULL) ? cmd->buffer : VK_NULL_HANDLE;
}

VkCommandPool pigment_vk_command_pool(PCommandPool* pool)
{
    return (pool != NULL) ? pool->pool : VK_NULL_HANDLE;
}
