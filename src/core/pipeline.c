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

#include "pipeline.h"

#include "deletion.h"

#include "internal.h"
#include "structs.h"

#include <math.h>

static PResult pipeline_build_from_desc(Pigment* pigment, const PPipelineDesc* desc, PPipelineBuild** out);
static void pipeline_build_destroy(Pigment* pigment, PPipelineBuild* build);
static VkShaderModule create_shader_module(Pigment* pigment, const void* code, uint32_t shader_size);
static PResult shader_stage_build_from_desc(Pigment* pigment, const PShaderStageDesc* desc, PShaderStageBuild* build, VkPipelineShaderStageCreateInfo* out_stage);
static void shader_stage_build_destroy(Pigment* pigment, PShaderStageBuild* build);
static VkPipelineVertexInputStateCreateInfo configure_vertex_input_state_create_info(const VkVertexInputBindingDescription* bindings, uint32_t binding_count, const VkVertexInputAttributeDescription* attributes, uint32_t attribute_count);
static VkPipelineInputAssemblyStateCreateInfo configure_input_assembly_state_create_info(PTopology topology, PBool primitive_restart);
static VkPipelineViewportStateCreateInfo configure_viewport_state_create_info(PBool dynamic_count, uint32_t count);
static PPipelineState resolve_pipeline_state(const PPipelineDesc* desc);
static VkPipelineRasterizationStateCreateInfo configure_rasterizer_state_create_info(const PPipelineDesc* desc, const PRasterizationState* raster);
static VkPipelineMultisampleStateCreateInfo configure_multisampling_state_create_info(PSampleCount sample_count, PBool sample_shading_enable, float min_sample_shading, PBool alpha_to_coverage);
static VkPipelineDepthStencilStateCreateInfo configure_depth_stencil_state_create_info(const PPipelineState* state);
static PBool validate_pipeline_states(Pigment* pigment, const PPipelineDesc* desc, uint32_t viewport_count);
static VkPipelineColorBlendAttachmentState configure_color_blend_attachment_state_create_info(const PBlendAttachmentDesc* desc);
static VkPipelineColorBlendStateCreateInfo configure_color_blend_state_create_info(VkPipelineColorBlendAttachmentState* attachments, uint32_t attachment_count, const float constants[4]);
static VkPipelineDynamicStateCreateInfo configure_dynamic_state_create_info(VkDynamicState* dynamic_states, uint32_t dynamic_states_size);
static void destroy_pipeline_immediate(Pigment* pigment, void* resource);
static void destroy_layout_immediate(Pigment* pigment, void* resource);
static PResult build_specialization(Pigment* pigment, const PSpecializationInfo* in, VkSpecializationMapEntry** out_entries, VkSpecializationInfo* out_info);

static PBool validate_shader_stage(Pigment* pigment, const PShaderStageDesc* shader, PShaderStageFlags allowed)
{
    uint32_t stage = (uint32_t) shader->stage;
    if(stage == 0 || (stage & (stage - 1)) != 0 || (stage & (uint32_t) allowed) != stage)
    {
        PLOG_ERROR(pigment, "Shader stage must be exactly one supported stage bit for this pipeline.");
        return P_FALSE;
    }

    if(shader->code == NULL || shader->code_size == 0 || shader->code_size % sizeof(uint32_t) != 0)
    {
        PLOG_ERROR(pigment, "Shader code must be non-NULL with a nonzero SPIR-V size divisible by 4.");
        return P_FALSE;
    }

    if(shader->entry_point != NULL && shader->entry_point[0] == '\0')
    {
        PLOG_ERROR(pigment, "Shader entry point must not be empty. Use NULL for the default main entry point.");
        return P_FALSE;
    }

    const PSpecializationInfo* spec = shader->specialization;
    if(spec != NULL && spec->entry_count > 0)
    {
        if(spec->entries == NULL || spec->data == NULL)
        {
            PLOG_ERROR(pigment, "Shader specialization entries and data must be non-NULL when entry_count is nonzero.");
            return P_FALSE;
        }

        for(uint32_t i = 0; i < spec->entry_count; i++)
        {
            const PSpecializationEntry* entry = &spec->entries[i];
            if(entry->size == 0 || entry->offset > spec->data_size || entry->size > spec->data_size - entry->offset)
            {
                PLOG_ERROR(pigment, "Shader specialization entry %u must describe a nonempty range within data_size.", i);
                return P_FALSE;
            }
        }
    }

    return P_TRUE;
}

static PBool validate_graphics_shader_stages(Pigment* pigment, const PPipelineDesc* desc)
{
    if(desc->stages == NULL || desc->stage_count == 0)
    {
        PLOG_ERROR(pigment, "Graphics pipeline requires a nonempty shader stage array.");
        return P_FALSE;
    }

    uint32_t seen = 0;
    for(uint32_t i = 0; i < desc->stage_count; i++)
    {
        const PShaderStageDesc* shader = &desc->stages[i];
        if(!validate_shader_stage(pigment, shader, P_SHADER_STAGE_ALL_GRAPHICS))
        {
            return P_FALSE;
        }

        if((seen & (uint32_t) shader->stage) != 0)
        {
            PLOG_ERROR(pigment, "Graphics pipeline shader stages must not contain duplicates.");
            return P_FALSE;
        }

        seen |= (uint32_t) shader->stage;
    }

    PBool vertex = (seen & P_SHADER_STAGE_VERTEX_BIT) != 0;
    PBool mesh   = (seen & P_SHADER_STAGE_MESH_BIT) != 0;
    PBool task   = (seen & P_SHADER_STAGE_TASK_BIT) != 0;
    if(vertex == mesh)
    {
        PLOG_ERROR(pigment, "Graphics pipeline requires exactly one VERTEX or MESH shader stage.");
        return P_FALSE;
    }

    if(mesh && !pigment->device->features[P_FEATURE_MESH_SHADER])
    {
        PLOG_ERROR(pigment, "Mesh shader requires P_FEATURE_MESH_SHADER.");
        return P_FALSE;
    }

    if(task && !mesh)
    {
        PLOG_ERROR(pigment, "Task shader requires a MESH shader stage.");
        return P_FALSE;
    }

    if(task && !pigment->device->features[P_FEATURE_TASK_SHADER])
    {
        PLOG_ERROR(pigment, "Task shader requires P_FEATURE_TASK_SHADER.");
        return P_FALSE;
    }

    if(mesh && (desc->vertex_binding_count != 0 || desc->vertex_attribute_count != 0 || desc->primitive_restart))
    {
        PLOG_ERROR(pigment, "Mesh pipelines require zero vertex input counts and disabled primitive restart.");
        return P_FALSE;
    }

    if(mesh && desc->view_mask != 0 && !pigment->device->features[P_FEATURE_MULTIVIEW_MESH_SHADER])
    {
        PLOG_ERROR(pigment, "Mesh multiview requires P_FEATURE_MULTIVIEW_MESH_SHADER.");
        return P_FALSE;
    }

    uint32_t max_mesh_views = pigment->device->mesh_limits.max_multiview_view_count;
    if(mesh && desc->view_mask != 0 && max_mesh_views < 32 && (desc->view_mask >> max_mesh_views) != 0)
    {
        PLOG_ERROR(pigment, "Mesh view mask exceeds max_mesh_multiview_view_count.");
        return P_FALSE;
    }

    return P_TRUE;
}

static PBool validate_depth_clamp(Pigment* pigment, const PPipelineDesc* desc)
{
    if(desc->depth_clamp && !pigment->device->features[P_FEATURE_DEPTH_CLAMP])
    {
        PLOG_ERROR(pigment, "Depth clamp requires P_FEATURE_DEPTH_CLAMP.");
        return P_FALSE;
    }

    return P_TRUE;
}

