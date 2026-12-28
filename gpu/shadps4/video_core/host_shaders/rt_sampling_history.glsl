// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(SAMPLING_HISTORY)
layout(binding = 5, std430) readonly buffer PreviousSamplingHistory {
#else
layout(binding = 90, std430) readonly buffer PreviousSamplingHistory {
#endif
    uvec4 previous_sampling_history[];
};

const float SamplingHistoryLimit = 16.0;

// Reuse the directional moments only when the previous pixel matches this surface.
vec4 ReadBounceHistory(vec3 world, vec3 n, out float count) {
    count = 0.0;
    if (no_history != 0 || NonFinite(world) || NonFinite(n)) {
        return vec4(0.0);
    }
    const vec4 point = vec4(world, 1.0);
    const vec3 prev = vec3(dot(prev_view[0], point), dot(prev_view[1], point),
                           dot(prev_view[2], point));
    if (NonFinite(prev) || prev.z * -sign(prev_proj.w) <= 1e-4) {
        return vec4(0.0);
    }
    const vec2 pixel = ViewToPixel(prev, prev_proj, prev_jitter);
    if (NonFinite(vec3(pixel, 0.0)) ||
        any(lessThan(pixel, vec2(0.0))) || any(greaterThanEqual(pixel, size))) {
        return vec4(0.0);
    }
    const uvec2 at = uvec2(pixel);
    const uvec4 entry = previous_sampling_history[at.y * uint(size.x) + at.x];
    const vec2 depth_count = unpackHalf2x16(entry.w);
    const float expected = abs(prev.z);
    if (NonFinite(vec3(depth_count, 0.0)) || depth_count.x <= 0.0 ||
        depth_count.y <= 0.0 || depth_count.y > SamplingHistoryLimit ||
        abs(depth_count.x - expected) > 0.02 + 0.01 * expected ||
        dot(UnpackNormal(entry.z), n) < 0.95) {
        return vec4(0.0);
    }
    const vec4 moments = vec4(unpackHalf2x16(entry.x), unpackHalf2x16(entry.y));
    if (NonFinite(moments.xyz) || NonFinite(moments.w) || moments.x < 0.0) {
        return vec4(0.0);
    }
    count = depth_count.y;
    return moments;
}

#if defined(SAMPLING_HISTORY)
layout(binding = 4, std430) readonly buffer SamplingRaw {
    uvec4 sampling_raw[];
};
layout(binding = 6, std430) writeonly buffer NextSamplingHistory {
    uvec4 next_sampling_history[];
};
layout(binding = 17) uniform texture2D sampling_normal_tex;
layout(binding = 37, std430) readonly buffer SamplingGuides {
    uvec2 sampling_guides[];
};

uvec4 UpdateBounceHistory(ivec2 pixel, uint index) {
    const float depth = DepthAt(pixel);
    const uvec2 guide = sampling_guides[index];
    const bool half_bounce = (flags & FlagHalfBounce) != 0u;
    const bool hole = half_bounce && guide.y == GuideHole;
    const float distance = uintBitsToFloat(guide.y);
    const bool sampled = guide.y == GuideMiss || (!NonFinite(distance) && distance >= 0.0);
    if ((!sampled && !hole) || NonFinite(depth) || depth < 0.0 || depth >= 1.0) {
        return uvec4(0u);
    }

    const vec3 view_pos = ViewFromDepth(vec2(pixel) + 0.5, depth);
    const float view_z = abs(view_pos.z);
    const vec3 world = ToWorld(view_pos);
    const vec3 camera = vec3(inv_view[0].w, inv_view[1].w, inv_view[2].w);
    const vec3 normal = texelFetch(sampling_normal_tex, pixel, 0).rgb * 2.0 - 1.0;
    if (NonFinite(view_pos) || view_z <= 1e-4 || view_z > 65504.0 || NonFinite(world) ||
        NonFinite(normal) || dot(normal, normal) <= 0.01) {
        return uvec4(0u);
    }
    const vec3 n = normalize(normal);
    if (dot(n, normalize(camera - world)) < -0.1) {
        return uvec4(0u);
    }

    float count;
    vec4 moments = ReadBounceHistory(world, n, count);
    if (hole) {
        if (count == 0.0) {
            return uvec4(0u);
        }
    } else {
        const uvec4 raw = sampling_raw[index];
        const vec3 radiance = vec3(unpackHalf2x16(raw.z), unpackHalf2x16(raw.y).y);
        if (NonFinite(radiance)) {
            return uvec4(0u);
        }
        // The composite doubles checkerboard samples. Undo that gain before averaging so
        // full- and half-rate traces have the same luminance scale.
        const float luminance = max(0.0, dot(radiance, vec3(0.25, 0.5, 0.25))) *
                                (half_bounce ? 0.5 : 1.0);
        const vec4 sample_moments = vec4(luminance, luminance * UnpackNormal(guide.x));
        count = min(count + 1.0, SamplingHistoryLimit);
        moments = mix(moments, sample_moments, 1.0 / count);
    }
    return uvec4(packHalf2x16(moments.xy), packHalf2x16(moments.zw), PackNormal(n),
                 packHalf2x16(vec2(view_z, count)));
}

void main() {
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(pixel, ivec2(size)))) {
        return;
    }
    const uint index = uint(pixel.y) * uint(size.x) + uint(pixel.x);
    next_sampling_history[index] = UpdateBounceHistory(pixel, index);
}
#endif
