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

#ifndef PIGMENT_STRUCTS_H
#define PIGMENT_STRUCTS_H

#include "defines.h"
#include "pigment_vk.h"

#include <volk.h>

#include <stdatomic.h>

#ifndef _WIN32
    #include <pthread.h>

typedef pthread_rwlock_t pigment_rwlock_t;
typedef pthread_key_t pigment_tsd_t;

    #define pigment_rwlock_init(l) pthread_rwlock_init((l), NULL)
    #define pigment_rwlock_destroy(l) pthread_rwlock_destroy(l)
    #define pigment_rwlock_rdlock(l) pthread_rwlock_rdlock(l)
    #define pigment_rwlock_rdunlock(l) pthread_rwlock_unlock(l)
    #define pigment_rwlock_wrlock(l) pthread_rwlock_wrlock(l)
    #define pigment_rwlock_wrunlock(l) pthread_rwlock_unlock(l)

    #define pigment_tsd_init(tsd, destructor) pthread_key_create((tsd), (destructor))
    #define pigment_tsd_destroy(tsd) pthread_key_delete(tsd)
    #define pigment_tsd_get(tsd) pthread_getspecific(tsd)
    #define pigment_tsd_set(tsd, value) pthread_setspecific((tsd), (value))

#else
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOGDI
        #define NOGDI
    #endif

    #include <windows.h>

    #ifdef near
        #undef near
    #endif
    #ifdef far
        #undef far
    #endif

typedef SRWLOCK pigment_rwlock_t;
typedef DWORD pigment_tsd_t;

    #define pigment_rwlock_init(l) (InitializeSRWLock(l), 0)
    #define pigment_rwlock_destroy(l) ((void) (l))
    #define pigment_rwlock_rdlock(l) AcquireSRWLockShared(l)
    #define pigment_rwlock_rdunlock(l) ReleaseSRWLockShared(l)
    #define pigment_rwlock_wrlock(l) AcquireSRWLockExclusive(l)
    #define pigment_rwlock_wrunlock(l) ReleaseSRWLockExclusive(l)

    #define pigment_tsd_init(tsd, destructor) (((*(tsd)) = FlsAlloc((PFLS_CALLBACK_FUNCTION) (destructor))) == FLS_OUT_OF_INDEXES ? -1 : 0)
    #define pigment_tsd_destroy(tsd) (FlsFree(tsd) ? 0 : -1)
    #define pigment_tsd_get(tsd) FlsGetValue(tsd)
    #define pigment_tsd_set(tsd, value) (FlsSetValue((tsd), (value)) ? 0 : -1)

#endif

typedef struct {
    PBool has_value;
    uint32_t value;
} optional_uint32;

typedef struct PLogState {
    pigment_rwlock_t lock;
    PigmentLogger* loggers;
    uint32_t logger_count;
    _Atomic uint32_t active_severities;
    _Atomic uint32_t active_types;
} PLogState;

typedef struct PRuntimeConfig {
    uint32_t max_frames_in_flight;
    PBool validation_enabled;
    PBool best_practices_enabled;
    PBool debug_names_enabled;
    PBool debug_utils_enabled;
    float depth_clear_value;
    const PQueueRequest* queue_requests;
    uint32_t queue_request_count;
    const void* extra;
} PRuntimeConfig;

typedef struct PTrackedResource {
    void (*destroy_fn)(Pigment*, void*);
    void* resource;
    struct PTrackedResource* next;
} PTrackedResource;

typedef struct PDeletionNode PDeletionNode;

struct PResourceTracker {
    PDeletionNode* deletion;
    _Atomic uint64_t* last_used;
    _Atomic uint32_t references;
    _Atomic(PTrackedResource*) dependents;
    void (*destroy_fn)(Pigment*, void*);
    void* resource;
};

struct Pigment {
    PAllocator cpu_allocator;          // CPU allocator (user-provided or default malloc/free)
    VkAllocationCallbacks vk_alloc;    // built from cpu_allocator, passed to all vkCreate*/vkDestroy*

    PInstance* instance;
    PDevice* device;
    _Atomic PBool device_lost;

    PVkAllocator* gpu_allocator;

    PSwapchainCallbackList* swapchain_callbacks;

    PDeletionQueue* deletions;

    PRuntimeConfig config;
    PLogState* log;
};

struct PFrame {
    PWindowRenderer* renderer;
    PSwapchain* swapchain;
    PSync* sync;
    uint32_t slot;
    uint32_t image_index;
    PBool transparent;
    PBool active;
    PBool acquire_waited;
    PBool present_ready;
};

