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

#include "descriptor.h"

#include "deletion.h"
#include "image.h"

#include "internal.h"

#include <inttypes.h>

#define PIGMENT_DESCRIPTOR_POOL_INITIAL_CAPACITY 4

static void destroy_descriptor_pool_immediate(Pigment* pigment, void* resource);
static void destroy_descriptor_set_immediate(Pigment* pigment, void* resource);
static VkDescriptorType to_vk_descriptor_type(PDescriptorType type);
static VkDescriptorBindingFlags to_vk_binding_flags(PDescriptorBindingFlags flags);
static void pool_remove_set(PDescriptorPool* pool, PDescriptorSet* set);
static VkImageLayout resolve_image_layout(Pigment* pigment, PDescriptorType type, PImageDescriptorLayout override);

/**
 * @brief Prepare Vulkan bindings and layout creation parameters.
 */
static PBool prepare_layout_info(Pigment* pigment, const PDescriptorSetLayoutDesc* desc, VkDescriptorSetLayoutBinding* bindings, VkDescriptorBindingFlags* binding_flags, VkDescriptorSetLayoutBindingFlagsCreateInfo* flags_info, VkDescriptorSetLayoutCreateInfo* layout_info)
{
    PBool needs_update_after_bind = P_FALSE;
    for(uint32_t i = 0; i < desc->binding_count; i++)
    {
        const PDescriptorBinding* b = &desc->bindings[i];
        if((b->flags & P_DESCRIPTOR_BINDING_VARIABLE_COUNT_BIT) && !pigment->device->features[P_FEATURE_DESCRIPTOR_VARIABLE_COUNT])
        {
            PLOG_DEBUG(pigment, "Descriptor binding %u requests unsupported variable descriptor counts.", b->binding);
            return P_FALSE;
        }

        if((b->flags & P_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT) && !pigment->device->features[P_FEATURE_DESCRIPTOR_UPDATE_UNUSED_WHILE_PENDING])
        {
            PLOG_DEBUG(pigment, "Descriptor binding %u requests unsupported updates to unused descriptors while pending.", b->binding);
            return P_FALSE;
        }

        VkShaderStageFlags stages;
        if(!shader_stages_to_vk(pigment, b->stages, &stages))
        {
            return P_FALSE;
        }

        bindings[i] = (VkDescriptorSetLayoutBinding) {
            .binding         = b->binding,
            .descriptorType  = to_vk_descriptor_type(b->type),
            .descriptorCount = b->count,
            .stageFlags      = stages,
        };

        binding_flags[i] = to_vk_binding_flags(b->flags);
        if(b->flags & P_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT)
        {
            needs_update_after_bind = P_TRUE;
        }
    }

    *flags_info = (VkDescriptorSetLayoutBindingFlagsCreateInfo) {
        .sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount  = desc->binding_count,
        .pBindingFlags = binding_flags,
    };

    *layout_info = (VkDescriptorSetLayoutCreateInfo) {
        .sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = desc->binding_count,
        .pBindings    = bindings,
        .flags        = needs_update_after_bind ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0,
        .pNext        = flags_info,
    };

    return P_TRUE;
}

/**
 * @brief Query support for prepared Vulkan layout parameters.
 */
static PBool query_layout_support(Pigment* pigment, const VkDescriptorSetLayoutCreateInfo* layout_info)
{
    VkDescriptorSetLayoutSupport support = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT,
    };

    vkGetDescriptorSetLayoutSupport(pigment->device->logical_device, layout_info, &support);
    return support.supported ? P_TRUE : P_FALSE;
}