static PBool validate_primitive_restart(Pigment* pigment, const PPipelineDesc* desc)
{
    if(desc->primitive_restart
       && desc->topology != P_TOPOLOGY_LINE_STRIP
       && desc->topology != P_TOPOLOGY_TRIANGLE_STRIP
       && desc->topology != P_TOPOLOGY_TRIANGLE_FAN)
    {
        PLOG_ERROR(pigment, "Primitive restart requires LINE_STRIP, TRIANGLE_STRIP or TRIANGLE_FAN topology.");
        return P_FALSE;
    }

    return P_TRUE;
}

static PBool validate_sample_shading(Pigment* pigment, const PPipelineDesc* desc)
{
    if(!desc->sample_shading_enable)
    {
        return P_TRUE;
    }

    if(!(desc->min_sample_shading >= 0.0f && desc->min_sample_shading <= 1.0f))
    {
        PLOG_ERROR(pigment, "PPipelineDesc.min_sample_shading must be in [0, 1] when sample shading is enabled.");
        return P_FALSE;
    }

    if(!pigment->device->features[P_FEATURE_SAMPLE_RATE_SHADING])
    {
        PLOG_ERROR(pigment, "Sample shading requires P_FEATURE_SAMPLE_RATE_SHADING.");
        return P_FALSE;
    }

    return P_TRUE;
}

static PBool validate_blend_attachments(Pigment* pigment, const PPipelineDesc* desc)
{
    if(desc->color_format_count > 0 && desc->color_formats == NULL)
    {
        PLOG_ERROR(pigment, "PPipelineDesc.color_formats is NULL with nonzero color_format_count.");
        return P_FALSE;
    }

    if(desc->blend_attachments == NULL)
    {
        return P_TRUE;
    }

    for(uint32_t i = 0; i < desc->color_format_count; i++)
    {
        const PBlendAttachmentDesc* blend = &desc->blend_attachments[i];
        if(((uint32_t) blend->write_mask & ~(uint32_t) P_COLOR_COMPONENT_RGBA) != 0
           || (uint32_t) blend->src_color_factor >= P_BLEND_FACTOR_COUNT
           || (uint32_t) blend->dst_color_factor >= P_BLEND_FACTOR_COUNT
           || (uint32_t) blend->src_alpha_factor >= P_BLEND_FACTOR_COUNT
           || (uint32_t) blend->dst_alpha_factor >= P_BLEND_FACTOR_COUNT
           || (uint32_t) blend->color_op >= P_BLEND_OP_COUNT
           || (uint32_t) blend->alpha_op >= P_BLEND_OP_COUNT)
        {
            PLOG_ERROR(pigment, "Invalid blend state for color attachment %u.", i);
            return P_FALSE;
        }

        const PBlendAttachmentDesc* first = &desc->blend_attachments[0];
        if(i > 0 && !pigment->device->features[P_FEATURE_INDEPENDENT_BLEND]
           && ((blend->enable != 0) != (first->enable != 0)
               || blend->write_mask != first->write_mask
               || blend->src_color_factor != first->src_color_factor
               || blend->dst_color_factor != first->dst_color_factor
               || blend->color_op != first->color_op
               || blend->src_alpha_factor != first->src_alpha_factor
               || blend->dst_alpha_factor != first->dst_alpha_factor
               || blend->alpha_op != first->alpha_op))
        {
            PLOG_ERROR(pigment, "Different blend states across color attachments require P_FEATURE_INDEPENDENT_BLEND.");
            return P_FALSE;
        }
    }

    return P_TRUE;
}

