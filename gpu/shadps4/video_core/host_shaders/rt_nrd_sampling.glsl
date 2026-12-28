// SPDX-License-Identifier: GPL-2.0-or-later

layout(set = 0, binding = 86) uniform texture2D nrd_previous_view_z;
layout(set = 0, binding = 87) uniform texture2D nrd_previous_normal_roughness;
layout(set = 0, binding = 88) uniform texture2D nrd_previous_diffuse_sh0;
layout(set = 0, binding = 89) uniform texture2D nrd_previous_diffuse_sh1;

// Recover the same luminance and directional moment as the independent raw history.
vec4 ReadNrdBounceHistory(vec3 world, vec3 n) {
    // Reuse only those previous-frame directions whose surface still matches this launch.
    const vec4 point = vec4(world, 1.0);
    const vec3 previous = vec3(dot(prev_view[0], point), dot(prev_view[1], point),
                               dot(prev_view[2], point));
    if (NonFinite(previous) || previous.z * -sign(prev_proj.w) <= 1e-4) {
        return vec4(0.0);
    }
    const vec2 pixel = ViewToPixel(previous, prev_proj, prev_jitter);
    const ivec2 extent = textureSize(nrd_previous_view_z, 0);
    if (any(isnan(pixel)) || any(isinf(pixel)) ||
        any(lessThan(pixel, vec2(0.0))) || any(greaterThanEqual(pixel, vec2(extent)))) {
        return vec4(0.0);
    }
    const ivec2 at = ivec2(pixel);
    const float view_z = texelFetch(nrd_previous_view_z, at, 0).x;
    if (NonFinite(view_z) || view_z <= 1e-4 || view_z >= 10000.0 ||
        abs(view_z - abs(previous.z)) > 0.02 + 0.01 * abs(previous.z)) {
        return vec4(0.0);
    }

    const vec3 packed = texelFetch(nrd_previous_normal_roughness, at, 0).xyz;
    // In NRD's 10:10:10:2 format, the roughness channel also carries the normal's Z sign.
    const vec2 xy = vec2(packed.x - packed.y, packed.x + packed.y - 1.0);
    const float z = (packed.z < 0.5 ? -1.0 : 1.0) * (1.0 - abs(xy.x) - abs(xy.y));
    const vec3 previous_normal = normalize(vec3(xy, z));
    if (NonFinite(previous_normal) || dot(previous_normal, n) < 0.95) {
        return vec4(0.0);
    }

    const float luminance = texelFetch(nrd_previous_diffuse_sh0, at, 0).x;
    if (NonFinite(luminance) || luminance < 1e-4) {
        return vec4(0.0);
    }
    return vec4(luminance, texelFetch(nrd_previous_diffuse_sh1, at, 0).xyz);
}