PBool pigment_descriptor_set_layout_supported(Pigment* pigment, const PDescriptorSetLayoutDesc* desc)
{
    if(pigment == NULL || desc == NULL || desc->binding_count == 0 || desc->bindings == NULL)
    {
        return P_FALSE;
    }

    VkDescriptorSetLayoutBinding* bindings  = P_NEW_ARRAY_FOR_COMMAND(pigment, bindings, desc->binding_count);
    VkDescriptorBindingFlags* binding_flags = P_NEW_ARRAY_FOR_COMMAND(pigment, binding_flags, desc->binding_count);
    PBool supported                         = P_FALSE;

    if(bindings == NULL || binding_flags == NULL)
    {
        goto FREE;
    }

    VkDescriptorSetLayoutBindingFlagsCreateInfo flags_info;
    VkDescriptorSetLayoutCreateInfo layout_info;
    if(!prepare_layout_info(pigment, desc, bindings, binding_flags, &flags_info, &layout_info))
    {
        goto FREE;
    }

    supported = query_layout_support(pigment, &layout_info);

FREE:
    P_FREE(pigment, bindings);
    P_FREE(pigment, binding_flags);
    return supported;
}

PDescriptorSetLayout* pigment_create_descriptor_set_layout(Pigment* pigment, const PDescriptorSetLayoutDesc* desc)
{
    if(pigment == NULL || desc == NULL || desc->binding_count == 0 || desc->bindings == NULL)
    {
        return NULL;
    }

    PDescriptorSetLayout* layout            = P_NEW_FOR_OBJECT(pigment, layout);
    VkDescriptorSetLayoutBinding* bindings  = P_NEW_ARRAY_FOR_COMMAND(pigment, bindings, desc->binding_count);
    VkDescriptorBindingFlags* binding_flags = P_NEW_ARRAY_FOR_COMMAND(pigment, binding_flags, desc->binding_count);

    if(layout == NULL || bindings == NULL || binding_flags == NULL)
    {
        goto ERROR;
    }

    VkDescriptorSetLayoutBindingFlagsCreateInfo flags_info;
    VkDescriptorSetLayoutCreateInfo layout_info;
    if(!prepare_layout_info(pigment, desc, bindings, binding_flags, &flags_info, &layout_info))
    {
        goto ERROR;
    }

    if(!query_layout_support(pigment, &layout_info))
    {
        VkPhysicalDeviceMaintenance3Properties maintenance = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES,
        };

        VkPhysicalDeviceProperties2 properties = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &maintenance,
        };

        vkGetPhysicalDeviceProperties2(pigment->device->physical_device, &properties);

        uint64_t total = 0;
        for(uint32_t i = 0; i < desc->binding_count; i++)
        {
            total += bindings[i].descriptorCount;
        }

        PLOG_ERROR(
            pigment,
            "Cannot create descriptor set layout '%s' on '%s': "
            "vkGetDescriptorSetLayoutSupport returned VK_FALSE. "
            "Layout has %llu total descriptors, %u bindings, flags=0x%x.",
            desc->name ? desc->name : "unnamed",
            properties.properties.deviceName,
            (unsigned long long) total,
            desc->binding_count,
            layout_info.flags
        );

        if(total > maintenance.maxPerSetDescriptors)
        {
            PLOG_ERROR(
                pigment,
                "The layout has %llu total descriptors, "
                "which exceeds maxPerSetDescriptors (%u). "
                "Creating this layout requires vkGetDescriptorSetLayoutSupport to return VK_TRUE.",
                (unsigned long long) total,
                maintenance.maxPerSetDescriptors
            );
        }

        goto ERROR;
    }

    VkResult result = vkCreateDescriptorSetLayout(pigment->device->logical_device, &layout_info, &pigment->vk_alloc, &layout->layout);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create descriptor set layout (result: %d).", result);
        goto ERROR;
    }

    set_object_name(pigment, VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, (uint64_t) layout->layout, desc->name);

    P_FREE(pigment, bindings);
    P_FREE(pigment, binding_flags);
    return layout;

ERROR:
    P_FREE(pigment, bindings);
    P_FREE(pigment, binding_flags);
    P_FREE(pigment, layout);
    return NULL;
}

void pigment_destroy_descriptor_set_layout(Pigment* pigment, PDescriptorSetLayout* layout)
{
    if(pigment == NULL || layout == NULL)
    {
        return;
    }

    vkDestroyDescriptorSetLayout(pigment->device->logical_device, layout->layout, &pigment->vk_alloc);
    P_FREE(pigment, layout);
}