static PResult pipeline_build_from_desc(Pigment* pigment, const PPipelineDesc* desc, PPipelineBuild** out)
{
    *out                  = NULL;
    PResult status        = PIGMENT_ERROR_OUT_OF_MEMORY;
    PPipelineBuild* build = P_NEW_FOR_OBJECT(pigment, build);
    if(build == NULL)
    {
        return PIGMENT_ERROR_OUT_OF_MEMORY;
    }

    build->shaders       = P_NEW_ARRAY_FOR_OBJECT(pigment, build->shaders, desc->stage_count);
    build->shader_stages = P_NEW_ARRAY_FOR_OBJECT(pigment, build->shader_stages, desc->stage_count);
    if(build->shaders == NULL || build->shader_stages == NULL)
    {
        goto ERROR;
    }

    build->state               = resolve_pipeline_state(desc);
    const PBool static_discard = build->state.rasterization.discard
                                 && !pigment->device->capabilities.extended_dynamic_state2;
    for(uint32_t i = 0; i < desc->stage_count; i++)
    {
        if(static_discard && desc->stages[i].stage == P_SHADER_STAGE_FRAGMENT_BIT)
        {
            continue;
        }

        const uint32_t index = build->shader_stage_count++;
        PResult result       = shader_stage_build_from_desc(pigment, &desc->stages[i], &build->shaders[index], &build->shader_stages[index]);
        if(result != PIGMENT_SUCCESS)
        {
            status = result;
            goto ERROR;
        }

        build->stage_flags |= desc->stages[i].stage;

        if(desc->stages[i].stage == P_SHADER_STAGE_VERTEX_BIT)
        {
            build->type = P_PIPELINE_TYPE_VERTEX;
        }
        else if(desc->stages[i].stage == P_SHADER_STAGE_MESH_BIT)
        {
            build->type = P_PIPELINE_TYPE_MESH;
        }
    }

    build->color_format_count = desc->color_format_count;
    if(desc->color_format_count > 0)
    {
        build->color_formats = P_NEW_ARRAY_FOR_OBJECT(pigment, build->color_formats, desc->color_format_count);
        if(build->color_formats == NULL)
        {
            goto ERROR;
        }
        for(uint32_t i = 0; i < desc->color_format_count; i++)
        {
            build->color_formats[i] = (VkFormat) desc->color_formats[i];
        }

        build->blend_attachment_count = desc->color_format_count;
        build->blend_attachments      = P_NEW_ARRAY_FOR_OBJECT(pigment, build->blend_attachments, desc->color_format_count);
        if(build->blend_attachments == NULL)
        {
            goto ERROR;
        }
        for(uint32_t i = 0; i < desc->color_format_count; i++)
        {
            PBlendAttachmentDesc blend  = desc->blend_attachments != NULL ? desc->blend_attachments[i] : pigment_blend_attachment(P_BLEND_MODE_OPAQUE);
            build->blend_attachments[i] = configure_color_blend_attachment_state_create_info(&blend);
        }
    }

    if(desc->vertex_binding_count > 0 && desc->vertex_bindings != NULL)
    {
        build->vk_vertex_bindings = P_NEW_ARRAY_FOR_OBJECT(pigment, build->vk_vertex_bindings, desc->vertex_binding_count);
        if(build->vk_vertex_bindings == NULL)
        {
            goto ERROR;
        }
        for(uint32_t i = 0; i < desc->vertex_binding_count; i++)
        {
            build->vk_vertex_bindings[i] = (VkVertexInputBindingDescription) {
                .binding   = desc->vertex_bindings[i].binding,
                .stride    = desc->vertex_bindings[i].stride,
                .inputRate = (desc->vertex_bindings[i].input_rate == P_VERTEX_INPUT_RATE_INSTANCE) ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
            };
        }
        build->vk_vertex_binding_count = desc->vertex_binding_count;
    }

    if(desc->vertex_attribute_count > 0 && desc->vertex_attributes != NULL)
    {
        build->vk_vertex_attributes = P_NEW_ARRAY_FOR_OBJECT(pigment, build->vk_vertex_attributes, desc->vertex_attribute_count);
        if(build->vk_vertex_attributes == NULL)
        {
            goto ERROR;
        }
        for(uint32_t i = 0; i < desc->vertex_attribute_count; i++)
        {
            build->vk_vertex_attributes[i] = (VkVertexInputAttributeDescription) {
                .location = desc->vertex_attributes[i].location,
                .binding  = desc->vertex_attributes[i].binding,
                .format   = (VkFormat) desc->vertex_attributes[i].format,
                .offset   = desc->vertex_attributes[i].offset,
            };
        }
        build->vk_vertex_attribute_count = desc->vertex_attribute_count;
    }

    if(build->type == P_PIPELINE_TYPE_VERTEX)
    {
        build->vertex_input   = configure_vertex_input_state_create_info(build->vk_vertex_bindings, build->vk_vertex_binding_count, build->vk_vertex_attributes, build->vk_vertex_attribute_count);
        build->input_assembly = configure_input_assembly_state_create_info(desc->topology, desc->primitive_restart);
    }

    const uint32_t viewport_count = desc->viewport_count != 0 ? desc->viewport_count : 1;
    if(!validate_pipeline_states(pigment, desc, viewport_count))
    {
        status = PIGMENT_ERROR;
        goto ERROR;
    }

    build->viewport      = configure_viewport_state_create_info(pigment->device->capabilities.extended_dynamic_state, viewport_count);
    build->rasterizer    = configure_rasterizer_state_create_info(desc, &build->state.rasterization);
    build->multisample   = configure_multisampling_state_create_info(desc->sample_count != 0 ? desc->sample_count : P_SAMPLE_COUNT_1, desc->sample_shading_enable, desc->min_sample_shading, desc->alpha_to_coverage);
    build->depth_stencil = configure_depth_stencil_state_create_info(&build->state);
    build->color_blend   = configure_color_blend_state_create_info(build->blend_attachments, build->blend_attachment_count, desc->blend_constants);

    VkDynamicState dynamic_states[18] = {
        pigment->device->capabilities.extended_dynamic_state ? VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT : VK_DYNAMIC_STATE_VIEWPORT,
        pigment->device->capabilities.extended_dynamic_state ? VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT : VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_LINE_WIDTH,
    };

    uint32_t dynamic_count = 6;
    if(pigment->device->capabilities.extended_dynamic_state)
    {
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_CULL_MODE;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_FRONT_FACE;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_STENCIL_OP;

        if(pigment->device->features[P_FEATURE_DEPTH_BOUNDS_TEST])
        {
            dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE;
            dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
        }
    }

    if(pigment->device->capabilities.extended_dynamic_state2)
    {
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE;
        dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
    }

    build->dynamic_state_count = dynamic_count;
    build->dynamic_state_list  = P_NEW_ARRAY_FOR_OBJECT(pigment, build->dynamic_state_list, dynamic_count);
    if(build->dynamic_state_list == NULL)
    {
        goto ERROR;
    }
    memcpy(build->dynamic_state_list, dynamic_states, dynamic_count * sizeof(*dynamic_states));
    build->dynamic = configure_dynamic_state_create_info(build->dynamic_state_list, build->dynamic_state_count);

    if(desc->layout == NULL)
    {
        PLOG_ERROR(pigment, "PPipelineDesc.layout is NULL.");
        status = PIGMENT_ERROR;
        goto ERROR;
    }
    build->layout = desc->layout;
    build->name   = desc->name;

    build->rendering = (VkPipelineRenderingCreateInfoKHR) {
        .sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .viewMask                = desc->view_mask,
        .colorAttachmentCount    = build->color_format_count,
        .pColorAttachmentFormats = build->color_formats,
        .depthAttachmentFormat   = format_has_depth(desc->depth_format) ? (VkFormat) desc->depth_format : VK_FORMAT_UNDEFINED,
        .stencilAttachmentFormat = format_has_stencil(desc->depth_format) ? (VkFormat) desc->depth_format : VK_FORMAT_UNDEFINED,
    };

    if(!pigment->device->features[P_FEATURE_DYNAMIC_RENDERING])
    {
        status = create_compatible_render_pass(pigment, build->color_format_count, build->color_formats, (VkFormat) desc->depth_format, build->multisample.rasterizationSamples, desc->view_mask, &build->compatible_render_pass);
        if(status != PIGMENT_SUCCESS)
        {
            goto ERROR;
        }
    }

    *out = build;
    return PIGMENT_SUCCESS;

ERROR:
    pipeline_build_destroy(pigment, build);
    return status;
}

static void pipeline_build_destroy(Pigment* pigment, PPipelineBuild* build)
{
    if(pigment == NULL || build == NULL)
    {
        return;
    }

    if(build->shaders != NULL)
    {
        for(uint32_t i = 0; i < build->shader_stage_count; i++)
        {
            shader_stage_build_destroy(pigment, &build->shaders[i]);
        }
    }

    if(build->compatible_render_pass != VK_NULL_HANDLE)
    {
        vkDestroyRenderPass(pigment->device->logical_device, build->compatible_render_pass, &pigment->vk_alloc);
    }
    P_FREE(pigment, build->color_formats);
    P_FREE(pigment, build->blend_attachments);
    P_FREE(pigment, build->dynamic_state_list);
    P_FREE(pigment, build->shaders);
    P_FREE(pigment, build->shader_stages);
    P_FREE(pigment, build->vk_vertex_bindings);
    P_FREE(pigment, build->vk_vertex_attributes);
    P_FREE(pigment, build);
}

static PResult build_specialization(Pigment* pigment, const PSpecializationInfo* in, VkSpecializationMapEntry** out_entries, VkSpecializationInfo* out_info)
{
    *out_entries = P_NEW_ARRAY_FOR_OBJECT(pigment, *out_entries, in->entry_count);
    if(*out_entries == NULL)
    {
        return PIGMENT_ERROR_OUT_OF_MEMORY;
    }

    for(uint32_t e = 0; e < in->entry_count; e++)
    {
        (*out_entries)[e] = (VkSpecializationMapEntry) {
            .constantID = in->entries[e].constant_id,
            .offset     = in->entries[e].offset,
            .size       = (size_t) in->entries[e].size,
        };
    }

    *out_info = (VkSpecializationInfo) {
        .mapEntryCount = in->entry_count,
        .pMapEntries   = *out_entries,
        .dataSize      = (size_t) in->data_size,
        .pData         = in->data,
    };

    return PIGMENT_SUCCESS;
}

