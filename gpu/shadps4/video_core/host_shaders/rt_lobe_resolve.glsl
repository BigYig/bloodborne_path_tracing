// SPDX-License-Identifier: GPL-2.0-or-later

const uint LobeHistoryLimit = 8u;
const uint LobeMissingLimit = 3u;

bool FiniteLobeRecord(uvec2 packed) {
    const uvec2 exponent = packed & uvec2(0x7c007c00u);
    return all(notEqual(exponent & uvec2(0x7c00u), uvec2(0x7c00u))) &&
           all(notEqual(exponent >> 16u, uvec2(0x7c00u)));
}

// The count distinguishes independent reflection history from the regular cell resolve.
uint PackLobeHistory(vec3 normal, float gloss, uint count, uint age) {
    const vec2 oct = unpackSnorm2x16(PackNormal(normal));
    const uint normal_bits = packSnorm4x8(vec4(oct, 0.0, 0.0));
    const uint gloss_bits = uint(round(clamp(gloss, 0.0, 1.0) * 255.0));
    return normal_bits | (gloss_bits << 16u) | (count << 24u) | (age << 28u);
}

bool InsideLobeView(ivec2 pixel) {
    return all(greaterThanEqual(pixel, ivec2(0))) && all(lessThan(pixel, ivec2(size)));
}

vec3 ReadLobeHistory(ivec2 pixel, float depth, vec3 world, float view_z, vec3 normal,
                     float gloss, out float confidence, out uint sample_count, out uint age) {
    confidence = 0.0;
    sample_count = 0u;
    age = 0u;
    if ((no_history & 1) != 0) {
        return vec3(0.0);
    }
    const vec4 p = vec4(world, 1.0);
    const vec3 prev = vec3(dot(prev_view[0], p), dot(prev_view[1], p), dot(prev_view[2], p));
    if (prev.z * view_z <= 0.0 || NonFinite(prev)) {
        return vec3(0.0);
    }
    vec2 motion = ViewToPixel(prev, prev_proj, jitter) - (vec2(pixel) + 0.5);
    if ((no_history & 4) != 0) {
        const vec4 object = texelFetch(resolved_motion, pixel, 0);
        if (object.b > 0.99 && abs(object.a - depth) < max(2e-7, (proj.z - depth) * 0.01) &&
            distance(object.rg, motion) > 0.5) {
            motion = object.rg;
        }
    }
    const vec2 at = vec2(pixel) + motion;
    if (NonFinite(vec3(at, 0.0)) || any(lessThan(at, vec2(0.0))) ||
        any(greaterThan(at, size - 1.0))) {
        return vec3(0.0);
    }

    const ivec2 base = ivec2(floor(at));
    const vec2 f = fract(at);
    const float expected = length(prev);
    vec3 light = vec3(0.0);
    float weight = 0.0, count = 0.0;
    uint oldest = 0u;
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 2; ++x) {
            const ivec2 q = base + ivec2(x, y);
            const float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
            if (w <= 1e-3 || !InsideLobeView(q)) {
                continue;
            }
            const uint index = uint(q.y) * uint(size.x) + uint(q.x);
            const uint meta = PreviousRoughMeta(index);
            const uint count_q = (meta >> 24u) & 15u, age_q = meta >> 28u;
            if (count_q == 0u || age_q > LobeMissingLimit ||
                abs(float((meta >> 16u) & 255u) / 255.0 - gloss) > 0.035) {
                continue;
            }
            const vec2 oct = unpackSnorm4x8(meta).xy;
            if (dot(normal, UnpackNormal(packSnorm2x16(oct))) < 0.92) {
                continue;
            }
            const uvec2 packed = PreviousRough(index);
            if (!FiniteLobeRecord(packed)) {
                continue;
            }
            const vec2 bd = unpackHalf2x16(packed.y);
            if (!(bd.y > 0.0 && abs(bd.y - expected) <= 0.01 * expected + 0.01)) {
                continue;
            }
            light += w * vec3(unpackHalf2x16(packed.x), bd.x);
            weight += w;
            count += w * float(count_q);
            oldest = max(oldest, age_q);
        }
    }
    if (weight < 0.5) {
        return vec3(0.0);
    }
    // Fast pans can still track the surface with a valid footprint, but carry less weight.
    confidence = weight * mix(1.0, 0.3, smoothstep(2.0, 48.0, length(motion)));
    sample_count = min(LobeHistoryLimit, uint(round(count / weight)));
    age = oldest;
    return light / weight;
}

bool ReadLobeSample(uint slot, out vec3 light, out float hit) {
    if (!(reflect_hit[slot] > 0.0)) {
        return false;
    }
    const uvec2 packed = floatBitsToUint(vec2(reflect_hit[slot + 1u], reflect_hit[slot + 2u]));
    if (!FiniteLobeRecord(packed)) {
        return false;
    }
    const vec2 rg = unpackHalf2x16(packed.x);
    const vec2 bt = unpackHalf2x16(packed.y);
    light = max(vec3(rg, bt.x), vec3(0.0));
    hit = bt.y;
    return hit >= 0.0;
}

