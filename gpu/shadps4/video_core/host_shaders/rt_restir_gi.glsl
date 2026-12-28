// SPDX-License-Identifier: GPL-2.0-or-later

// Reuse one previous diffuse path at a nearby reprojected surface. A sky path has
// a direction instead of a finite endpoint. Neither representation includes the
// receiver's material or checkerboard weight.
const uint GiSkyEntry = 65535u;
struct GiSample {
    vec3 point;
    uint entry;
    vec3 normal;
    vec3 radiance;
};

// Three groups of four words fit the existing RR scratch. Only traced pixels own
// slots, so the other checkerboard half must never write one, even to clear it.
struct GiRecord {
    uvec4 receiver; // ray origin, surface normal
    uvec4 endpoint; // world position or sky direction, secondary normal
    uvec4 light;    // RGB, view depth, proposal density times pi, weight, entry, count, age
};
layout(binding = 90, std430) readonly buffer GiHistory {
    GiRecord gi_previous[];
};
layout(binding = 91, std430) writeonly buffer GiNext {
    GiRecord gi_next[];
};

uint GiIndex(ivec2 pixel) {
    if ((flags & FlagHalfBounce) != 0u) {
        return uint(pixel.y) * ((uint(size.x) + 1u) >> 1u) + (uint(pixel.x) >> 1u);
    }
    return uint(pixel.y) * uint(size.x) + uint(pixel.x);
}

void GiDiscard(ivec2 pixel) {
    // A zero count invalidates the rest of this entry.
    gi_next[GiIndex(pixel)].light.w = 0u;
}

// The trace and reflection passes share a push layout. This slot is only used
// for metal reflectivity in the reflection pass.
float GiSkyGain() {
    return metal;
}

// A cosine ray below the geometric surface is folded back by the path tracer.
// The density on this side includes both ways of sampling the same direction.
float GiDensity(vec3 n, vec3 launch_normal, vec3 d) {
    return max(dot(n, d), 0.0) + max(dot(n, reflect(d, launch_normal)), 0.0);
}

// Try the reprojected pixel or a small random offset. Randomizing the donor breaks
// up persistent blocks of identical samples in the signal that RR reconstructs.
bool GiPrevious(vec3 world, vec3 origin, vec3 n, uint seed, out GiRecord record) {
    if (no_history != 0) {
        return false;
    }
    const vec4 p = vec4(world, 1.0);
    const vec3 v = vec3(dot(prev_view[0], p), dot(prev_view[1], p), dot(prev_view[2], p));
    if (NonFinite(v) || v.z * -sign(prev_proj.w) <= 1e-4) {
        return false;
    }
    const vec2 center = ViewToPixel(v, prev_proj, prev_jitter);
    if (NonFinite(vec3(center, 0.0)) || any(lessThan(center, vec2(0.0))) ||
        any(greaterThanEqual(center, size))) {
        return false;
    }
    ivec2 at = ivec2(center);
    if ((seed & 1u) != 0u) {
        // Sample a 7 x 7 neighbourhood without using the path's own random stream.
        at += ivec2(int((seed >> 1u) % 7u), int((seed >> 9u) % 7u)) - 3;
    }
    if ((flags & FlagHalfBounce) != 0u && ((uint(at.x + at.y) + frame) & 1u) == 0u) {
        // The preceding frame traced the opposite parity, including on odd-width rows.
        const int step = (seed & 0x10000u) != 0u ? 1 : -1;
        at += (seed & 0x20000u) != 0u ? ivec2(step, 0) : ivec2(0, step);
    }
    if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, ivec2(size)))) {
        return false;
    }
    record = gi_previous[GiIndex(at)];
    const uint count = (record.light.w >> 16u) & 255u;
    const uint age = record.light.w >> 24u;
    // Stagger refreshes so a steady camera does not lose all history on one frame.
    const uint lifetime = 4u + ((seed >> 24u) % 5u);
    if (count == 0u || count > 4u || age >= lifetime) {
        return false;
    }
    const float depth = unpackHalf2x16(record.light.y).y;
    const vec3 old_origin = uintBitsToFloat(record.receiver.xyz);
    const float z = abs(v.z);
    const vec3 delta = old_origin - origin;
    return !NonFinite(depth) && depth > 0.0 && abs(depth - z) <= 0.02 + 0.01 * z &&
           !NonFinite(old_origin) && length(delta) <= 0.04 + 0.02 * z &&
           abs(dot(delta, n)) <= 0.02 + 0.002 * z &&
           dot(UnpackNormal(record.receiver.w), n) >= 0.95;
}