PResult pigment_create_graphic_pipelines(Pigment* pigment, PPipelineCache* cache, const PPipelineDesc* descs, uint32_t count, PPipeline** out)
{
    if(pigment == NULL || descs == NULL || out == NULL || count == 0)
    {
        return PIGMENT_ERROR;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        if(descs[i].layout == NULL)
        {
            PLOG_ERROR(pigment, "PPipelineDesc.layout is NULL.");
            return PIGMENT_ERROR;
        }

        if(!validate_multiview(pigment, descs[i].view_mask)
           || !validate_graphics_shader_stages(pigment, &descs[i])
           || !validate_depth_clamp(pigment, &descs[i])
           || !validate_primitive_restart(pigment, &descs[i])
           || !validate_sample_shading(pigment, &descs[i])
           || !validate_blend_attachments(pigment, &descs[i]))
        {
            return PIGMENT_ERROR;
        }
    }

    PResult status               = PIGMENT_ERROR_OUT_OF_MEMORY;
    uint32_t builds_done         = 0;
    uint32_t temp_pipelines_done = 0;

    P_STACK_OR_HEAP(PPipelineBuild*, builds, count);
    P_STACK_OR_HEAP(VkGraphicsPipelineCreateInfo, pipeline_create_infos, count);
    P_STACK_OR_HEAP(VkPipeline, vk_pipelines, count);
    P_STACK_OR_HEAP(PPipeline*, temp_pipelines, count);
    if(builds == NULL || pipeline_create_infos == NULL || vk_pipelines == NULL || temp_pipelines == NULL)
    {
        goto FREE;
    }

    VkDevice device = pigment->device->logical_device;

    for(uint32_t i = 0; i < count; i++)
    {
        status = pipeline_build_from_desc(pigment, &descs[i], &builds[i]);
        if(status != PIGMENT_SUCCESS)
        {
            goto FREE;
        }
        builds_done++;

        status = PIGMENT_ERROR_OUT_OF_MEMORY;

        temp_pipelines[i] = P_NEW_FOR_OBJECT(pigment, temp_pipelines[i]);
        if(temp_pipelines[i] == NULL)
        {
            goto FREE;
        }

        if(pigment_resource_tracker_init(pigment, &temp_pipelines[i]->tracker) != PIGMENT_SUCCESS)
        {
            P_FREE(pigment, temp_pipelines[i]);
            temp_pipelines[i] = NULL;
            goto FREE;
        }

        temp_pipelines_done++;

        pipeline_create_infos[i] = (VkGraphicsPipelineCreateInfo) {
            .sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext               = builds[i]->compatible_render_pass == VK_NULL_HANDLE ? &builds[i]->rendering : NULL,
            .stageCount          = builds[i]->shader_stage_count,
            .pStages             = builds[i]->shader_stages,
            .pVertexInputState   = builds[i]->type == P_PIPELINE_TYPE_VERTEX ? &builds[i]->vertex_input : NULL,
            .pInputAssemblyState = builds[i]->type == P_PIPELINE_TYPE_VERTEX ? &builds[i]->input_assembly : NULL,
            .pViewportState      = &builds[i]->viewport,
            .pRasterizationState = &builds[i]->rasterizer,
            .pMultisampleState   = &builds[i]->multisample,
            .pDepthStencilState  = &builds[i]->depth_stencil,
            .pColorBlendState    = &builds[i]->color_blend,
            .pDynamicState       = &builds[i]->dynamic,
            .layout              = builds[i]->layout->layout,
            .renderPass          = builds[i]->compatible_render_pass,
            .basePipelineHandle  = VK_NULL_HANDLE,
        };
    }

    status                   = PIGMENT_ERROR_VULKAN;
    VkPipelineCache vk_cache = (cache != NULL) ? cache->cache : VK_NULL_HANDLE;
    VkResult result          = vkCreateGraphicsPipelines(device, vk_cache, count, pipeline_create_infos, &pigment->vk_alloc, vk_pipelines);
    if((status = device_result(pigment, result)) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create graphics pipelines! (result: %d).", result);
        for(uint32_t i = 0; i < count; i++)
        {
            if(vk_pipelines[i] != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(device, vk_pipelines[i], &pigment->vk_alloc);
            }
        }
        goto FREE;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        temp_pipelines[i]->pipeline    = vk_pipelines[i];
        temp_pipelines[i]->layout      = builds[i]->layout;
        temp_pipelines[i]->type        = builds[i]->type;
        temp_pipelines[i]->stage_flags = builds[i]->stage_flags;
        temp_pipelines[i]->state       = builds[i]->state;
        out[i]                         = temp_pipelines[i];

        set_object_name(pigment, VK_OBJECT_TYPE_PIPELINE, (uint64_t) vk_pipelines[i], builds[i]->name);
    }

    temp_pipelines_done = 0;
    status              = PIGMENT_SUCCESS;

FREE:
    if(status != PIGMENT_SUCCESS)
    {
        for(uint32_t i = 0; i < temp_pipelines_done; i++)
        {
            pigment_resource_tracker_destroy(pigment, &temp_pipelines[i]->tracker);
            P_FREE(pigment, temp_pipelines[i]);
        }
    }
    for(uint32_t i = 0; i < builds_done; i++)
    {
        pipeline_build_destroy(pigment, builds[i]);
    }
    P_STACK_OR_HEAP_FREE(pigment, temp_pipelines);
    P_STACK_OR_HEAP_FREE(pigment, vk_pipelines);
    P_STACK_OR_HEAP_FREE(pigment, pipeline_create_infos);
    P_STACK_OR_HEAP_FREE(pigment, builds);

    return status;
}

PResult pigment_create_compute_pipelines(Pigment* pigment, PPipelineCache* cache, const PComputePipelineDesc* descs, uint32_t count, PPipeline** out)
{
    if(pigment == NULL || descs == NULL || out == NULL || count == 0)
    {
        return PIGMENT_ERROR;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        if(descs[i].layout == NULL)
        {
            PLOG_ERROR(pigment, "PComputePipelineDesc.layout is NULL.");
            return PIGMENT_ERROR;
        }

        if(!validate_shader_stage(pigment, &descs[i].shader, P_SHADER_STAGE_COMPUTE_BIT))
        {
            return PIGMENT_ERROR;
        }
    }

    PResult status               = PIGMENT_ERROR_OUT_OF_MEMORY;
    uint32_t shaders_done        = 0;
    uint32_t temp_pipelines_done = 0;

    P_STACK_OR_HEAP(PShaderStageBuild, shaders, count);
    P_STACK_OR_HEAP(VkComputePipelineCreateInfo, pipeline_create_infos, count);
    P_STACK_OR_HEAP(VkPipeline, vk_pipelines, count);
    P_STACK_OR_HEAP(PPipeline*, temp_pipelines, count);

    if(shaders == NULL || pipeline_create_infos == NULL || vk_pipelines == NULL || temp_pipelines == NULL)
    {
        goto FREE;
    }

    VkDevice device = pigment->device->logical_device;

    for(uint32_t i = 0; i < count; i++)
    {
        const PComputePipelineDesc* desc = &descs[i];

        pipeline_create_infos[i] = (VkComputePipelineCreateInfo) {
            .sType              = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .layout             = desc->layout->layout,
            .basePipelineHandle = VK_NULL_HANDLE,
            .basePipelineIndex  = -1,
        };

        shaders[i] = (PShaderStageBuild) {0};
        shaders_done++;

        status = shader_stage_build_from_desc(pigment, &desc->shader, &shaders[i], &pipeline_create_infos[i].stage);
        if(status != PIGMENT_SUCCESS)
        {
            goto FREE;
        }

        status            = PIGMENT_ERROR_OUT_OF_MEMORY;
        temp_pipelines[i] = P_NEW_FOR_OBJECT(pigment, temp_pipelines[i]);
        if(temp_pipelines[i] == NULL)
        {
            goto FREE;
        }

        if(pigment_resource_tracker_init(pigment, &temp_pipelines[i]->tracker) != PIGMENT_SUCCESS)
        {
            P_FREE(pigment, temp_pipelines[i]);
            temp_pipelines[i] = NULL;
            goto FREE;
        }
        temp_pipelines_done++;
    }

    status                   = PIGMENT_ERROR_VULKAN;
    VkPipelineCache vk_cache = (cache != NULL) ? cache->cache : VK_NULL_HANDLE;
    VkResult result          = vkCreateComputePipelines(device, vk_cache, count, pipeline_create_infos, &pigment->vk_alloc, vk_pipelines);
    if((status = device_result(pigment, result)) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create compute pipelines! (result: %d).", result);
        for(uint32_t i = 0; i < count; i++)
        {
            if(vk_pipelines[i] != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(device, vk_pipelines[i], &pigment->vk_alloc);
            }
        }
        goto FREE;
    }

    for(uint32_t i = 0; i < count; i++)
    {
        temp_pipelines[i]->pipeline    = vk_pipelines[i];
        temp_pipelines[i]->layout      = descs[i].layout;
        temp_pipelines[i]->type        = P_PIPELINE_TYPE_COMPUTE;
        temp_pipelines[i]->stage_flags = P_SHADER_STAGE_COMPUTE_BIT;
        out[i]                         = temp_pipelines[i];

        set_object_name(pigment, VK_OBJECT_TYPE_PIPELINE, (uint64_t) vk_pipelines[i], descs[i].name);
    }

    temp_pipelines_done = 0;
    status              = PIGMENT_SUCCESS;

FREE:
    if(status != PIGMENT_SUCCESS)
    {
        for(uint32_t i = 0; i < temp_pipelines_done; i++)
        {
            if(temp_pipelines[i] != NULL)
            {
                pigment_resource_tracker_destroy(pigment, &temp_pipelines[i]->tracker);
                P_FREE(pigment, temp_pipelines[i]);
            }
        }
    }

    for(uint32_t i = 0; i < shaders_done; i++)
    {
        shader_stage_build_destroy(pigment, &shaders[i]);
    }

    P_STACK_OR_HEAP_FREE(pigment, temp_pipelines);
    P_STACK_OR_HEAP_FREE(pigment, vk_pipelines);
    P_STACK_OR_HEAP_FREE(pigment, pipeline_create_infos);
    P_STACK_OR_HEAP_FREE(pigment, shaders);

    return status;
}