PDescriptorPool* pigment_create_descriptor_pool(Pigment* pigment, const PDescriptorPoolDesc* desc)
{
    if(pigment == NULL || desc == NULL || desc->pool_size_count == 0 || desc->max_sets == 0)
    {
        return NULL;
    }

    PDescriptorPool* pool       = P_NEW_FOR_OBJECT(pigment, pool);
    VkDescriptorPoolSize* sizes = P_NEW_ARRAY_FOR_COMMAND(pigment, sizes, desc->pool_size_count);
    if(pool == NULL || sizes == NULL)
    {
        goto ERROR;
    }

    for(uint32_t i = 0; i < desc->pool_size_count; i++)
    {
        sizes[i] = (VkDescriptorPoolSize) {
            .type            = to_vk_descriptor_type(desc->pool_sizes[i].type),
            .descriptorCount = desc->pool_sizes[i].count,
        };
    }

    VkDescriptorPoolCreateFlags vk_flags = 0;
    if(desc->allow_update_after_bind)
    {
        vk_flags |= VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    }
    if(desc->allow_free_set)
    {
        vk_flags |= VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    }

    VkDescriptorPoolCreateInfo pool_info = {
        .sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .poolSizeCount = desc->pool_size_count,
        .pPoolSizes    = sizes,
        .maxSets       = desc->max_sets,
        .flags         = vk_flags,
    };

    VkResult result = vkCreateDescriptorPool(pigment->device->logical_device, &pool_info, &pigment->vk_alloc, &pool->pool);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create descriptor pool (result: %d).", result);
        goto ERROR;
    }

    if(pigment_resource_tracker_init(pigment, &pool->tracker) != PIGMENT_SUCCESS)
    {
        vkDestroyDescriptorPool(pigment->device->logical_device, pool->pool, &pigment->vk_alloc);
        goto ERROR;
    }

    pool->allow_free_set = desc->allow_free_set;

    set_object_name(pigment, VK_OBJECT_TYPE_DESCRIPTOR_POOL, (uint64_t) pool->pool, desc->name);

    P_FREE(pigment, sizes);
    return pool;

ERROR:
    P_FREE(pigment, sizes);
    P_FREE(pigment, pool);
    return NULL;
}

void pigment_destroy_descriptor_pool(Pigment* pigment, PDescriptorPool* pool)
{
    if(pigment == NULL || pool == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < pool->set_count; i++)
    {
        PDescriptorSet* set = pool->sets[i];
        pigment_defer_destroy_tracked(pigment, destroy_descriptor_set_immediate, set, &set->tracker);
    }
    pool->set_count = 0;
    pigment_defer_destroy_tracked(pigment, destroy_descriptor_pool_immediate, pool, &pool->tracker);
}

static void destroy_descriptor_pool_immediate(Pigment* pigment, void* resource)
{
    PDescriptorPool* pool = (PDescriptorPool*) resource;
    vkDestroyDescriptorPool(pigment->device->logical_device, pool->pool, &pigment->vk_alloc);
    pigment_resource_tracker_destroy(pigment, &pool->tracker);
    P_FREE(pigment, pool->sets);
    P_FREE(pigment, pool);
}

void pigment_reset_descriptor_pool(Pigment* pigment, PDescriptorPool* pool)
{
    if(pigment == NULL || pool == NULL)
    {
        return;
    }

    if(atomic_load_explicit(&pool->tracker.references, memory_order_acquire) != pool->set_count + 1)
    {
        PLOG_ERROR(pigment, "Cannot reset descriptor pool while set destruction is pending.");
        return;
    }

    for(uint32_t i = 0; i < pool->set_count; i++)
    {
        if(atomic_load_explicit(&pool->sets[i]->tracker.references, memory_order_acquire) != 1)
        {
            PLOG_ERROR(pigment, "Reset command buffers referencing descriptor sets before resetting their pool.");
            return;
        }
    }

    VkResult result = vkResetDescriptorPool(pigment->device->logical_device, pool->pool, 0);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to reset descriptor pool (result: %d).", result);
        return;
    }

    for(uint32_t i = 0; i < pool->set_count; i++)
    {
        pigment_resource_tracker_destroy(pigment, &pool->sets[i]->tracker);
        P_FREE(pigment, pool->sets[i]);
        resource_tracker_release(pigment, &pool->tracker);
    }
    pool->set_count = 0;
}

