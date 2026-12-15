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

#ifndef PIGMENT_FRAME_H
#define PIGMENT_FRAME_H

#ifdef __cplusplus
extern "C" {
#endif

#include "buffers.h"
#include "defines.h"
#include "pipeline.h"

typedef struct PDrawIndirectCommand {
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t first_vertex;
    uint32_t first_instance;
} PDrawIndirectCommand;

typedef struct PDrawIndexedIndirectCommand {
    uint32_t index_count;
    uint32_t instance_count;
    uint32_t first_index;
    int32_t vertex_offset;
    uint32_t first_instance;
} PDrawIndexedIndirectCommand;

typedef struct PDrawMeshTasksIndirectCommand {
    uint32_t group_count_x;
    uint32_t group_count_y;
    uint32_t group_count_z;
} PDrawMeshTasksIndirectCommand;

typedef struct PViewport {
    float x;
    float y;
    float width;
    float height;
    float min_depth;
    float max_depth;
} PViewport;

typedef struct PScissor {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
} PScissor;

typedef struct PAttachmentRef {
    PImage* image;
    uint32_t base_layer;
    uint32_t layer_count;
    uint32_t mip_level;
    PImage* resolve_image;    // NULL = no MSAA resolve. Otherwise, must be a 1-sample image with matching format/extent.
    uint32_t resolve_base_layer;
    uint32_t resolve_mip_level;
    PResolveMode resolve_mode;
    PLoadOp load_op;              // CLEAR (default), LOAD (preserve), DONT_CARE (undefined). Depth aspect for depth/stencil attachments.
    PStoreOp store_op;            // AUTO (default), STORE, DONT_CARE. Depth aspect for depth/stencil attachments.
    PLoadOp stencil_load_op;      // stencil aspect only, ignored if image has no stencil
    PStoreOp stencil_store_op;    // stencil aspect only, ignored if image has no stencil

    /*
     * UNDEFINED (default): auto-transition to SHADER_READ_ONLY if image has SAMPLED usage, else no transition.
     *                      Set explicitly to force a target layout at end of pass.
     */
    PImageLayout final_layout;
} PAttachmentRef;

typedef struct PSwapchainPassDesc {
    float clear_color[4];
    PBool no_depth;    // skip the depth/stencil attachment
} PSwapchainPassDesc;

struct PRenderPassDesc {
    PAttachmentRef* color_attachments;
    uint32_t color_count;
    PAttachmentRef depth_attachment;
    float clear_color[4];
    float depth_clear_value;
    uint32_t stencil_clear_value;    // ignored if depth_attachment.image has no stencil aspect
    uint32_t layer_count;
    uint32_t view_mask;    // Nonzero requires P_FEATURE_MULTIVIEW.
};

/**
 * @brief Wait for a slot's submitted GPU work.
 *
 * Waits for all submits associated with the slot on every queue used.
 * Does not wait for CPU recording or presentation.
 *
 * @param pigment Pigment instance.
 * @param renderer Frame owner.
 * @param slot Slot index below max_frames_in_flight.
 *
 * @return PIGMENT_SUCCESS on completion or no-op, otherwise an error code.
 */
PIGMENT_API PResult pigment_wait_frame_ready(Pigment* pigment, PWindowRenderer* renderer, uint32_t slot);

/**
 * @brief Acquire a frame.
 *
 * The caller must wait for prior GPU use of the slot and synchronize renderer and frame access.
 * Call pigment_drain_pending separately to collect deferred destructions.
 * Contexts survive swapchain recreation. Present or cancel them before destroying the renderer.
 * PIGMENT_NOT_READY covers an active slot or an indefinite acquisition waiting on pending frames.
 *
 * @param pigment Pigment instance.
 * @param renderer Frame owner.
 * @param slot Slot index below max_frames_in_flight.
 * @param timeout_ns Image acquisition timeout in nanoseconds. Zero polls, UINT64_MAX requests an indefinite wait.
 * @param out_frame Context valid until present or cancellation, or NULL on failure.
 *
 * @return PIGMENT_SUCCESS or PIGMENT_SUBOPTIMAL with a usable frame, or a failure status.
 */
PIGMENT_API PResult pigment_begin_frame_context(Pigment* pigment, PWindowRenderer* renderer, uint32_t slot, uint64_t timeout_ns, PFrame** out_frame);

/**
 * @brief Get the frame slot.
 *
 * @param frame Frame context.
 *
 * @return Slot index, or UINT32_MAX for a NULL or inactive frame.
 */
PIGMENT_API uint32_t pigment_frame_slot(const PFrame* frame);

/**
 * @brief Get the frame's presentation queue.
 *
 * @param frame Frame context.
 *
 * @return Presentation queue, or NULL for a NULL or inactive frame.
 */
PIGMENT_API PDeviceQueue* pigment_frame_present_queue(const PFrame* frame);

/**
 * @brief Get the acquired image for explicit image commands.
 *
 * @param frame Frame context.
 *
 * @return Acquired image, or NULL if unavailable.
 */
PIGMENT_API PImage* pigment_frame_image(const PFrame* frame);

/**
 * @brief Begin a pass using the frame's attachments.
 *
 * Requires exclusive recording access to the frame and its attachments.
 * The command pool must use a graphics family shared by the renderer.
 *
 * @param pigment Pigment instance.
 * @param cmd Recording command buffer.
 * @param frame Acquired frame.
 * @param desc Pass settings, or NULL for defaults.
 */
PIGMENT_API void pigment_cmd_begin_swapchain_pass(Pigment* pigment, PCommandBuffer* cmd, const PFrame* frame, const PSwapchainPassDesc* desc);

/**
 * @brief End the pass and transition the image for presentation.
 *
 * @param cmd Command buffer recording the pass.
 * @param frame Acquired frame.
 */
PIGMENT_API void pigment_cmd_end_swapchain_pass(PCommandBuffer* cmd, const PFrame* frame);

/**
 * @brief Present the frame and release its CPU slot.
 *
 * Call after a successful pigment_queue_submit with signal_present set.
 * Replaced or out-of-date swapchains only close the context, without presenting.
 * Their resources remain alive until recorded and submitted uses finish.
 * If fence preparation or queue allocation fails, the context stays active for retry or cancellation.
 * Caller must synchronize access to the frame, renderer and present queue.
 *
 * @param pigment Pigment instance.
 * @param frame Submitted frame.
 *
 * @return PIGMENT_SUCCESS or PIGMENT_SUBOPTIMAL on presentation, or a failure status.
 */
PIGMENT_API PResult pigment_present_frame(Pigment* pigment, PFrame* frame);

/**
 * @brief Cancel a frame without submitting or presenting.
 *
 * Waits for acquisition and disables presentation for this swapchain generation.
 * Recreate it before acquiring again if it is still current.
 * Recorded and submitted resources remain retained. Caller must synchronize frame and renderer access.
 *
 * @param pigment Pigment instance.
 * @param frame Acquired frame.
 *
 * @return PIGMENT_SUCCESS on cancellation or an inactive frame, or an error.
 */
PIGMENT_API PResult pigment_cancel_frame(Pigment* pigment, PFrame* frame);

/**
 * @brief Return the number of frames the renderer keeps in flight.
 *
 * @param pigment Pigment instance.
 *
 * @return The configured maximum number of frames in flight.
 */
PIGMENT_API uint32_t pigment_max_frames_in_flight(Pigment* pigment);

PIGMENT_API void pigment_begin_render_pass(Pigment* pigment, PCommandBuffer* cmd, const PRenderPassDesc* desc);
PIGMENT_API void pigment_end_render_pass(Pigment* pigment, PCommandBuffer* cmd, const PRenderPassDesc* desc);

PIGMENT_API void pigment_cmd_push_constants(Pigment* pigment, PCommandBuffer* cmd, PPipeline* pipeline, uint32_t offset, uint32_t size, const void* data);

/**
 * @brief Bind one or more vertex buffers for classic vertex input.
 *
 * @param pigment Pigment instance.
 * @param cmd Command buffer to record into.
 * @param first_binding First binding slot (matches PVertexBindingDesc.binding).
 * @param buffer_count Number of buffers (and offsets) to bind.
 * @param buffers Array of `buffer_count` non-NULL PBuffer pointers.
 * @param offsets Per-buffer byte offsets. NULL = all zero.
 */
PIGMENT_API void pigment_cmd_bind_vertex_buffers(Pigment* pigment, PCommandBuffer* cmd, uint32_t first_binding, uint32_t buffer_count, PBuffer** buffers, const uint64_t* offsets);

/**
 * Classic direct and indirect draws require a bound VERTEX graphics pipeline.
 * An incompatible or missing pipeline logs an error and the draw is ignored.
 */

PIGMENT_API void pigment_cmd_draw(Pigment* pigment, PCommandBuffer* cmd, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance);
PIGMENT_API void pigment_cmd_draw_indexed(Pigment* pigment, PCommandBuffer* cmd, PBuffer* index_buffer, PIndexType index_type, uint64_t index_buffer_offset, uint32_t first_index, uint32_t index_count, int32_t vertex_offset, uint32_t instance_count, uint32_t first_instance);

/**
 * Indirect buffers store PDrawIndirectCommand or PDrawIndexedIndirectCommand.
 *
 * Buffers require P_BUFFER_USAGE_INDIRECT, synchronization and enough space.
 * Offsets and stride are multiples of 4. stride >= command size, ignored for non-count draw_count <= 1.
 * Draw counts must fit PDeviceLimits.max_draw_indirect_count.
 * draw_count > 1 requires P_FEATURE_MULTI_DRAW_INDIRECT. _count requires P_FEATURE_DRAW_INDIRECT_COUNT.
 * Nonzero first_instance requires P_FEATURE_DRAW_INDIRECT_FIRST_INSTANCE.
 * Invalid calls log an error and are ignored.
 */

PIGMENT_API void pigment_cmd_draw_indirect(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, uint32_t draw_count, uint32_t stride);
PIGMENT_API void pigment_cmd_draw_indexed_indirect(Pigment* pigment, PCommandBuffer* cmd, PBuffer* index_buffer, PIndexType index_type, uint64_t index_offset, PBuffer* indirect_buffer, uint64_t indirect_offset, uint32_t draw_count, uint32_t stride);
PIGMENT_API void pigment_cmd_draw_indirect_count(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, PBuffer* count_buffer, uint64_t count_offset, uint32_t max_draw_count, uint32_t stride);
PIGMENT_API void pigment_cmd_draw_indexed_indirect_count(Pigment* pigment, PCommandBuffer* cmd, PBuffer* index_buffer, PIndexType index_type, uint64_t index_offset, PBuffer* indirect_buffer, uint64_t indirect_offset, PBuffer* count_buffer, uint64_t count_offset, uint32_t max_draw_count, uint32_t stride);

/**
 * @brief Draw TASK or MESH workgroups inside an active render pass.
 *
 * Requires P_FEATURE_MESH_SHADER and a bound MESH pipeline.
 * Group counts and their product must fit TASK limits if present, otherwise MESH limits.
 * TASK emissions must also fit MESH limits.
 * Invalid calls log an error and are ignored.
 *
 * @param pigment Pigment instance.
 * @param cmd Command buffer to record into.
 * @param group_x Workgroup count along X.
 * @param group_y Workgroup count along Y.
 * @param group_z Workgroup count along Z.
 */
PIGMENT_API void pigment_cmd_draw_mesh_tasks(Pigment* pigment, PCommandBuffer* cmd, uint32_t group_x, uint32_t group_y, uint32_t group_z);

/**
 * @brief Draw a GPU array of PDrawMeshTasksIndirectCommand.
 *
 * Same pipeline requirements as @ref pigment_cmd_draw_mesh_tasks.
 * draw_count > 1 requires P_FEATURE_MULTI_DRAW_INDIRECT.
 * GPU group counts must fit TASK limits if present, otherwise MESH limits.
 *
 * @param pigment Pigment instance.
 * @param cmd Command buffer to record into.
 * @param indirect_buffer Synchronized P_BUFFER_USAGE_INDIRECT buffer large enough for draw_count commands.
 * @param indirect_offset First command byte offset, a multiple of 4.
 * @param draw_count Number of commands, at most PDeviceLimits.max_draw_indirect_count.
 * @param stride Byte spacing, multiple of 4 and >= command size. Ignored for draw_count <= 1.
 */
PIGMENT_API void pigment_cmd_draw_mesh_tasks_indirect(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, uint32_t draw_count, uint32_t stride);

/**
 * @brief Draw mesh workgroups with a GPU command count.
 *
 * Same mesh pipeline and buffer rules as @ref pigment_cmd_draw_mesh_tasks_indirect.
 * Requires P_FEATURE_DRAW_INDIRECT_COUNT.
 * stride always applies. The GPU count must fit PDeviceLimits.max_draw_indirect_count.
 *
 * @param pigment Pigment instance.
 * @param cmd Command buffer to record into.
 * @param indirect_buffer Buffer of PDrawMeshTasksIndirectCommand entries.
 * @param indirect_offset First command byte offset.
 * @param count_buffer Synchronized INDIRECT buffer containing a uint32_t count.
 * @param count_offset Counter byte offset, a multiple of 4.
 * @param max_draw_count Maximum commands to execute and fit in indirect_buffer.
 * @param stride Byte spacing between commands.
 */
PIGMENT_API void pigment_cmd_draw_mesh_tasks_indirect_count(Pigment* pigment, PCommandBuffer* cmd, PBuffer* indirect_buffer, uint64_t indirect_offset, PBuffer* count_buffer, uint64_t count_offset, uint32_t max_draw_count, uint32_t stride);

PIGMENT_API void pigment_cmd_set_depth(Pigment* pigment, PCommandBuffer* cmd, PBool test, PBool write, PCompareOp op);
PIGMENT_API void pigment_cmd_set_cull(Pigment* pigment, PCommandBuffer* cmd, PCullMode mode, PFrontFace face);

/**
 * @brief Set the rasterized line width in pixels.
 *
 * Width must be finite, positive and within PDeviceLimits.line_width_range.
 * Widths other than 1.0 require P_FEATURE_WIDE_LINES.
 * Invalid or unsupported widths log an error and the call is ignored.
 * The GPU may quantize the width according to line_width_granularity.
 * Binding a graphics pipeline resets the width to 1.0.
 */
PIGMENT_API void pigment_cmd_set_line_width(Pigment* pigment, PCommandBuffer* cmd, float width);

/**
 * @brief Enable or disable primitive discard before rasterization.
 *
 * When enabled, draws produce no color or depth/stencil writes.
 * Binding a graphics pipeline resets this state to disabled.
 */
PIGMENT_API void pigment_cmd_set_rasterizer_discard(Pigment* pigment, PCommandBuffer* cmd, PBool enable);

PIGMENT_API void pigment_cmd_set_stencil_test(Pigment* pigment, PCommandBuffer* cmd, PBool enable);
PIGMENT_API void pigment_cmd_set_stencil_op(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, PStencilOp fail_op, PStencilOp pass_op, PStencilOp depth_fail_op, PCompareOp compare_op);
PIGMENT_API void pigment_cmd_set_stencil_compare_mask(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, uint32_t mask);
PIGMENT_API void pigment_cmd_set_stencil_write_mask(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, uint32_t mask);
PIGMENT_API void pigment_cmd_set_stencil_reference(Pigment* pigment, PCommandBuffer* cmd, PStencilFaceFlags faces, uint32_t reference);

/** Without extended dynamic state, use the fixed count declared by the pipeline. */
PIGMENT_API void pigment_cmd_set_viewport(Pigment* pigment, PCommandBuffer* cmd, const PViewport* viewports, uint32_t count);
PIGMENT_API void pigment_cmd_set_scissor(Pigment* pigment, PCommandBuffer* cmd, const PScissor* scissors, uint32_t count);

/**
 * @brief Enable or disable depth bias.
 *
 * Requires P_FEATURE_DEPTH_BIAS_CLAMP when enabled with nonzero clamp.
 * An unsupported clamp logs an error and the call is ignored.
 * constant, clamp and slope are ignored when enable is false.
 */
PIGMENT_API void pigment_cmd_set_depth_bias(Pigment* pigment, PCommandBuffer* cmd, PBool enable, float constant, float clamp, float slope);

/**
 * @brief Enable or disable the depth bounds test.
 *
 * Requires P_FEATURE_DEPTH_BOUNDS_TEST.
 * Enabling it logs an error if unavailable and the call is ignored.
 * min and max are ignored when enable is false.
 */
PIGMENT_API void pigment_cmd_set_depth_bounds(Pigment* pigment, PCommandBuffer* cmd, PBool enable, float min, float max);

#ifdef __cplusplus
}
#endif

#endif