void pigment_destroy_pipeline(Pigment* pigment, PPipeline* pipeline)
{
    if(pigment == NULL || pipeline == NULL)
    {
        return;
    }

    pigment_defer_destroy_tracked(pigment, destroy_pipeline_immediate, pipeline, &pipeline->tracker);
}

static void destroy_pipeline_immediate(Pigment* pigment, void* resource)
{
    PPipeline* pipeline = (PPipeline*) resource;
    if(pipeline->pipeline != VK_NULL_HANDLE)
    {
        vkDestroyPipeline(pigment->device->logical_device, pipeline->pipeline, &pigment->vk_alloc);
    }
    pigment_resource_tracker_destroy(pigment, &pipeline->tracker);
    P_FREE(pigment, pipeline);
}

VkPipelineBindPoint pipeline_bind_point_to_vk(PPipelineType type)
{
    switch(type)
    {
        case P_PIPELINE_TYPE_VERTEX:
        case P_PIPELINE_TYPE_MESH:
            return VK_PIPELINE_BIND_POINT_GRAPHICS;
        case P_PIPELINE_TYPE_COMPUTE:
            return VK_PIPELINE_BIND_POINT_COMPUTE;
        default:
            return VK_PIPELINE_BIND_POINT_MAX_ENUM;
    }
}

void pigment_bind_pipeline(Pigment* pigment, PCommandBuffer* cmd, PPipeline* pipeline)
{
    if(pigment == NULL || cmd == NULL || pipeline == NULL)
    {
        return;
    }

    VkPipelineBindPoint bind_point = pipeline_bind_point_to_vk(pipeline->type);
    if(bind_point == VK_PIPELINE_BIND_POINT_MAX_ENUM)
    {
        PLOG_ERROR(pigment, "Cannot bind a pipeline with an unsupported type.");
        return;
    }

    pigment_cmd_use(pigment, cmd, &pipeline->tracker);
    if(cmd->recording_failed)
    {
        return;
    }

    vkCmdBindPipeline(cmd->buffer, bind_point, pipeline->pipeline);

    if(bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS)
    {
        return;
    }

    cmd->graphics_pipeline_type = pipeline->type;
    cmd->graphics_shader_stages = pipeline->stage_flags;
    cmd->graphics_pipeline      = pipeline;

    const PRasterizationState* raster = &pipeline->state.rasterization;
    const PDepthState* depth          = &pipeline->state.depth;
    const PStencilState* stencil      = &pipeline->state.stencil;
    const PDepthBoundsState* bounds   = &pipeline->state.depth_bounds;
    if(raster->discard && !pigment->device->capabilities.extended_dynamic_state2)
    {
        return;
    }

    vkCmdSetLineWidth(cmd->buffer, 1.0f);
    if(pigment->device->capabilities.extended_dynamic_state)
    {
        vkCmdSetCullMode(cmd->buffer, (VkCullModeFlags) raster->cull_mode);
        vkCmdSetFrontFace(cmd->buffer, (VkFrontFace) raster->front_face);
        vkCmdSetDepthTestEnable(cmd->buffer, depth->test ? VK_TRUE : VK_FALSE);
        vkCmdSetDepthWriteEnable(cmd->buffer, depth->write ? VK_TRUE : VK_FALSE);
        vkCmdSetDepthCompareOp(cmd->buffer, (VkCompareOp) depth->compare_op);
        vkCmdSetStencilTestEnable(cmd->buffer, stencil->test ? VK_TRUE : VK_FALSE);
        vkCmdSetStencilOp(cmd->buffer, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp) stencil->front.fail_op, (VkStencilOp) stencil->front.pass_op, (VkStencilOp) stencil->front.depth_fail_op, (VkCompareOp) stencil->front.compare_op);
        vkCmdSetStencilOp(cmd->buffer, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp) stencil->back.fail_op, (VkStencilOp) stencil->back.pass_op, (VkStencilOp) stencil->back.depth_fail_op, (VkCompareOp) stencil->back.compare_op);
        if(pigment->device->features[P_FEATURE_DEPTH_BOUNDS_TEST])
        {
            vkCmdSetDepthBoundsTestEnable(cmd->buffer, bounds->enable ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthBounds(cmd->buffer, bounds->min, bounds->max);
        }
    }
    if(pipeline->state.stencil_configured)
    {
        vkCmdSetStencilCompareMask(cmd->buffer, VK_STENCIL_FACE_FRONT_BIT, stencil->front.compare_mask);
        vkCmdSetStencilCompareMask(cmd->buffer, VK_STENCIL_FACE_BACK_BIT, stencil->back.compare_mask);
        vkCmdSetStencilWriteMask(cmd->buffer, VK_STENCIL_FACE_FRONT_BIT, stencil->front.write_mask);
        vkCmdSetStencilWriteMask(cmd->buffer, VK_STENCIL_FACE_BACK_BIT, stencil->back.write_mask);
        vkCmdSetStencilReference(cmd->buffer, VK_STENCIL_FACE_FRONT_BIT, stencil->front.reference);
        vkCmdSetStencilReference(cmd->buffer, VK_STENCIL_FACE_BACK_BIT, stencil->back.reference);
    }
    if(pigment->device->capabilities.extended_dynamic_state2)
    {
        vkCmdSetDepthBiasEnable(cmd->buffer, raster->depth_bias.enable ? VK_TRUE : VK_FALSE);
        if(raster->depth_bias.enable)
        {
            vkCmdSetDepthBias(cmd->buffer, raster->depth_bias.constant, raster->depth_bias.clamp, raster->depth_bias.slope);
        }
        vkCmdSetRasterizerDiscardEnable(cmd->buffer, raster->discard ? VK_TRUE : VK_FALSE);
    }
}

