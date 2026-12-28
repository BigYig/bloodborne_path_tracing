// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(RR_ADAPTIVE)
#include "rt_sampling_history.glsl"
#else
#include "rt_nrd_sampling.glsl"
#endif

float BounceCandidateRandom(inout uint state) {
    state = Hash(state);
    return float(state >> 8u) * (1.0 / 16777216.0);
}

float BounceCandidateScore(vec3 direction, vec3 axis, float strength) {
    const float alignment = max(0.0, dot(direction, axis));
    const float square = alignment * alignment;
    const float fourth = square * square;
    return 1.0 + strength * fourth * fourth;
}

float SelectBounceDirection(uint index, vec3 world, vec3 n, vec3 tangent, vec3 bitangent,
                            vec3 launch_normal, inout vec3 direction) {
#if defined(RR_ADAPTIVE)
    float count_so_far;
    const vec4 light = ReadBounceHistory(world, n, count_so_far);
    // A single sample always points in one direction. Wait for several independent samples.
    if (count_so_far < 4.0) {
        return 1.0;
    }
#else
    const vec4 light = ReadNrdBounceHistory(world, n);
#endif
    if (NonFinite(light.x) || light.x < 1e-4) {
        return 1.0;
    }
    const vec3 moment = light.yzw / light.x;
    const float concentration = length(moment);
    if (NonFinite(concentration) || concentration <= 0.72 || concentration > 1.05) {
        return 1.0;
    }
    const vec3 axis = moment / concentration;
    if (dot(axis, n) <= 0.0) {
        return 1.0;
    }

    // Score several cheap proposals and trace just one, correcting for its selection weight.
    uint state = Hash(index ^ 0x7dc34b1du ^ Hash(frame ^ 0x2abe91c7u));
    const int count = concentration < 0.85 ? 2 : 4;
    const float strength = 3.0 * smoothstep(0.72, 0.95, concentration);
    float selected_weight = BounceCandidateScore(direction, axis, strength);
    float sum_weights = selected_weight;
    for (int i = 1; i < count; ++i) {
        const float u = BounceCandidateRandom(state);
        const float v = BounceCandidateRandom(state);
        vec3 candidate = CosineDirection(vec2(u, v), n, tangent, bitangent);
        if (dot(candidate, launch_normal) <= 0.0) {
            candidate = reflect(candidate, launch_normal);
        }
        const float weight = BounceCandidateScore(candidate, axis, strength);
        sum_weights += weight;
        if (BounceCandidateRandom(state) * sum_weights < weight) {
            direction = candidate;
            selected_weight = weight;
        }
    }
    return sum_weights / (float(count) * selected_weight);
}