static void destroy_descriptor_set_immediate(Pigment* pigment, void* resource)
{
    PDescriptorSet* set   = resource;
    PDescriptorPool* pool = set->source_pool;
    if(pool->allow_free_set)
    {
        vkFreeDescriptorSets(pigment->device->logical_device, pool->pool, 1, &set->set);
    }
    pigment_resource_tracker_destroy(pigment, &set->tracker);
    P_FREE(pigment, set);
    resource_tracker_release(pigment, &pool->tracker);
}

void pigment_destroy_descriptor_sets(Pigment* pigment, PDescriptorSet** sets, uint32_t count)
{
    if(pigment == NULL || sets == NULL || count == 0 || sets[0] == NULL)
    {
        return;
    }

    PDescriptorPool* pool = sets[0]->source_pool;
    if(!pool->allow_free_set)
    {
        PLOG_ERROR(pigment, "Source pool was not created with allow_free_set.");
        return;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        if(sets[i] == NULL || sets[i]->source_pool != pool)
        {
            PLOG_ERROR(pigment, "pigment_destroy_descriptor_sets: all sets must come from the same pool.");
            return;
        }
    }

    for(uint32_t i = 0; i < count; i++)
    {
        pool_remove_set(pool, sets[i]);
        pigment_defer_destroy_tracked(pigment, destroy_descriptor_set_immediate, sets[i], &sets[i]->tracker);
    }
}