static VkShaderModule create_shader_module(Pigment* pigment, const void* code, uint32_t shader_size)
{
    VkShaderModule shader_module;

    VkShaderModuleCreateInfo create_info = {
        .sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = shader_size,
        .pCode    = (const uint32_t*) code
    };

    if(vkCreateShaderModule(pigment->device->logical_device, &create_info, &pigment->vk_alloc, &shader_module) != VK_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create shader module!");
        return NULL;
    }

    return shader_module;
}

static PResult shader_stage_build_from_desc(Pigment* pigment, const PShaderStageDesc* desc, PShaderStageBuild* build, VkPipelineShaderStageCreateInfo* out_stage)
{
    build->module = create_shader_module(pigment, desc->code, desc->code_size);
    if(build->module == VK_NULL_HANDLE)
    {
        return PIGMENT_ERROR_VULKAN;
    }

    *out_stage = (VkPipelineShaderStageCreateInfo) {
        .sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage  = (VkShaderStageFlagBits) desc->stage,
        .module = build->module,
        .pName  = desc->entry_point != NULL ? desc->entry_point : "main",
    };

    if(desc->specialization != NULL && desc->specialization->entry_count > 0)
    {
        if(build_specialization(pigment, desc->specialization, &build->spec_entries, &build->spec_info) != PIGMENT_SUCCESS)
        {
            return PIGMENT_ERROR_OUT_OF_MEMORY;
        }
        out_stage->pSpecializationInfo = &build->spec_info;
    }

    return PIGMENT_SUCCESS;
}

static void shader_stage_build_destroy(Pigment* pigment, PShaderStageBuild* build)
{
    if(build->module != VK_NULL_HANDLE)
    {
        vkDestroyShaderModule(pigment->device->logical_device, build->module, &pigment->vk_alloc);
    }
    P_FREE(pigment, build->spec_entries);
}

static VkPipelineVertexInputStateCreateInfo configure_vertex_input_state_create_info(const VkVertexInputBindingDescription* bindings, uint32_t binding_count, const VkVertexInputAttributeDescription* attributes, uint32_t attribute_count)
{
    VkPipelineVertexInputStateCreateInfo vertex_input_state_create_info = {
        .sType                           = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount   = binding_count,
        .pVertexBindingDescriptions      = bindings,
        .vertexAttributeDescriptionCount = attribute_count,
        .pVertexAttributeDescriptions    = attributes,
    };

    return vertex_input_state_create_info;
}

static VkPipelineInputAssemblyStateCreateInfo configure_input_assembly_state_create_info(PTopology topology, PBool primitive_restart)
{
    VkPipelineInputAssemblyStateCreateInfo input_assembly_state_create_info = {
        .sType                  = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology               = (VkPrimitiveTopology) topology,
        .primitiveRestartEnable = primitive_restart ? VK_TRUE : VK_FALSE,
    };

    return input_assembly_state_create_info;
}

static VkPipelineViewportStateCreateInfo configure_viewport_state_create_info(PBool dynamic_count, uint32_t count)
{
    VkPipelineViewportStateCreateInfo viewport_state_create_info = {
        .sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = dynamic_count ? 0 : count,
        .scissorCount  = dynamic_count ? 0 : count,
    };

    return viewport_state_create_info;
}

static PPipelineState resolve_pipeline_state(const PPipelineDesc* desc)
{
    const PDepthState depth = {
        .test       = P_TRUE,
        .write      = desc->disable_depth_write ? P_FALSE : P_TRUE,
        .compare_op = P_COMPARE_OP_GREATER,
    };

    const PStencilState stencil = {
        .front.compare_op = P_COMPARE_OP_ALWAYS,
        .back.compare_op  = P_COMPARE_OP_ALWAYS,
    };

    const PRasterizationState raster = {
        .cull_mode  = P_CULL_MODE_BACK,
        .front_face = P_FRONT_FACE_COUNTER_CLOCKWISE,
    };

    return (PPipelineState) {
        .depth              = desc->depth_state != NULL ? *desc->depth_state : depth,
        .stencil            = desc->stencil != NULL ? *desc->stencil : stencil,
        .depth_bounds       = desc->depth_bounds != NULL && desc->depth_bounds->enable ? *desc->depth_bounds : (PDepthBoundsState) {.max = 1.0f},
        .rasterization      = desc->rasterization != NULL ? *desc->rasterization : raster,
        .stencil_configured = desc->stencil != NULL,
    };
}

static VkPipelineRasterizationStateCreateInfo configure_rasterizer_state_create_info(const PPipelineDesc* desc, const PRasterizationState* raster)
{
    return (VkPipelineRasterizationStateCreateInfo) {
        .sType                   = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable        = desc->depth_clamp ? VK_TRUE : VK_FALSE,
        .rasterizerDiscardEnable = raster->discard ? VK_TRUE : VK_FALSE,
        .polygonMode             = (VkPolygonMode) desc->polygon_mode,
        .lineWidth               = 1.0f,
        .cullMode                = (VkCullModeFlags) raster->cull_mode,
        .frontFace               = (VkFrontFace) raster->front_face,
        .depthBiasEnable         = raster->depth_bias.enable ? VK_TRUE : VK_FALSE,
        .depthBiasConstantFactor = raster->depth_bias.enable ? raster->depth_bias.constant : 0.0f,
        .depthBiasClamp          = raster->depth_bias.enable ? raster->depth_bias.clamp : 0.0f,
        .depthBiasSlopeFactor    = raster->depth_bias.enable ? raster->depth_bias.slope : 0.0f,
    };
}

static VkPipelineMultisampleStateCreateInfo configure_multisampling_state_create_info(PSampleCount sample_count, PBool sample_shading_enable, float min_sample_shading, PBool alpha_to_coverage)
{
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    switch(sample_count)
    {
        case P_SAMPLE_COUNT_1:
            samples = VK_SAMPLE_COUNT_1_BIT;
            break;
        case P_SAMPLE_COUNT_2:
            samples = VK_SAMPLE_COUNT_2_BIT;
            break;
        case P_SAMPLE_COUNT_4:
            samples = VK_SAMPLE_COUNT_4_BIT;
            break;
        case P_SAMPLE_COUNT_8:
            samples = VK_SAMPLE_COUNT_8_BIT;
            break;
        case P_SAMPLE_COUNT_16:
            samples = VK_SAMPLE_COUNT_16_BIT;
            break;
        case P_SAMPLE_COUNT_32:
            samples = VK_SAMPLE_COUNT_32_BIT;
            break;
        case P_SAMPLE_COUNT_64:
            samples = VK_SAMPLE_COUNT_64_BIT;
            break;
    }

    VkPipelineMultisampleStateCreateInfo multisampling_state_create_info = {
        .sType                 = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples  = samples,
        .sampleShadingEnable   = sample_shading_enable ? VK_TRUE : VK_FALSE,
        .minSampleShading      = sample_shading_enable ? min_sample_shading : 0.0f,
        .alphaToCoverageEnable = alpha_to_coverage ? VK_TRUE : VK_FALSE,
    };

    return multisampling_state_create_info;
}

static VkStencilOpState configure_stencil_face(const PStencilFaceState* face)
{
    return (VkStencilOpState) {
        .failOp      = (VkStencilOp) face->fail_op,
        .passOp      = (VkStencilOp) face->pass_op,
        .depthFailOp = (VkStencilOp) face->depth_fail_op,
        .compareOp   = (VkCompareOp) face->compare_op,
        .compareMask = face->compare_mask,
        .writeMask   = face->write_mask,
        .reference   = face->reference,
    };
}

