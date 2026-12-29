// SPDX-License-Identifier: GPL-2.0-or-later

// DirectMaterialId verifies the register layout. Each row holds two instructions,
// with their live constants in the second and fourth components.
float DirectMaterialY(uint base, uint row) {
    return uintBitsToFloat(surface_table[base + row].y);
}

float DirectMaterialW(uint base, uint row) {
    return uintBitsToFloat(surface_table[base + row].w);
}

vec2 DirectMaterialInput(SurfaceUvs uvs, uint ia, uint ib, uint ic, vec3 weights, uint pair) {
    return weights.x * uvs.uv[ia + pair] + weights.y * uvs.uv[ib + pair] +
           weights.z * uvs.uv[ic + pair];
}

vec3 DirectMaterialSample(uint layers, uint shift, float lod, vec2 uv, vec2 scale, vec2 offset) {
    const vec2 scaled = uv * scale;
    const vec2 coord = scaled + offset;
    const float layer = float((layers >> shift) & 0xffu);
    return textureLod(albedo_textures, vec3(coord, layer), lod).rgb;
}

float DirectMaterialMask(uint base, float sample_red, float vertex_mask) {
    const float scaled = DirectMaterialY(base, 1u) * sample_red;
    const float mask = scaled + DirectMaterialY(base, 8u);
    const float high_delta = DirectMaterialY(base, 10u) - vertex_mask;
    const float low_delta = DirectMaterialW(base, 12u) - vertex_mask;
    const float high = -mask * high_delta + vertex_mask;
    const float low = mask * low_delta + vertex_mask;
    const float selected = DirectMaterialW(base, 0u) < mask ? high : low;
    const float t = clamp(max(selected, selected), 0.0, 1.0);
    const float square = t * t;
    const float cube = t * square;
    return square * DirectMaterialW(base, 16u) + -(cube * DirectMaterialY(base, 18u));
}

vec3 DirectMaterialBlend(vec3 top, vec3 bottom, float weight, vec3 tint) {
    const vec3 delta = top - bottom;
    const vec3 blended = weight * delta + bottom;
    return clamp(tint * blended, 0.0, 1.0);
}

#ifdef RR_ROUGH_ESTIMATE
// For broad reflections, use the vertex blend to pick a single tinted layer. This skips
// the detail mask and the other layer, so transitions between materials can shift.
vec3 RoughMaterialColor(uint shape, uvec4 info, SurfaceUvs uvs, uint ia, uint ib, uint ic,
                        vec3 w3, float lod) {
    const uint base = info.x;
    const bool simple = shape == 2u;
    const bool top = DirectMaterialInput(uvs, ia, ib, ic, w3, simple ? 1u : 3u).y >= 0.5;
    const uint shift = (simple ? 0u : 8u) + (top ? 0u : 8u);
    uint pair;
    vec2 scale, offset;
    vec3 tint;
    if (simple) {
        pair = top ? 3u : 2u;
        const uint row = top ? 1u : 7u;
        scale = vec2(DirectMaterialW(base, row), DirectMaterialY(base, row + 3u));
        offset = vec2(DirectMaterialW(base, row + 1u), DirectMaterialY(base, row + 4u));
        tint = vec3(DirectMaterialY(base, 0u), DirectMaterialY(base, 15u), DirectMaterialW(base, 18u));
    } else {
        const bool shared_uv = shape == 3u;
        pair = shared_uv ? 0u : (top ? 5u : 4u);
        if (shared_uv && !top) {
            scale = vec2(DirectMaterialY(base, 26u), DirectMaterialY(base, 28u));
            offset = vec2(DirectMaterialY(base, 27u), DirectMaterialY(base, 29u));
        } else {
            const uint row = top ? 20u : 26u;
            scale = vec2(DirectMaterialW(base, row), DirectMaterialY(base, row + 3u));
            offset = vec2(DirectMaterialW(base, row + 1u), DirectMaterialY(base, row + 4u));
        }
        const uint green = shared_uv ? 33u : 34u;
        tint = vec3(DirectMaterialY(base, 0u), DirectMaterialY(base, green),
                    DirectMaterialW(base, green + 3u));
    }
    const vec2 uv = DirectMaterialInput(uvs, ia, ib, ic, w3, pair);
    return clamp(tint * DirectMaterialSample(info.z, shift, lod, uv, scale, offset), 0.0, 1.0);
}
#endif