struct PWindowRenderer {
    PSurface* surface;
    PSwapchain* swapchain;
    PResourceTracker* per_slot_trackers;
    PFrame* frames;
    PBool needs_recreate;
    PBool surface_lost;
    PSwapchainDesc desc;
    PDeviceQueue** shared_queues;
    PResourceTracker tracker;
};

struct PInstance {
    VkInstance vulkan_instance;
    uint32_t api_version;
    ExtensionList* extensions;
    LayerList* layers;
    VkDebugUtilsMessengerEXT debug_messenger;
};

struct LayerList {
    const char** names;
    uint32_t size;
};

struct ExtensionList {
    const char** names;
    uint32_t size;
};

struct PDeviceQueue {
    VkQueue queue;
    uint32_t family_index;
    uint32_t slot;
    PQueueFlags flags;
    VkSemaphore timeline;
    _Atomic uint64_t next_value;
    _Atomic uint64_t submitted_value;
};

typedef struct PQueueRange {
    uint32_t offset;
    uint32_t count;
} PQueueRange;

typedef struct PWorkGroupLimits {
    uint32_t max_work_group_total_count;
    uint32_t max_work_group_count[3];
} PWorkGroupLimits;

typedef struct PMeshShaderLimits {
    PWorkGroupLimits mesh;
    PWorkGroupLimits task;
    uint32_t max_multiview_view_count;
} PMeshShaderLimits;

typedef struct PDeviceCapabilities {
    PBool extended_dynamic_state;
    PBool extended_dynamic_state2;
    PBool separate_depth_stencil_layouts;
} PDeviceCapabilities;

struct PDevice {
    VkPhysicalDevice physical_device;
    VkDevice logical_device;
    uint32_t api_version;
    PDeviceCapabilities capabilities;
    PBool wait_idle_for_address_buffer_destruction;
    PDeviceQueue* queues;
    uint32_t queue_count;
    PQueueRange* queue_ranges;
    uint32_t queue_range_count;
    ExtensionList* extensions;
    PBool features[P_FEATURE_COUNT];
    float line_width_range[2];
    uint32_t max_draw_indirect_count;
    uint32_t max_viewports;
    PMeshShaderLimits mesh_limits;
};

struct PSurface {
    VkSurfaceKHR surface;
    PResourceTracker tracker;
};

struct SwapChainSupportDetails {
    VkSurfaceCapabilitiesKHR capabilities;
    uint32_t formats_count;
    uint32_t present_modes_count;
    VkSurfaceFormatKHR* formats;
    VkPresentModeKHR* present_modes;
};

struct PSwapchain {
    PWindowRenderer* renderer;
    PSurface* surface;
    PSync* sync;
    PResourceTracker tracker;
    PBool retired;
    VkSwapchainKHR swapchain;
    VkImage* images;
    PImage** image_wrappers;
    uint32_t image_count;
    VkFormat image_format;
    VkColorSpaceKHR color_space;
    VkExtent2D extent;
    PSurfaceTransform pre_transform;
    uint32_t min_image_count;
    PBool out_of_date;
    PImage** depth;
    PImage** color_multisample;
    VkSampleCountFlagBits samples;

    PDeviceQueue* present_queue;
    uint32_t present_family_index;
};

typedef enum PPipelineType {
    P_PIPELINE_TYPE_NONE,
    P_PIPELINE_TYPE_VERTEX,
    P_PIPELINE_TYPE_MESH,
    P_PIPELINE_TYPE_COMPUTE,
} PPipelineType;

typedef struct PPipelineState {
    PDepthState depth;
    PStencilState stencil;
    PDepthBoundsState depth_bounds;
    PRasterizationState rasterization;
    PBool stencil_configured;
} PPipelineState;

struct PPipeline {
    VkPipeline pipeline;
    PLayout* layout;
    PPipelineType type;
    PShaderStageFlags stage_flags;
    PPipelineState state;
    PResourceTracker tracker;
};

struct PLayout {
    PDeletionNode* deletion;
    VkPipelineLayout layout;
    uint32_t push_size;
    VkShaderStageFlags push_stages;
};

struct PPipelineCache {
    VkPipelineCache cache;
};

typedef struct PShaderStageBuild {
    VkShaderModule module;
    VkSpecializationMapEntry* spec_entries;
    VkSpecializationInfo spec_info;
} PShaderStageBuild;