static VkPipelineDepthStencilStateCreateInfo configure_depth_stencil_state_create_info(const PPipelineState* state)
{
    const PDepthState* depth        = &state->depth;
    const PStencilState* stencil    = &state->stencil;
    const PDepthBoundsState* bounds = &state->depth_bounds;

    return (VkPipelineDepthStencilStateCreateInfo) {
        .sType                 = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable       = depth->test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable      = depth->write ? VK_TRUE : VK_FALSE,
        .depthCompareOp        = (VkCompareOp) depth->compare_op,
        .depthBoundsTestEnable = bounds->enable ? VK_TRUE : VK_FALSE,
        .stencilTestEnable     = stencil->test ? VK_TRUE : VK_FALSE,
        .front                 = configure_stencil_face(&stencil->front),
        .back                  = configure_stencil_face(&stencil->back),
        .minDepthBounds        = bounds->min,
        .maxDepthBounds        = bounds->max,
    };
}

static PBool valid_stencil_face(const PStencilFaceState* face)
{
    return (uint32_t) face->fail_op <= P_STENCIL_OP_DECREMENT_AND_WRAP
           && (uint32_t) face->pass_op <= P_STENCIL_OP_DECREMENT_AND_WRAP
           && (uint32_t) face->depth_fail_op <= P_STENCIL_OP_DECREMENT_AND_WRAP
           && (uint32_t) face->compare_op <= P_COMPARE_OP_ALWAYS;
}

static PBool validate_pipeline_states(Pigment* pigment, const PPipelineDesc* desc, uint32_t viewport_count)
{
    const PDevice* device = pigment->device;
    if(viewport_count > device->max_viewports || (viewport_count > 1 && !device->features[P_FEATURE_MULTI_VIEWPORT]))
    {
        PLOG_ERROR(pigment, "Unsupported pipeline viewport count %u.", viewport_count);
        return P_FALSE;
    }

    if(desc->depth_state != NULL && (uint32_t) desc->depth_state->compare_op > P_COMPARE_OP_ALWAYS)
    {
        PLOG_ERROR(pigment, "Invalid pipeline depth comparison operation.");
        return P_FALSE;
    }

    const PDepthBoundsState* bounds = desc->depth_bounds;
    if(bounds != NULL && bounds->enable
       && (!device->features[P_FEATURE_DEPTH_BOUNDS_TEST] || !(bounds->min >= 0.0f && bounds->min <= bounds->max && bounds->max <= 1.0f)))
    {
        PLOG_ERROR(pigment, "Invalid or unsupported pipeline depth bounds.");
        return P_FALSE;
    }

    if(desc->stencil != NULL && (!valid_stencil_face(&desc->stencil->front) || !valid_stencil_face(&desc->stencil->back)))
    {
        PLOG_ERROR(pigment, "Invalid pipeline stencil operations.");
        return P_FALSE;
    }

    const PRasterizationState* raster = desc->rasterization;
    if(raster != NULL)
    {
        if((uint32_t) raster->cull_mode > P_CULL_MODE_FRONT_AND_BACK || (uint32_t) raster->front_face > P_FRONT_FACE_CLOCKWISE)
        {
            PLOG_ERROR(pigment, "Invalid pipeline culling mode or front face.");
            return P_FALSE;
        }

        const PDepthBiasState* bias = &raster->depth_bias;
        if(bias->enable && (!isfinite(bias->constant) || !isfinite(bias->clamp) || !isfinite(bias->slope) || (bias->clamp != 0.0f && !device->features[P_FEATURE_DEPTH_BIAS_CLAMP])))
        {
            PLOG_ERROR(pigment, "Invalid or unsupported pipeline depth bias.");
            return P_FALSE;
        }
    }

    return P_TRUE;
}

static VkPipelineColorBlendAttachmentState configure_color_blend_attachment_state_create_info(const PBlendAttachmentDesc* desc)
{
    return (VkPipelineColorBlendAttachmentState) {
        .blendEnable         = desc->enable ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = (VkBlendFactor) desc->src_color_factor,
        .dstColorBlendFactor = (VkBlendFactor) desc->dst_color_factor,
        .colorBlendOp        = (VkBlendOp) desc->color_op,
        .srcAlphaBlendFactor = (VkBlendFactor) desc->src_alpha_factor,
        .dstAlphaBlendFactor = (VkBlendFactor) desc->dst_alpha_factor,
        .alphaBlendOp        = (VkBlendOp) desc->alpha_op,
        .colorWriteMask      = (VkColorComponentFlags) desc->write_mask,
    };
}

PBlendAttachmentDesc pigment_blend_attachment(PBlendMode mode)
{
    PBlendAttachmentDesc blend = {
        .write_mask = P_COLOR_COMPONENT_RGBA,
        .enable     = P_FALSE
    };

    switch(mode)
    {
        case P_BLEND_MODE_OPAQUE:
            blend.enable = P_FALSE;
            break;
        case P_BLEND_MODE_ALPHA:
            blend.enable           = P_TRUE;
            blend.src_color_factor = P_BLEND_FACTOR_SRC_ALPHA;
            blend.dst_color_factor = P_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.color_op         = P_BLEND_OP_ADD;
            blend.src_alpha_factor = P_BLEND_FACTOR_ONE;
            blend.dst_alpha_factor = P_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.alpha_op         = P_BLEND_OP_ADD;
            break;
        case P_BLEND_MODE_PREMULTIPLIED_ALPHA:
            blend.enable           = P_TRUE;
            blend.src_color_factor = P_BLEND_FACTOR_ONE;
            blend.dst_color_factor = P_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.color_op         = P_BLEND_OP_ADD;
            blend.src_alpha_factor = P_BLEND_FACTOR_ONE;
            blend.dst_alpha_factor = P_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.alpha_op         = P_BLEND_OP_ADD;
            break;
        case P_BLEND_MODE_ADDITIVE:
            blend.enable           = P_TRUE;
            blend.src_color_factor = P_BLEND_FACTOR_SRC_ALPHA;
            blend.dst_color_factor = P_BLEND_FACTOR_ONE;
            blend.color_op         = P_BLEND_OP_ADD;
            blend.src_alpha_factor = P_BLEND_FACTOR_ONE;
            blend.dst_alpha_factor = P_BLEND_FACTOR_ONE;
            blend.alpha_op         = P_BLEND_OP_ADD;
            break;
        case P_BLEND_MODE_MULTIPLY:
            blend.enable           = P_TRUE;
            blend.src_color_factor = P_BLEND_FACTOR_DST_COLOR;
            blend.dst_color_factor = P_BLEND_FACTOR_ZERO;
            blend.color_op         = P_BLEND_OP_ADD;
            blend.src_alpha_factor = P_BLEND_FACTOR_DST_ALPHA;
            blend.dst_alpha_factor = P_BLEND_FACTOR_ZERO;
            blend.alpha_op         = P_BLEND_OP_ADD;
            break;
        case P_BLEND_MODE_SCREEN:
            blend.enable           = P_TRUE;
            blend.src_color_factor = P_BLEND_FACTOR_ONE;
            blend.dst_color_factor = P_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
            blend.color_op         = P_BLEND_OP_ADD;
            blend.src_alpha_factor = P_BLEND_FACTOR_ONE;
            blend.dst_alpha_factor = P_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.alpha_op         = P_BLEND_OP_ADD;
            break;
        default:
            break;
    }

    return blend;
}

static VkPipelineColorBlendStateCreateInfo configure_color_blend_state_create_info(VkPipelineColorBlendAttachmentState* attachments, uint32_t attachment_count, const float constants[4])
{
    VkPipelineColorBlendStateCreateInfo color_blend_state_create_info = {
        .sType             = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .logicOpEnable     = VK_FALSE,
        .logicOp           = VK_LOGIC_OP_COPY,
        .attachmentCount   = attachment_count,
        .pAttachments      = attachments,
        .blendConstants[0] = constants[0],
        .blendConstants[1] = constants[1],
        .blendConstants[2] = constants[2],
        .blendConstants[3] = constants[3],
    };

    return color_blend_state_create_info;
}