vec3 RunDirectMaterial(uint shape, uvec4 info, SurfaceUvs uvs, uint ia, uint ib, uint ic,
                       vec3 w3, float lod) {
    const uint base = info.x;
    // Two layers blended by the interpolated vertex weight.
    if (shape == 2u) {
        Hang(13u, 44u);
        const float weight = DirectMaterialInput(uvs, ia, ib, ic, w3, 1u).y;
        const vec3 top = DirectMaterialSample(
            info.z, 0u, lod, DirectMaterialInput(uvs, ia, ib, ic, w3, 3u),
            vec2(DirectMaterialW(base, 1u), DirectMaterialY(base, 4u)),
            vec2(DirectMaterialW(base, 2u), DirectMaterialY(base, 5u)));
        const vec3 bottom = DirectMaterialSample(
            info.z, 8u, lod, DirectMaterialInput(uvs, ia, ib, ic, w3, 2u),
            vec2(DirectMaterialW(base, 7u), DirectMaterialY(base, 10u)),
            vec2(DirectMaterialW(base, 8u), DirectMaterialY(base, 11u)));
        const vec3 tint = vec3(DirectMaterialY(base, 0u), DirectMaterialY(base, 15u),
                               DirectMaterialW(base, 18u));
        return DirectMaterialBlend(top, bottom, weight, tint);
    }
    // A mask texture modifies the vertex weight. One layout shares UVs across both layers.
    if (shape == 1u || shape == 3u) {
        const bool shared_uv = shape == 3u;
        Hang(13u, shared_uv ? 80u : 82u);
        const float mask_red = DirectMaterialSample(
            info.z, 0u, lod, DirectMaterialInput(uvs, ia, ib, ic, w3, 1u),
            vec2(DirectMaterialY(base, 2u), DirectMaterialW(base, 4u)),
            vec2(DirectMaterialY(base, 3u), DirectMaterialW(base, 5u))).r;
        const float vertex_mask = DirectMaterialInput(uvs, ia, ib, ic, w3, 3u).y;
        const float weight = DirectMaterialMask(base, mask_red, vertex_mask);
        const vec2 top_uv = DirectMaterialInput(uvs, ia, ib, ic, w3, shared_uv ? 0u : 5u);
        const vec3 top = DirectMaterialSample(
            info.z, 8u, lod, top_uv,
            vec2(DirectMaterialW(base, 20u), DirectMaterialY(base, 23u)),
            vec2(DirectMaterialW(base, 21u), DirectMaterialY(base, 24u)));
        if (shared_uv) {
            const vec3 bottom = DirectMaterialSample(
                info.z, 16u, lod, top_uv,
                vec2(DirectMaterialY(base, 26u), DirectMaterialY(base, 28u)),
                vec2(DirectMaterialY(base, 27u), DirectMaterialY(base, 29u)));
            const vec3 tint = vec3(DirectMaterialY(base, 0u), DirectMaterialY(base, 33u),
                                   DirectMaterialW(base, 36u));
            return DirectMaterialBlend(top, bottom, weight, tint);
        }
        const vec3 bottom = DirectMaterialSample(
            info.z, 16u, lod, DirectMaterialInput(uvs, ia, ib, ic, w3, 4u),
            vec2(DirectMaterialW(base, 26u), DirectMaterialY(base, 29u)),
            vec2(DirectMaterialW(base, 27u), DirectMaterialY(base, 30u)));
        const vec3 tint = vec3(DirectMaterialY(base, 0u), DirectMaterialY(base, 34u),
                               DirectMaterialW(base, 37u));
        return DirectMaterialBlend(top, bottom, weight, tint);
    }
    return RunProgram(info, uvs, ia, ib, ic, w3, lod);
}