// Reconnect to the actual endpoint with the same alpha and hidden-layer rules as
// the initial bounce. A sky sample must still escape through a real opening.
bool GiReconnect(GiRecord record, vec3 origin, vec3 n, vec3 launch_normal,
                 out GiSample old, out vec3 direction, out float distance_to_hit,
                 out float density, out float scale) {
    old.entry = record.light.w & 65535u;
    old.point = uintBitsToFloat(record.endpoint.xyz);
    old.normal = UnpackNormal(record.endpoint.w);
    old.radiance = vec3(unpackHalf2x16(record.light.x), unpackHalf2x16(record.light.y).x);
    const vec2 source = unpackHalf2x16(record.light.z);
    const bool escaped = old.entry == GiSkyEntry;
    const bool sky_on = (flags & FlagSky) != 0u;
    const float limit = sky_on ? sky.w : params.x;
    if (NonFinite(old.point) || NonFinite(old.radiance) || NonFinite(vec3(source, 0.0)) ||
        source.x < 1e-4 || source.y < 0.0 || any(lessThan(old.radiance, vec3(0.0))) ||
        (escaped ? !sky_on : old.entry >= SurfaceEntries)) {
        return false;
    }

    float jacobian = 1.0;
    distance_to_hit = -1.0;
    if (escaped) {
        if (abs(dot(old.point, old.point) - 1.0) > 0.001) {
            return false;
        }
        direction = old.point;
    } else {
        const vec3 a = old.point - uintBitsToFloat(record.receiver.xyz);
        const vec3 b = old.point - origin;
        const float r0 = length(a), r1 = length(b);
        if (min(r0, r1) < 0.05 || r1 > limit || NonFinite(r0) || NonFinite(r1)) {
            return false;
        }
        direction = b / r1;
        distance_to_hit = r1;
        const float c0 = -dot(old.normal, a / r0), c1 = -dot(old.normal, direction);
        if (min(c0, c1) <= 0.02) {
            return false;
        }
        // The same area at the secondary hit subtends a different solid angle here.
        jacobian = (c1 * r0 * r0) / (c0 * r1 * r1);
    }
    density = GiDensity(n, launch_normal, direction);
    const float ratio = jacobian * density / source.x;
    if (dot(launch_normal, direction) <= 0.0 || density < 1e-4 ||
        NonFinite(ratio) || ratio < 0.5 || ratio > 2.0) {
        return false;
    }
    scale = source.y * ratio;

    float t;
    vec3 normal;
    const float tolerance = 0.002 + 0.0001 * max(distance_to_hit, 0.0);
    layer_normal = launch_normal;
    first_floor_segment = true;
    const bool hit = FirstHit(origin, direction,
                              escaped ? limit : min(limit, distance_to_hit + tolerance),
                              t, normal);
    first_floor_segment = false;
    layer_normal = vec3(0.0);
    if (escaped) {
        if (hit) {
            return false;
        }
        // Use the current sky, including any change in the directional sky map.
        old.radiance = DiffuseGiSky(direction) * GiSkyGain();
        const float y = Luminance(old.radiance);
        if (y > params2.y) {
            old.radiance *= params2.y / y;
        }
        return !NonFinite(old.radiance) && all(greaterThanEqual(old.radiance, vec3(0.0)));
    }
    return hit && hit_entry == old.entry && abs(t - distance_to_hit) <= tolerance &&
           dot(normal, old.normal) > 0.98 && !HitIsLeaf();
}