static VkPipelineDynamicStateCreateInfo configure_dynamic_state_create_info(VkDynamicState* dynamic_states, uint32_t dynamic_states_size)
{
    VkPipelineDynamicStateCreateInfo dynamic_state_create_info = {
        .sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = dynamic_states_size,
        .pDynamicStates    = dynamic_states,
    };

    return dynamic_state_create_info;
}

PResult pigment_create_pipeline_cache(Pigment* pigment, const void* initial_data, uint64_t size, PPipelineCache** out)
{
    if(pigment == NULL || out == NULL)
    {
        return PIGMENT_ERROR;
    }

    *out = NULL;

    PPipelineCache* cache = P_NEW_FOR_OBJECT(pigment, cache);
    if(cache == NULL)
    {
        return PIGMENT_ERROR_OUT_OF_MEMORY;
    }

    VkPipelineCacheCreateInfo create_info = {
        .sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = (size_t) size,
        .pInitialData    = initial_data,
    };

    VkResult result = vkCreatePipelineCache(pigment->device->logical_device, &create_info, &pigment->vk_alloc, &cache->cache);
    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create pipeline cache (result: %d).", result);
        P_FREE(pigment, cache);
        return device_result(pigment, result);
    }

    *out = cache;
    return PIGMENT_SUCCESS;
}

void pigment_destroy_pipeline_cache(Pigment* pigment, PPipelineCache* cache)
{
    if(pigment == NULL || cache == NULL)
    {
        return;
    }
    if(cache->cache != VK_NULL_HANDLE)
    {
        vkDestroyPipelineCache(pigment->device->logical_device, cache->cache, &pigment->vk_alloc);
    }
    P_FREE(pigment, cache);
}

PResult pigment_pipeline_cache_get_data(Pigment* pigment, PPipelineCache* cache, void* out_data, uint64_t* out_size)
{
    if(pigment == NULL || cache == NULL || out_size == NULL)
    {
        return PIGMENT_ERROR;
    }

    size_t size     = (size_t) *out_size;
    VkResult result = vkGetPipelineCacheData(pigment->device->logical_device, cache->cache, &size, out_data);
    *out_size       = (uint64_t) size;

    if(result != VK_SUCCESS && result != VK_INCOMPLETE)
    {
        PLOG_ERROR(pigment, "Failed to query pipeline cache data (result: %d).", result);
        return device_result(pigment, result);
    }

    return PIGMENT_SUCCESS;
}

PBool shader_stages_to_vk(Pigment* pigment, PShaderStageFlags stages, VkShaderStageFlags* out)
{
    uint32_t mask = (uint32_t) stages;
    if((mask & ~(uint32_t) P_SHADER_STAGE_ALL) != 0)
    {
        PLOG_ERROR(pigment, "Shader visibility contains unsupported stage bits.");
        return P_FALSE;
    }

    uint32_t unsupported = 0;
    if(!pigment->device->features[P_FEATURE_TASK_SHADER])
    {
        unsupported |= P_SHADER_STAGE_TASK_BIT;
    }

    if(!pigment->device->features[P_FEATURE_MESH_SHADER])
    {
        unsupported |= P_SHADER_STAGE_MESH_BIT;
    }

    unsupported &= mask;
    if(unsupported != 0 && stages != P_SHADER_STAGE_ALL && stages != P_SHADER_STAGE_ALL_GRAPHICS)
    {
        const char* stage = (unsupported & P_SHADER_STAGE_TASK_BIT) != 0 ? "TASK" : "MESH";
        PLOG_ERROR(pigment, "%s shader visibility requires P_FEATURE_%s_SHADER.", stage, stage);
        return P_FALSE;
    }

    *out = (VkShaderStageFlags) (mask & ~unsupported);

    return P_TRUE;
}

PLayout* pigment_create_layout(Pigment* pigment, const PLayoutDesc* desc)
{
    if(pigment == NULL || desc == NULL)
    {
        return NULL;
    }

    VkShaderStageFlags vk_stages;
    if(!shader_stages_to_vk(pigment, desc->push_stages, &vk_stages))
    {
        return NULL;
    }

    VkPushConstantRange range = {
        .stageFlags = vk_stages,
        .offset     = 0,
        .size       = desc->push_size,
    };

    VkDescriptorSetLayout* vk_set_layouts = NULL;
    if(desc->set_layout_count > 0)
    {
        vk_set_layouts = P_NEW_ARRAY_FOR_COMMAND(pigment, vk_set_layouts, desc->set_layout_count);
        if(vk_set_layouts == NULL)
        {
            return NULL;
        }

        for(uint32_t i = 0; i < desc->set_layout_count; i++)
        {
            vk_set_layouts[i] = desc->set_layouts[i]->layout;
        }
    }

    VkPipelineLayoutCreateInfo create_info = {
        .sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount         = desc->set_layout_count,
        .pSetLayouts            = vk_set_layouts,
        .pushConstantRangeCount = (desc->push_size > 0) ? 1 : 0,
        .pPushConstantRanges    = (desc->push_size > 0) ? &range : NULL,
    };

    VkPipelineLayout vk_layout = VK_NULL_HANDLE;
    VkResult result            = vkCreatePipelineLayout(pigment->device->logical_device, &create_info, &pigment->vk_alloc, &vk_layout);

    P_FREE(pigment, vk_set_layouts);

    if(device_result(pigment, result) != PIGMENT_SUCCESS)
    {
        PLOG_ERROR(pigment, "Failed to create pipeline layout! (result: %d).", result);
        return NULL;
    }

    PLayout* layout = P_NEW_FOR_OBJECT(pigment, layout);
    if(layout == NULL)
    {
        vkDestroyPipelineLayout(pigment->device->logical_device, vk_layout, &pigment->vk_alloc);
        return NULL;
    }

    layout->deletion = create_resource_deletion(pigment);
    if(layout->deletion == NULL)
    {
        vkDestroyPipelineLayout(pigment->device->logical_device, vk_layout, &pigment->vk_alloc);
        P_FREE(pigment, layout);
        return NULL;
    }

    layout->layout      = vk_layout;
    layout->push_size   = desc->push_size;
    layout->push_stages = vk_stages;

    set_object_name(pigment, VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t) vk_layout, desc->name);

    return layout;
}

void pigment_destroy_layout(Pigment* pigment, PLayout* layout)
{
    if(pigment == NULL || layout == NULL)
    {
        return;
    }

    defer_destroy_node(pigment, layout->deletion, destroy_layout_immediate, layout);
}

VkPipeline pigment_vk_pipeline(PPipeline* pipeline)
{
    return (pipeline != NULL) ? pipeline->pipeline : VK_NULL_HANDLE;
}

VkPipelineLayout pigment_vk_pipeline_layout(PLayout* layout)
{
    return (layout != NULL) ? layout->layout : VK_NULL_HANDLE;
}

VkPipelineCache pigment_vk_pipeline_cache(PPipelineCache* cache)
{
    return (cache != NULL) ? cache->cache : VK_NULL_HANDLE;
}

static void destroy_layout_immediate(Pigment* pigment, void* resource)
{
    PLayout* layout = (PLayout*) resource;
    if(layout->layout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(pigment->device->logical_device, layout->layout, &pigment->vk_alloc);
    }
    P_FREE(pigment, layout->deletion);
    P_FREE(pigment, layout);
}
