// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: a surface's material as the ray-traced passes read it from the game's G-buffer: its
// gloss (G-buffer 1 .x) and its reflectance F0 = specular colour^2 (G-buffer 3). One place for
// the highlights, the reflections and Ray Reconstruction's guides.

// How metal the material is (0-1). The G-buffer has no material ids, so metal is told by its
// reflectance. The largest channel of F0 is 0.02-0.08 on walls, cloth, wood and wet tiles,
// about 0.12 on iron and 0.3 on bright metal. Iron counts fully, wet tiles not at all.
// Ground is not metal, although the cobbles reflect as much as iron. Surfaces facing up count
// as ground, fully from the G-buffer normal's y `GroundUp` and fading in from `GroundSlope`;
// the tops of metal objects go with them.
const float GroundSlope = 0.4, GroundUp = 0.6;
float Metalness(vec3 f0, vec3 normal) {
    return smoothstep(0.10, 0.116, max(f0.r, max(f0.g, f0.b))) *
           (1.0 - smoothstep(GroundSlope, GroundUp, normal.y));
}

// The game's glass look: a pure white specular colour (window panes, the bed of the Research
// Hall's pools), made for a renderer that does not reflect the scene. Read as F0 it is a
// perfect mirror, so the ray-traced passes give such a surface glass's reflectance over its
// albedo and a smooth surface (at least GlassGloss) whatever the game's gloss.
const float GlassF0 = 0.04, GlassGloss = 0.9;
bool IsGlass(vec3 specular_colour) {
    return min(specular_colour.r, min(specular_colour.g, specular_colour.b)) >= 0.99;
}

// Glass's reflectance toward the viewer: Schlick with the full grazing term.
float GlassFresnel(float n_v) {
    return GlassF0 + (1.0 - GlassF0) * pow(1.0 - clamp(n_v, 0.0, 1.0), 5.0);
}

// Gloss lifted toward 1 by the amount `a` (0: unchanged): the Blinn-Phong power 2^(13 gloss)
// tightens, so highlights and reflections sharpen.
float SharpGloss(float gloss, float a) {
    return mix(gloss, pow(max(gloss, 0.0), 1.0 / (1.0 + 3.0 * a)), a);
}

// The gloss a surface is shaded with: the game's, lifted on metal by Sharp highlights
// (docs/RT_SHADOWS.md, "Sharp highlights"; `sharp`: the setting's amount, 0 off). Cloth, skin,
// stone, wood and the ground keep the game's gloss. `normal`: the G-buffer's.
float ShadedGloss(float gloss, vec3 f0, vec3 normal, float sharp) {
    return SharpGloss(gloss, sharp * Metalness(f0, normal));
}

// Wet ground (docs/RT_SHADOWS.md, "Puddles: the wet-ground gloss gate"): glossy ground facing
// up (its normal's y from WetUp) mirrors the scene with a ray of its own per pixel, in full from
// the gloss `wet_gloss` (RtTuning::WetGloss) and fading in over WetBlend below it.
const float WetBlend = 0.1, WetUp = 0.7;

// The share of its roughness such ground keeps for that ray: all of it at `wet_gloss`, none at
// gloss 1. Still water is a mirror, while the gloss scale's smoothest lobe is about 2 degrees
// wide and smears a distant lamp's reflection.
float WetRoughness(float gloss, vec3 normal, float wet_gloss) {
    return normal.y >= WetUp
               ? 1.0 - clamp((gloss - wet_gloss) / max(1.0 - wet_gloss, 1e-3), 0.0, 1.0)
               : 1.0;
}

// How much of that ray such ground takes (0: the cells' soft reflection alone).
float WetAmountAt(float gloss, vec3 normal, float wet_gloss) {
    return normal.y >= WetUp ? smoothstep(wet_gloss - WetBlend, wet_gloss, gloss) : 0.0;
}

// The GGX roughness of the game's gloss: the Phong power 2^(13 gloss) as alpha^2 = 2 / (p + 2).
float GgxAlpha(float gloss) {
    return sqrt(clamp(2.0 / (exp2(13.0 * gloss) + 2.0), 4e-6, 1.0));
}
