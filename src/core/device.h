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

#ifndef PIGMENT_DEVICE_H
#define PIGMENT_DEVICE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "defines.h"

typedef struct PDeviceLimits {
    uint32_t max_sampled_images;                   // sampled images bindable in one descriptor set
    uint32_t max_samplers;                         // samplers bindable in one descriptor set
    uint32_t max_storage_images;                   // storage images bindable in one descriptor set
    uint32_t max_storage_buffers;                  // storage buffers bindable in one descriptor set
    uint32_t max_bound_descriptor_sets;            // descriptor sets bound at once
    uint32_t max_push_constants_size;              // push constant bytes, at least 128
    uint32_t max_image_dimension_2d;               // largest width or height of a 2D image
    uint32_t max_color_attachments;                // color attachments in one render pass
    uint32_t max_draw_indirect_count;              // indirect draw commands in one call
    uint32_t max_per_stage_resources;              // update-after-bind resources per stage, excluding separate samplers
    uint32_t max_update_after_bind_descriptors;    // descriptors across all update-after-bind pools
    float line_width_range[2];                     // minimum and maximum supported line widths in pixels
    float line_width_granularity;                  // spacing between supported line widths

    // Task limits are zero when P_FEATURE_TASK_SHADER is unavailable.
    uint32_t max_task_work_group_total_count;
    uint32_t max_task_work_group_count[3];
    uint32_t max_task_work_group_invocations;
    uint32_t max_task_work_group_size[3];
    uint32_t max_task_payload_size;
    uint32_t max_task_shared_memory_size;
    uint32_t max_task_payload_and_shared_memory_size;

    // Mesh limits are zero when P_FEATURE_MESH_SHADER is unavailable.
    uint32_t max_mesh_work_group_total_count;
    uint32_t max_mesh_work_group_count[3];
    uint32_t max_mesh_work_group_invocations;
    uint32_t max_mesh_work_group_size[3];
    uint32_t max_mesh_shared_memory_size;
    uint32_t max_mesh_payload_and_shared_memory_size;
    uint32_t max_mesh_output_memory_size;
    uint32_t max_mesh_payload_and_output_memory_size;
    uint32_t max_mesh_output_components;
    uint32_t max_mesh_output_vertices;
    uint32_t max_mesh_output_primitives;
    uint32_t max_mesh_multiview_view_count;
    uint32_t max_viewports;
} PDeviceLimits;

/**
 * @brief Bytes the device can still allocate for memory matching the given flags.
 *
 * @param pigment Pigment instance.
 * @param flags Memory property flags the memory must satisfy to be counted.
 *
 * @return Allocatable bytes, or UINT64_MAX when the budget cannot be measured.
 */
PIGMENT_API uint64_t pigment_memory_budget(Pigment* pigment, PMemoryFlags flags);

/**
 * @brief Query the hardware limits of the selected device.
 *
 * @param pigment Pigment instance.
 *
 * @return The device limits, every field zero when `pigment` is NULL.
 */
PIGMENT_API PDeviceLimits pigment_device_limits(Pigment* pigment);

/**
 * @brief Check whether Pigment has observed device loss.
 *
 * This state is permanent and can be queried from any thread. Stop GPU work,
 * cancel active frames, release owned resources and destroy the instance.
 * GPU results are invalid. Completion checks return P_FALSE, but cancellation
 * can close frames and deferred destruction can proceed. Recorded references remain retained.
 *
 * @param pigment Pigment instance.
 *
 * @return P_TRUE after device loss, otherwise P_FALSE.
 */
PIGMENT_API PBool pigment_device_lost(const Pigment* pigment);

#ifdef __cplusplus
}
#endif

#endif