PResult pigment_create_descriptor_sets(Pigment* pigment, PDescriptorPool* pool, const PDescriptorSetAllocate* allocs, uint32_t count, PDescriptorSet** out_sets)
{
    if(pigment == NULL || pool == NULL || allocs == NULL || count == 0 || out_sets == NULL)
    {
        return PIGMENT_ERROR;
    }

    PResult status          = PIGMENT_ERROR;
    uint32_t temp_allocated = 0;
    PBool has_variable      = P_FALSE;

    P_STACK_OR_HEAP(VkDescriptorSetLayout, vk_layouts, count);
    P_STACK_OR_HEAP(uint32_t, variable_counts, count);
    P_STACK_OR_HEAP(VkDescriptorSet, vk_sets, count);
    P_STACK_OR_HEAP(PDescriptorSet*, temp_sets, count);
    if(vk_layouts == NULL || variable_counts == NULL || vk_sets == NULL || temp_sets == NULL)
    {
        status = PIGMENT_ERROR_OUT_OF_MEMORY;
        goto FREE;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        if(allocs[i].layout == NULL)
        {
            PLOG_ERROR(pigment, "pigment_create_descriptor_sets: allocs[%u].layout is NULL.", i);
            goto FREE;
        }
        vk_layouts[i]      = allocs[i].layout->layout;
        variable_counts[i] = allocs[i].variable_count;
        if(allocs[i].variable_count > 0)
        {
            if(!pigment->device->features[P_FEATURE_DESCRIPTOR_VARIABLE_COUNT])
            {
                PLOG_ERROR(pigment, "Variable descriptor counts are unsupported by the device.");
                goto FREE;
            }
            has_variable = P_TRUE;
        }

        temp_sets[i] = P_NEW_FOR_OBJECT(pigment, temp_sets[i]);
        if(temp_sets[i] == NULL)
        {
            status = PIGMENT_ERROR_OUT_OF_MEMORY;
            goto FREE;
        }

        if(pigment_resource_tracker_init(pigment, &temp_sets[i]->tracker) != PIGMENT_SUCCESS)
        {
            P_FREE(pigment, temp_sets[i]);
            temp_sets[i] = NULL;
            status       = PIGMENT_ERROR_OUT_OF_MEMORY;
            goto FREE;
        }
        temp_allocated++;
    }

    if((uint64_t) pool->set_count + count > UINT32_MAX / 2
       || P_ARRAY_RESERVE_OBJECT(pigment, pool->sets, pool->set_count, pool->set_capacity, count, PIGMENT_DESCRIPTOR_POOL_INITIAL_CAPACITY) != PIGMENT_SUCCESS)
    {
        status = PIGMENT_ERROR_OUT_OF_MEMORY;
        goto FREE;
    }

    VkDescriptorSetVariableDescriptorCountAllocateInfo variable_alloc_info = {
        .sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
        .descriptorSetCount = count,
        .pDescriptorCounts  = variable_counts,
    };

    VkDescriptorSetAllocateInfo alloc_info = {
        .sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool     = pool->pool,
        .descriptorSetCount = count,
        .pSetLayouts        = vk_layouts,
        .pNext              = has_variable ? &variable_alloc_info : NULL,
    };

    VkResult result = vkAllocateDescriptorSets(pigment->device->logical_device, &alloc_info, vk_sets);
    if((status = device_result(pigment, result)) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to allocate descriptor sets (count=%u, result: %d).", count, result);
        goto FREE;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        temp_sets[i]->set         = vk_sets[i];
        temp_sets[i]->source_pool = pool;
        set_object_name(pigment, VK_OBJECT_TYPE_DESCRIPTOR_SET, (uint64_t) vk_sets[i], allocs[i].name);

        pool->sets[pool->set_count++] = temp_sets[i];
        out_sets[i]                   = temp_sets[i];
    }

    for(uint32_t i = 0; i < count; i++)
    {
        resource_tracker_retain(&pool->tracker);
    }

    temp_allocated = 0;

    status = PIGMENT_SUCCESS;

FREE:
    if(status != PIGMENT_SUCCESS)
    {
        for(uint32_t i = 0; i < temp_allocated; i++)
        {
            pigment_resource_tracker_destroy(pigment, &temp_sets[i]->tracker);
            P_FREE(pigment, temp_sets[i]);
        }
    }
    P_STACK_OR_HEAP_FREE(pigment, temp_sets);
    P_STACK_OR_HEAP_FREE(pigment, vk_sets);
    P_STACK_OR_HEAP_FREE(pigment, variable_counts);
    P_STACK_OR_HEAP_FREE(pigment, vk_layouts);
    return status;
}

PBool pigment_descriptor_set_idle(Pigment* pigment, const PDescriptorSet* set)
{
    return set != NULL && resource_tracker_idle(pigment, &set->tracker);
}