vec3 ResolveLobeLight(ivec2 pixel, float depth, vec3 world, float view_z, float distanceFromEye,
                      vec3 n, float gloss, out float parallax, out uvec2 saved, out uint metadata) {
    parallax = SpecParallax(SpecHitNone, distanceFromEye);
    saved = uvec2(0);
    metadata = 0u;
    if (!(distanceFromEye > 0.0) || NonFinite(distanceFromEye) ||
        !(dot(n, n) > 0.01)) {
        return vec3(0.0);
    }
    const vec3 normal = normalize(n);
    float confidence;
    uint count, age;
    const vec3 history = ReadLobeHistory(pixel, depth, world, view_z, normal, gloss,
                                         confidence, count, age);

    vec3 centre;
    float centre_hit;
    const bool observed = ReadLobeSample(LobeOffset(pixel), centre, centre_hit);
    vec3 sum = vec3(0.0);
    float total = 0.0, guide = 0.0;
    const float centre_luma = observed ? Luminance(centre) : 0.0;
    float reference_sum = centre_luma, reference_weight = observed ? 1.0 : 0.0;
    float brightest_weight = reference_weight, brightest_luma = centre_luma;
    vec3 brightest_donor = vec3(0.0);
    uint references = observed ? 1u : 0u;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const ivec2 q = pixel + ivec2(x, y);
            if ((x == 0 && y == 0) || !InsideLobeView(q)) {
                continue;
            }
            const uint slot = LobeOffset(q);
            if (reflect_hit[slot] <= 0.0) {
                continue;
            }
            const float other_gloss = texelFetch(gloss_tex, q, 0).x;
            if (abs(other_gloss - gloss) >= 0.04) {
                continue;
            }
            const float other_depth = DepthAt(q);
            const float z = length(ViewFromDepth(vec2(q) + 0.5, other_depth));
            const float depth_weight =
                1.0 - abs(z - distanceFromEye) / (0.025 * distanceFromEye + 0.01);
            if (other_depth >= 1.0 || !(depth_weight > 0.0)) {
                continue;
            }
            const vec3 other = texelFetch(normal_tex, q, 0).rgb * 2.0 - 1.0;
            if (!(dot(other, other) > 0.01)) {
                continue;
            }
            const vec3 other_normal = normalize(other);
            const float aligned = smoothstep(0.88, 0.98, dot(normal, other_normal));
            if (aligned == 0.0 || ((flags & FlagWet) != 0u &&
                                   WetAmount(other_gloss, other_normal) != 0.0)) {
                continue;
            }
            const float w = aligned * depth_weight * (x != 0 && y != 0 ? 0.7 : 1.0);
            if (w < 0.1) {
                continue;
            }
            vec3 light;
            float hit;
            if (!ReadLobeSample(slot, light, hit)) {
                continue;
            }
            sum += w * light;
            total += w;
            guide += w * SpecParallax(hit, distanceFromEye);
            const float luma = Luminance(light);
            reference_sum += w * luma;
            reference_weight += w;
            ++references;
            if (luma > brightest_luma) {
                brightest_luma = luma;
                brightest_weight = w;
                brightest_donor = light;
            }
        }
    }

    const bool nearby = total > 0.0;
    if (observed) {
        parallax = SpecParallax(centre_hit, distanceFromEye);
    } else if (nearby) {
        parallax = guide / total;
    }

    // Use independent evidence to limit isolated hot rays. Leaving out the peak keeps it
    // from raising its own limit, and equally bright samples leave the limit proportional.
    const bool local_reference = references >= 3u;
    const bool history_reference = count >= 2u && age <= 1u && confidence >= 0.5;
    if (local_reference || history_reference) {
        const float local_luma = local_reference
            ? (reference_sum - brightest_weight * brightest_luma) /
                  (reference_weight - brightest_weight)
            : 0.0;
        const float ceiling = 3.0 * max(local_luma, history_reference ? Luminance(history) : 0.0)
                              + 0.02;
        if (observed) {
            centre *= min(1.0, ceiling / max(centre_luma, 1e-6));
        } else if (brightest_luma > ceiling) {
            sum -= brightest_weight * (1.0 - ceiling / brightest_luma) * brightest_donor;
        }
    }

    vec3 light;
    if (observed) {
        const float persistence = confidence * float(count) / float(count + 1u);
        light = mix(centre, history, persistence);
        count = min(LobeHistoryLimit, count + 1u);
        age = 0u;
    } else if (nearby) {
        light = mix(sum / total, history, 0.7 * confidence);
        // Neighbour observations can establish a reference, but carry less weight than
        // repeated observations at the receiver.
        count = max(count, min(count + 1u, 2u));
        age = 0u;
    } else if (count > 0u && age < LobeMissingLimit) {
        light = history;
        ++age;
    } else {
        return vec3(0.0);
    }
    light = clamp(light, vec3(0.0), vec3(65504.0));
    saved = uvec2(packHalf2x16(light.rg),
                  packHalf2x16(vec2(light.b, clamp(distanceFromEye, 1e-4, 65504.0))));
    metadata = PackLobeHistory(normal, gloss, count, age);
    return light;
}
