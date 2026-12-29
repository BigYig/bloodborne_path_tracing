// SPDX-License-Identifier: GPL-2.0-or-later

// Read gloss only where the camera saw the same surface as the path hit.
bool SampleLaterLobe(vec3 hit, vec3 n, vec3 incoming, vec3 before, vec2 u,
                     inout vec3 throughput, out vec3 outgoing) {
    const vec3 position = ToView(hit);
    if (!(position.z * -proj.w > 0.0) || gi.y <= 0.0) {
        return false;
    }
    const vec2 at = ViewToPixel(position, proj, jitter);
    if (!all(greaterThanEqual(at, vec2(0.0))) || !all(lessThan(at, size))) {
        return false;
    }
    const ivec2 pixel = ivec2(at);
    const float depth = DepthAt(pixel);
    if (!(depth >= 0.0 && depth < 1.0)) {
        return false;
    }
    const float seen_z = ViewFromDepth(at, depth).z;
    if (!(abs(seen_z - position.z) <= 0.01 + 0.001 * abs(position.z))) {
        return false;
    }
    const vec3 raster = texelFetch(normal_tex, pixel, 0).rgb * 2.0 - 1.0;
    if (!(dot(raster, n) > 0.9 * max(length(raster), 0.5))) {
        return false;
    }
    const vec3 v = -incoming;
    const float n_v = clamp(dot(n, v), 0.0, 1.0);
    if (n_v <= 1e-4) {
        return false;
    }

    const vec3 sc = texelFetch(path_colour_tex, pixel, 0).rgb;
    const vec3 f0 = clamp(sc * sc, 0.0, 1.0);
    const float metallic = Metalness(f0, normalize(raster));
    const float base_gloss = texelFetch(path_gloss_tex, pixel, 0).x;
    const float gloss = SharpGloss(base_gloss, sharp_metal * metallic);
    if (!(gloss >= gi.z && base_gloss >= 0.0 && base_gloss <= 1.0)) {
        return false;
    }
    const float strength = clamp(gi.y * mix(1.0, metal, metallic) *
                                 smoothstep(gi.z, gi.z + 0.1, gloss), 0.0, 1.0);
    if (strength <= 0.0) {
        return false;
    }
    const float alpha = max(GgxAlpha(gloss), 0.25);

    // Reserve the estimated reflected energy from the continuing diffuse lobe.
    const vec3 reflected = clamp(EnvBRDFApprox2(f0, alpha, n_v), 0.0, 1.0) * strength;
    const vec3 diffuse = throughput * (1.0 - metallic) * (1.0 - reflected);
    const float matte_energy = max(Luminance(diffuse), 0.0);
    // Schlick can contribute in channels where the directional estimate is zero.
    const float spec_energy = max(Luminance(before * max(reflected, vec3(1e-5 * strength))), 0.0);
    float p = 0.0;
    if (step.y != 0) {
        p = RoughnessReflectionChance(spec_energy, matte_energy, alpha);
    } else if (spec_energy > 0.0) {
        p = matte_energy > 0.0
                ? clamp(spec_energy / (spec_energy + matte_energy), 0.25, 0.75)
                : 1.0;
    }
    const float draw = Random();
    if (p == 0.0 || (p < 1.0 && draw >= p)) {
        vec3 tangent, bitangent;
        Basis(n, tangent, bitangent);
        outgoing = CosineDirection(u, n, tangent, bitangent);
        throughput = diffuse / (1.0 - p);
        return true;
    }

    const vec3 h = SampleGgxVndf(n, v, alpha, u);
    outgoing = reflect(incoming, h);
    const float n_l = clamp(dot(n, outgoing), 0.0, 1.0);
    if (n_l <= 0.0) {
        outgoing = n;
        throughput = vec3(0.0);
        return true;
    }

    // The visible-normal PDF cancels the GGX distribution and one Smith factor.
    const float alpha2 = alpha * alpha;
    const float view_root = sqrt(mix(alpha2, 1.0, n_v * n_v));
    const float light_root = sqrt(mix(alpha2, 1.0, n_l * n_l));
    const float smith = n_l * (n_v + view_root) / (n_l * view_root + n_v * light_root);
    const float grazing = 1.0 - clamp(dot(v, h), 0.0, 1.0);
    const float grazing2 = grazing * grazing;
    const vec3 fresnel = mix(f0, vec3(1.0), grazing2 * grazing2 * grazing);
    throughput = before * fresnel * (strength * smith / p);
    return true;
}