PResult pigment_update_descriptors(Pigment* pigment, const PDescriptorWrite* writes, uint32_t write_count, const PDescriptorCopy* copies, uint32_t copy_count)
{
    if(pigment == NULL)
    {
        return PIGMENT_ERROR;
    }
    if(write_count == 0 && copy_count == 0)
    {
        return PIGMENT_SUCCESS;
    }
    if(write_count > 0 && writes == NULL)
    {
        return PIGMENT_ERROR;
    }
    if(copy_count > 0 && copies == NULL)
    {
        return PIGMENT_ERROR;
    }

    PResult result                        = PIGMENT_ERROR_OUT_OF_MEMORY;
    VkWriteDescriptorSet* vk_writes       = (write_count > 0) ? P_NEW_ARRAY_FOR_COMMAND(pigment, vk_writes, write_count) : NULL;
    VkDescriptorImageInfo** image_infos   = (write_count > 0) ? P_NEW_ARRAY_FOR_COMMAND(pigment, image_infos, write_count) : NULL;
    VkDescriptorBufferInfo** buffer_infos = (write_count > 0) ? P_NEW_ARRAY_FOR_COMMAND(pigment, buffer_infos, write_count) : NULL;
    VkCopyDescriptorSet* vk_copies        = (copy_count > 0) ? P_NEW_ARRAY_FOR_COMMAND(pigment, vk_copies, copy_count) : NULL;
    if((write_count > 0 && (vk_writes == NULL || image_infos == NULL || buffer_infos == NULL)) || (copy_count > 0 && vk_copies == NULL))
    {
        goto FREE;
    }

    for(uint32_t i = 0; i < write_count; i++)
    {
        const PDescriptorWrite* write = &writes[i];

        vk_writes[i] = (VkWriteDescriptorSet) {
            .sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet          = write->set->set,
            .dstBinding      = write->binding,
            .dstArrayElement = write->array_element,
            .descriptorType  = to_vk_descriptor_type(write->type),
            .descriptorCount = write->count,
        };

        switch(write->type)
        {
            case P_DESCRIPTOR_TYPE_SAMPLER:
            case P_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case P_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            case P_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                {
                    image_infos[i] = P_NEW_ARRAY_FOR_COMMAND(pigment, image_infos[i], write->count);
                    if(image_infos[i] == NULL)
                    {
                        goto FREE;
                    }

                    for(uint32_t j = 0; j < write->count; j++)
                    {
                        const PDescriptorImageInfo* info = &write->image_infos[j];
                        image_infos[i][j].sampler        = (info->sampler != NULL) ? info->sampler->sampler : VK_NULL_HANDLE;

                        VkImageView vk_view = VK_NULL_HANDLE;
                        if(info->view != NULL)
                        {
                            vk_view = info->view->view;
                        }
                        else if(info->image != NULL)
                        {
                            PImageView* view = image_get_or_create_view(pigment, info->image, &(PImageViewDesc) {0});
                            if(view == NULL)
                            {
                                goto FREE;
                            }
                            vk_view = view->view;
                        }

                        image_infos[i][j].imageView   = vk_view;
                        image_infos[i][j].imageLayout = resolve_image_layout(pigment, write->type, info->layout);
                    }

                    vk_writes[i].pImageInfo = image_infos[i];

                    break;
                }
            case P_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case P_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                {
                    buffer_infos[i] = P_NEW_ARRAY_FOR_COMMAND(pigment, buffer_infos[i], write->count);
                    if(buffer_infos[i] == NULL)
                    {
                        goto FREE;
                    }

                    for(uint32_t j = 0; j < write->count; j++)
                    {
                        const PDescriptorBufferInfo* info = &write->buffer_infos[j];
                        buffer_infos[i][j].buffer         = info->buffer->buffer;
                        buffer_infos[i][j].offset         = info->offset;
                        buffer_infos[i][j].range          = (info->range == 0) ? VK_WHOLE_SIZE : info->range;
                    }

                    vk_writes[i].pBufferInfo = buffer_infos[i];

                    break;
                }
        }
    }

    if(vk_copies != NULL)
    {
        for(uint32_t i = 0; i < copy_count; i++)
        {
            const PDescriptorCopy* copy = &copies[i];
            vk_copies[i]                = (VkCopyDescriptorSet) {
                .sType           = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
                .srcSet          = copy->src->set,
                .srcBinding      = copy->src_binding,
                .srcArrayElement = copy->src_array_element,
                .dstSet          = copy->dst->set,
                .dstBinding      = copy->dst_binding,
                .dstArrayElement = copy->dst_array_element,
                .descriptorCount = copy->count,
            };
        }
    }

    vkUpdateDescriptorSets(pigment->device->logical_device, write_count, vk_writes, copy_count, vk_copies);
    result = PIGMENT_SUCCESS;

FREE:
    if(image_infos != NULL)
    {
        for(uint32_t i = 0; i < write_count; i++)
        {
            P_FREE(pigment, image_infos[i]);
        }
        P_FREE(pigment, image_infos);
    }

    if(buffer_infos != NULL)
    {
        for(uint32_t i = 0; i < write_count; i++)
        {
            P_FREE(pigment, buffer_infos[i]);
        }
        P_FREE(pigment, buffer_infos);
    }
    P_FREE(pigment, vk_writes);
    P_FREE(pigment, vk_copies);
    return result;
}

