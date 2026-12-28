// SPDX-License-Identifier: GPL-2.0-or-later
// All three passes share the same NVIDIA SHaRC grid and the same device allocation.
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#extension GL_EXT_shader_atomic_int64 : require
#extension GL_KHR_shader_subgroup_ballot : require
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_control_flow_attributes : require

#define SHARC_ENABLE_GLSL 1
#ifdef BB_SHARC_SHARED
#define SHARC_SEPARATE_EMISSIVE 1
#endif
#if defined(BB_SHARC_UPDATE)
#define SHARC_UPDATE 1
#elif defined(BB_SHARC_QUERY)
#define SHARC_QUERY 1
#endif
#include "SharcGlslHelpers.h"
#include "SharcCommon.h"

// RtBounce::SharcHeader. Only the plain RR trace has binding 75 available. In shared
// mode every consumer gets the same header through the original cache entries binding.
#ifdef BB_SHARC_SHARED
layout(binding = 16, std430) readonly buffer SharcFrame {
#else
layout(binding = 75, std430) readonly buffer SharcFrame {
#endif
    uvec2 keys;
    uvec2 accumulation;
    uvec2 resolved;
    uint capacity;
    uint frameIndex;
    vec4 camera;
    vec4 previous;
} sharcFrame;

SharcParameters BbSharcParameters() {
    SharcParameters p;
    // World coordinates are metres. Start at 12.5 cm near the player and double with distance.
    p.hashGridParameters = HashGridParameters(sharcFrame.camera.xyz, 2.0, 16.0, 0.0);
    p.hashGridData.capacity = sharcFrame.capacity;
    p.hashGridData.hashEntriesBuffer = RWStructuredBuffer_uint64_t(sharcFrame.keys);
    p.accumulationBuffer = RWStructuredBuffer_SharcAccumulationData(sharcFrame.accumulation);
    p.resolvedBuffer = RWStructuredBuffer_SharcPackedData(sharcFrame.resolved);
    p.radianceScale = 1000.0;
    return p;
}

#ifdef BB_SHARC_SHARED
// One hash table with two signals. Keep direct light at the same slot as its bounced
// light. Shadowed water and close rays can then take the bounced share by itself.
SharcParameters BbDirectGrid(SharcParameters grid) {
    const uint64_t base = uint64_t(grid.hashGridData.hashEntriesBuffer);
    const uint count = grid.hashGridData.capacity;
    grid.accumulationBuffer = RWStructuredBuffer_SharcAccumulationData(base + 40u * count);
    grid.resolvedBuffer = RWStructuredBuffer_SharcPackedData(base + 56u * count);
    return grid;
}

// The surface of forward water is absent from the depth buffer. Save a bounded set of
// requests from queries for the next sparse update, after both lighting records.
const uint SharcRequestLimit = 16384u;
layout(buffer_reference, std430, buffer_reference_align = 16) buffer SharcRequests {
    uint count;
    uvec4 points[];
};
SharcRequests BbRequests() {
    return SharcRequests(uint64_t(RWStructuredBuffer_uint64_t(sharcFrame.keys)) +
                         72u * sharcFrame.capacity);
}

#ifdef BB_SHARC_UPDATE
bool BbUpdateHit(SharcParameters grid, inout SharcState state, vec3 p, vec3 n,
                 vec3 direct, vec3 ordinary, float xi) {
    // Propagate the scaled direct light to earlier vertices as emission, so the SDK
    // stores just the indirect part at this hit. A resampled hit adds no new sample.
    if (!SharcUpdateHit(grid, state, SharcHitData(p, n, direct), vec3(0.0), xi)) {
        return false;
    }
    SharcAddVoxelData(BbDirectGrid(grid), state.cacheIndices[0], ordinary, vec3(1.0),
                      vec3(0.0, 0.0, 1.0), 0.0, 1u);
    return true;
}
#endif

#ifdef BB_SHARC_QUERY
float BbVoxelSize(vec3 p) {
    const HashGridParameters h = BbSharcParameters().hashGridParameters;
    return HashGridGetVoxelSize(HashGridGetLevel(p, h), h);
}

bool BbReadLight(vec3 p, vec3 n, out vec3 total, out vec3 bounced) {
    SharcParameters grid = BbSharcParameters();
    const HashGridKey key = HashGridComputeSpatialHash(p, n, grid.hashGridParameters);
    const uint base = HashGridGetBaseSlot(key, grid.hashGridData.capacity);
    uint slot, offset;
    if (!HashGridFind(grid.hashGridData, key, base, HASH_GRID_HASH_MAP_BUCKET_SIZE, slot, offset)) {
        return false;
    }
    // Both signals use the SDK's default RGB format. Look up the slot only once.
    const SharcVoxelData indirect = SharcGetVoxelData(grid.resolvedBuffer, slot);
    if (indirect.accumulatedSampleNum <= SHARC_SAMPLE_NUM_THRESHOLD) {
        return false;
    }
    SharcParameters lights = BbDirectGrid(grid);
    const SharcVoxelData direct = SharcGetVoxelData(lights.resolvedBuffer, slot);
    if (direct.accumulatedSampleNum <= SHARC_SAMPLE_NUM_THRESHOLD) {
        return false;
    }
    bounced = indirect.accumulatedRadiance.radiance;
    total = bounced + direct.accumulatedRadiance.radiance;
    return !any(isnan(total)) && !any(isinf(total));
}
#endif
#endif
