// SPDX-License-Identifier: GPL-2.0-or-later
// The guide's appendix (Ray Tracing Gems, chapter 32), HLSL's row-major float2x2 / float3x3
// written out: mul(M, v) = rows of M dotted with v.
vec3 EnvBRDFApprox2(vec3 specular_colour, float alpha, float n_v) {
    n_v = abs(n_v);
    const vec4 x = vec4(1.0, n_v, n_v * n_v, n_v * n_v * n_v);
    const vec4 y = vec4(1.0, alpha, alpha * alpha, alpha * alpha * alpha);
    const vec2 m1 = vec2(dot(vec2(0.99044, -1.28514), x.xy), dot(vec2(1.29678, -0.755907), x.xy));
    const vec3 m2 = vec3(dot(vec3(1.0, 2.92338, 59.4188), x.xyw),
                         dot(vec3(20.3225, -27.0302, 222.592), x.xyw),
                         dot(vec3(121.563, 626.13, 316.627), x.xyw));
    const vec2 m3 = vec2(dot(vec2(0.0365463, 3.32707), x.xy), dot(vec2(9.0632, -9.04756), x.xy));
    const vec3 m4 = vec3(dot(vec3(1.0, 3.59685, -1.36772), x.xzw),
                         dot(vec3(9.04401, -16.3174, 9.22949), x.xzw),
                         dot(vec3(5.56589, 19.7886, -20.2123), x.xzw));
    float bias = dot(m1, y.xy) / dot(m2, y.xyw);
    const float scale = dot(m3, y.xy) / dot(m4, y.xyw);
    bias *= clamp(specular_colour.g * 50.0, 0.0, 1.0); // Fade the bias near zero reflectance.
    return specular_colour * max(0.0, scale) + max(0.0, bias);
}