void pigment_cmd_bind_descriptor_sets(Pigment* pigment, PCommandBuffer* cmd, PPipeline* pipeline, uint32_t first_set, PDescriptorSet* const* sets, uint32_t set_count, const uint32_t* dynamic_offsets, uint32_t dynamic_offset_count)
{
    if(pigment == NULL || cmd == NULL || pipeline == NULL || sets == NULL || set_count == 0)
    {
        return;
    }

    VkPipelineBindPoint bind_point = pipeline_bind_point_to_vk(pipeline->type);
    if(bind_point == VK_PIPELINE_BIND_POINT_MAX_ENUM)
    {
        PLOG_ERROR(pigment, "Cannot bind descriptor sets for a pipeline with an unsupported type.");
        return;
    }

    P_STACK_OR_HEAP(VkDescriptorSet, vk_sets, set_count);
    if(vk_sets == NULL)
    {
        return;
    }

    for(uint32_t i = 0; i < set_count; i++)
    {
        if(sets[i] == NULL)
        {
            P_STACK_OR_HEAP_FREE(pigment, vk_sets);
            return;
        }
        pigment_cmd_use(pigment, cmd, &sets[i]->tracker);
        vk_sets[i] = sets[i]->set;
    }

    vkCmdBindDescriptorSets(cmd->buffer, bind_point, pipeline->layout->layout, first_set, set_count, vk_sets, dynamic_offset_count, dynamic_offsets);

    P_STACK_OR_HEAP_FREE(pigment, vk_sets);
}

static VkDescriptorType to_vk_descriptor_type(PDescriptorType type)
{
    switch(type)
    {
        case P_DESCRIPTOR_TYPE_SAMPLER:
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        case P_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case P_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        case P_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case P_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case P_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    return VK_DESCRIPTOR_TYPE_MAX_ENUM;
}

static VkDescriptorBindingFlags to_vk_binding_flags(PDescriptorBindingFlags flags)
{
    VkDescriptorBindingFlags out = 0;
    if(flags & P_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT)
    {
        out |= VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    }
    if(flags & P_DESCRIPTOR_BINDING_VARIABLE_COUNT_BIT)
    {
        out |= VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
    }
    if(flags & P_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT)
    {
        out |= VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    }
    if(flags & P_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT)
    {
        out |= VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    }
    return out;
}

static void pool_remove_set(PDescriptorPool* pool, PDescriptorSet* set)
{
    for(uint32_t i = 0; i < pool->set_count; i++)
    {
        if(pool->sets[i] == set)
        {
            pool->sets[i] = pool->sets[--pool->set_count];
            return;
        }
    }
}

static VkImageLayout resolve_image_layout(Pigment* pigment, PDescriptorType type, PImageDescriptorLayout override)
{
    switch(override)
    {
        case P_IMAGE_DESCRIPTOR_LAYOUT_SHADER_READ_ONLY:
            return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case P_IMAGE_DESCRIPTOR_LAYOUT_GENERAL:
            return VK_IMAGE_LAYOUT_GENERAL;
        case P_IMAGE_DESCRIPTOR_LAYOUT_DEPTH_READ_ONLY:
            return pigment->device->capabilities.separate_depth_stencil_layouts ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL
                                                                   : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        case P_IMAGE_DESCRIPTOR_LAYOUT_DEPTH_STENCIL_READ_ONLY:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        case P_IMAGE_DESCRIPTOR_LAYOUT_AUTO:
        default:
            return (type == P_DESCRIPTOR_TYPE_STORAGE_IMAGE) ? VK_IMAGE_LAYOUT_GENERAL
                                                             : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
}

VkDescriptorSet pigment_vk_descriptor_set(PDescriptorSet* set)
{
    return (set != NULL) ? set->set : VK_NULL_HANDLE;
}

VkDescriptorSetLayout pigment_vk_descriptor_set_layout(PDescriptorSetLayout* layout)
{
    return (layout != NULL) ? layout->layout : VK_NULL_HANDLE;
}

VkDescriptorPool pigment_vk_descriptor_pool(PDescriptorPool* pool)
{
    return (pool != NULL) ? pool->pool : VK_NULL_HANDLE;
}