struct PPipelineBuild {
    PShaderStageBuild* shaders;
    uint32_t shader_stage_count;
    PPipelineType type;
    PShaderStageFlags stage_flags;
    VkPipelineShaderStageCreateInfo* shader_stages;
    VkVertexInputBindingDescription* vk_vertex_bindings;
    uint32_t vk_vertex_binding_count;
    VkVertexInputAttributeDescription* vk_vertex_attributes;
    uint32_t vk_vertex_attribute_count;
    VkPipelineVertexInputStateCreateInfo vertex_input;
    VkPipelineInputAssemblyStateCreateInfo input_assembly;
    VkPipelineViewportStateCreateInfo viewport;
    VkPipelineRasterizationStateCreateInfo rasterizer;
    VkPipelineMultisampleStateCreateInfo multisample;
    VkPipelineDepthStencilStateCreateInfo depth_stencil;
    PPipelineState state;
    VkPipelineColorBlendAttachmentState* blend_attachments;
    uint32_t blend_attachment_count;
    VkPipelineColorBlendStateCreateInfo color_blend;
    VkDynamicState* dynamic_state_list;
    uint32_t dynamic_state_count;
    VkPipelineDynamicStateCreateInfo dynamic;
    VkFormat* color_formats;
    uint32_t color_format_count;
    VkPipelineRenderingCreateInfoKHR rendering;
    VkRenderPass compatible_render_pass;
    PLayout* layout;
    const char* name;
};

struct PCommandPool {
    PDeletionNode* deletion;
    VkCommandPool pool;
    uint32_t queue_family_index;
    PCommandPoolFlags flags;
    PCommandBuffer** buffers;
    uint32_t buffer_count;
    uint32_t buffer_capacity;

    _Atomic(PCommandBuffer*) retired_buffers;

    // Retained by the owner and pending buffer callbacks.
    _Atomic uint32_t references;
};

typedef enum PRenderPassState {
    P_RENDER_PASS_NONE = 0,
    P_RENDER_PASS_CLASSIC,
    P_RENDER_PASS_DYNAMIC,
} PRenderPassState;

struct PCommandBuffer {
    VkCommandBuffer buffer;
    PCommandPool* source_pool;
    PResourceTracker** uses;
    uint32_t use_count;
    uint32_t use_capacity;
    PBool recording_failed;
    PRenderPassState render_pass_state;
    // Graphics bindings are unaffected by compute pipeline binds.
    PPipelineType graphics_pipeline_type;
    PShaderStageFlags graphics_shader_stages;
    const PPipeline* graphics_pipeline;

    PCommandBuffer* next_retired;
};

typedef struct PAcquireSync {
    VkSemaphore semaphore;
    VkFence fence;
    PBool pending;
} PAcquireSync;

typedef struct PPresentSync {
    VkFence fence;
    PBool pending;
} PPresentSync;

struct PSync {
    PAcquireSync* acquisitions;
    VkSemaphore* render_finished_semaphores;
    PPresentSync* presentations;
};

struct PDescriptorSetLayout {
    VkDescriptorSetLayout layout;
};

struct PDescriptorPool {
    VkDescriptorPool pool;
    PDescriptorSet** sets;
    uint32_t set_count;
    uint32_t set_capacity;
    PBool allow_free_set;
    PResourceTracker tracker;
};

struct PDescriptorSet {
    VkDescriptorSet set;
    PDescriptorPool* source_pool;
    PResourceTracker tracker;
};

struct PImageView {
    PImageViewDesc desc;
    VkImageView view;
};

typedef struct PImageViewCache {
    PImageView** views;
    uint32_t count;
    uint32_t capacity;
} PImageViewCache;

struct PImage {
    VkImage image;
    PVkAllocation* image_allocation;
    PBool wrapped;

    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mip_levels;
    uint32_t array_layers;
    VkFormat vk_format;
    VkImageUsageFlags vk_usage;
    VkImageType vk_image_type;
    VkImageCreateFlags vk_create_flags;
    VkSampleCountFlagBits vk_samples;
    VkImageAspectFlags aspect;

    uint32_t* shared_families;
    uint32_t shared_family_count;

    const char* name;

    PBool host_mapped;
    void* mapped;
    uint64_t row_pitch;
    VkMemoryPropertyFlags memory_flags;

    PImageViewCache view_cache;
    PResourceTracker* tracker;
    PBool owns_tracker;
    PTrackedResource deletion;
};

struct PSampler {
    VkSampler sampler;
    PResourceTracker tracker;
};

typedef struct PSwapchainCallback {
    void* user_data;
    PSwapchainRecreateFn func;
    PWindowRenderer* renderer;
    uint32_t handle;
    PBool alive;
} PSwapchainCallback;

struct PSwapchainCallbackList {
    pigment_rwlock_t lock;
    PSwapchainCallback* callbacks;
    uint32_t count;
    uint32_t capacity;
    _Atomic uint32_t next_handle;
};

struct PBuffer {
    VkBuffer buffer;
    PVkAllocation* allocation;
    VkDeviceAddress address;
    void* mapped;
    uint64_t size;
    VkMemoryPropertyFlags memory_flags;
    PResourceTracker tracker;
};

#endif
