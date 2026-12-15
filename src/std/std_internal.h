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

#ifndef PIGMENT_STD_INTERNAL_H
#define PIGMENT_STD_INTERNAL_H

#include "types.h"

#include "pigment/defines.h"
#include "pigment/buffers.h"
#include "pigment/queue.h"
#include "buffer_version.h"

#include <stdatomic.h>
#include <stddef.h>

#define PIGMENT_STD_FREE_LIST_INITIAL_CAPACITY 8

#define P_STD_VERTEX_ENTRY_POINT "vertexMain"
#define P_STD_FRAGMENT_ENTRY_POINT "fragmentMain"

struct PStdBufferVersion {
    PBuffer* buffer;
    uint32_t count;
    _Atomic uint32_t references;
    PStdBufferVersion* next;
};

typedef struct PStdBufferVersions {
    PStdBufferVersion* current;
    PStdBufferVersion* versions;
    PDeviceQueue** shared_queues;
    uint32_t shared_queue_count;
    PBool keep_idle_versions;
} PStdBufferVersions;

// Keep CPU instance storage aligned for shader data while using the array macros.
typedef struct PIGMENT_ALIGN(16) PInstanceBlock {
    unsigned char bytes[16];
} PInstanceBlock;

struct PInstances {
    PInstanceBlock* data;
    uint32_t block_capacity;
    uint32_t instance_size;
    uint32_t count;
    PStdBufferVersions buffers;
};

PResult init_buffer_versions(Pigment* pigment, PStdBufferVersions* buffers, PDeviceQueue* const* shared_queues, uint32_t shared_queue_count);
PBuffer* acquire_buffer_version(Pigment* pigment, PStdBufferVersions* buffers, uint64_t size, const char* name);
PStdBufferVersion* retain_buffer_version(Pigment* pigment, PStdBufferVersions* buffers);
void destroy_buffer_versions(Pigment* pigment, PStdBufferVersions* buffers);

typedef struct PLightsHeader {
    PVec3 ambient_color;
    uint32_t count;
} PLightsHeader;

typedef struct PStdLightsView {
    PBufferAddress header;
    PBufferAddress items;
} PStdLightsView;

typedef struct PStdPushConstants {
    PBufferAddress vertex_buffer;
    PBufferAddress instance_buffer;
    PBufferAddress camera_buffer;
    PBufferAddress material_buffer;
    PStdLightsView lights;
} PStdPushConstants;

typedef struct PStdGizmoPushConstants {
    PBufferAddress vertex_buffer;
    PBufferAddress camera_buffer;
    PBufferAddress light_buffer;
    float scale;
} PStdGizmoPushConstants;

typedef struct PStdSkyboxPushConstants {
    PBufferAddress camera_buffer;
    uint32_t cubemap_id;
    uint32_t sampler_id;
} PStdSkyboxPushConstants;

typedef struct PStdCrtPushConstants {
    uint32_t texture_id;
    uint32_t sampler_id;
    float time;
    float aspect;
    float resolution_x;
    float resolution_y;
} PStdCrtPushConstants;

struct PStdPipelineLayouts {
    PLayout* default_layout;
    PLayout* gizmo_layout;
    PLayout* skybox_layout;
    PLayout* crt_layout;
};

static inline PBool shared_queues_valid(Pigment* pigment, PDeviceQueue* const* shared_queues, uint32_t shared_queue_count)
{
    if(shared_queue_count > 0 && shared_queues == NULL)
    {
        return P_FALSE;
    }

    uint32_t queue_count = pigment_get_queue_count(pigment);
    for(uint32_t i = 0; i < shared_queue_count; i++)
    {
        PBool found = P_FALSE;
        for(uint32_t j = 0; j < queue_count; j++)
        {
            if(shared_queues[i] == pigment_get_queue_at(pigment, j))
            {
                found = P_TRUE;
                break;
            }
        }
        if(!found)
        {
            return P_FALSE;
        }
    }
    return P_TRUE;
}

static inline uint32_t block_align(uint32_t value, uint32_t block)
{
    return ((value + block - 1) / block) * block;
}

#endif