// Start with the fresh path alone. Merge at most four prior proposals, sampling
// proportional to their corrected luminance. Store the selected path separately
// from its weight so the following frame can change its receiver again.
vec3 GiResample(ivec2 pixel, vec3 world, vec3 origin, vec3 n, vec3 launch_normal,
                float view_depth, GiSample fresh, out vec3 selected_direction,
                out float selected_distance) {
    const bool escaped = fresh.entry == GiSkyEntry;
    const vec3 delta = fresh.point - origin;
    selected_distance = escaped ? -1.0 : length(delta);
    selected_direction = escaped ? fresh.point : delta / max(1e-6, selected_distance);
    float density = GiDensity(n, launch_normal, selected_direction);
    if (NonFinite(world) || NonFinite(origin) || NonFinite(n) || NonFinite(launch_normal) ||
        NonFinite(fresh.point) || NonFinite(fresh.normal) || NonFinite(fresh.radiance) ||
        NonFinite(view_depth) || view_depth <= 0.0 || view_depth > 65504.0 ||
        any(lessThan(fresh.radiance, vec3(0.0))) || density < 1e-4 ||
        (!escaped && (selected_distance < 0.05 || fresh.entry >= SurfaceEntries))) {
        GiDiscard(pixel);
        return fresh.radiance;
    }

    const uint index = uint(pixel.y) * uint(size.x) + uint(pixel.x);
    const uint seed = Hash(index ^ Hash(frame ^ 0x684f31bdu));
    GiSample chosen = fresh;
    float weight = 1.0;
    uint count = 1u, age = 0u;
    GiRecord record;
    GiSample old;
    vec3 old_direction;
    float old_distance, old_density, scale;
    if (GiPrevious(world, origin, n, seed, record) &&
        GiReconnect(record, origin, n, launch_normal, old, old_direction,
                    old_distance, old_density, scale)) {
        const uint m = (record.light.w >> 16u) & 255u;
        const float a = Luminance(fresh.radiance);
        const float b = Luminance(old.radiance) * scale * float(m);
        const float sum = a + b;
        // Count dark proposals too. Otherwise a single bright escape would be
        // counted as a whole sky. Restart periodically even if the winner changed.
        count = min(4u, m + 1u);
        age = (record.light.w >> 24u) + 1u;
        if (sum > 0.0 && !NonFinite(sum)) {
            const float u = float(Hash(seed ^ 0xe2b42c59u) >> 8u) * (1.0 / 16777216.0);
            if (u * sum < b) {
                chosen = old;
                selected_direction = old_direction;
                selected_distance = old_distance;
                density = old_density;
            }
            const float y = Luminance(chosen.radiance);
            weight = min(sum / float(m + 1u), params2.y) / max(y, 1e-20);
        }
    }
    if (NonFinite(weight) || weight > 65504.0) {
        GiDiscard(pixel);
        selected_direction = escaped ? fresh.point : normalize(delta);
        selected_distance = escaped ? -1.0 : length(delta);
        return fresh.radiance;
    }
    GiRecord next;
    next.receiver = uvec4(floatBitsToUint(origin), PackNormal(n));
    const uint encoded = chosen.entry == GiSkyEntry ? 0u : PackNormal(chosen.normal);
    next.endpoint = uvec4(floatBitsToUint(chosen.point), encoded);
    next.light = uvec4(packHalf2x16(chosen.radiance.rg),
                      packHalf2x16(vec2(chosen.radiance.b, view_depth)),
                      packHalf2x16(vec2(density, weight)),
                      chosen.entry | (count << 16u) | (age << 24u));
    gi_next[GiIndex(pixel)] = next;
    return chosen.radiance * weight;
}
